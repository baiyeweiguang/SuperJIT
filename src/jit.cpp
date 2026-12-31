#include "jit.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <utility>

#include "native_loop.hpp"
#include "runtime.hpp"
#if defined(__APPLE__) && defined(__aarch64__)
#include <pthread.h>
#endif

namespace sj {
namespace {
using U = std::uint32_t;
using I = std::int32_t;

constexpr U max_program = 128, max_vars = 32, max_trips = 4096;
constexpr U max_regions = 32;
constexpr U staged = max_vars + max_program;
constexpr U frame_words = staged + max_vars;

// The emitter sees only constants and offsets into its private unboxed frame.
// SSA operands naming an input are always the value at the START of the trip.
struct Operand {
  I data = 0;
  bool immediate = false;
  static Operand literal(I x) { return {x, true}; }
  static Operand slot(U i) { return {I(i), false}; }
};

// Optional tracing observes the same SSA operands as the emitter. Keep
// textual intermediates out of the executable region and the site cache.
struct Trace {
  std::string body;
  static std::string show(Operand x) {
    return std::string(x.immediate ? "#" : "%") + std::to_string(x.data);
  }
  void operation(Op op, Operand lhs, Operand rhs, U destination,
                 bool inverted = false) {
    static constexpr const char* names[] = {"add", "sub", "mul", "div", "mod",
                                            "eq",  "ne",  "lt",  "le",  "gt",
                                            "ge",  "and", "or",  "xor"};
    static_assert(std::size(names) ==
                  unsigned(Op::BitXor) - unsigned(Op::Add) + 1);
    if (destination)
      body.append("  %").append(std::to_string(destination)).append(" = ");
    else
      body.append(inverted ? "  exit_if " : "  guard ");
    body.append(names[unsigned(op) - unsigned(Op::Add)])
        .append(" ")
        .append(show(lhs))
        .append(", ")
        .append(show(rhs))
        .append("\n");
  }
};

struct Assembler {
  std::vector<std::uint8_t> code;
  std::vector<U> exits;
  U loop = 0;

  U pos() const { return U(code.size()); }
  void byte(U x) { code.push_back(std::uint8_t(x)); }
  void word(U x) {
    for (U i = 0; i < 32; i += 8) byte(x >> i);
  }
  void patch(U location, U x) {
    for (U i = 0; i < 4; ++i) code[location + i] = std::uint8_t(x >> (i * 8));
  }

#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
  // AAPCS64 x0 = frame, w1 = remaining trips, x2/x3 = arithmetic scratch.
  void begin() {
    word(0xd503245f);  // bti c
    word(0x52800001 | max_trips << 5);
    loop = pos();
  }
  void load(Operand value, U reg = 2) {
    if (!value.immediate) {
      word(0xb9800000 | (U(value.data) << 10) | reg);  // ldrsw
    } else {
      U x = U(value.data);
      U low = value.data < 0 ? ~x : x;
      word((value.data < 0 ? 0x92800000u : 0xd2800000u) |
           ((low & 0xffff) << 5) | reg);
      if ((low >> 16) != 0) word(0xf2a00000 | ((x >> 16) << 5) | reg);
    }
  }
  void store(U slot) { word(0xb9000002 | (slot << 10)); }  // str w2
  void leave_if(U cc) {
    exits.push_back(pos());
    word(0x54000000 | cc);
  }
  void compare(Op op, bool exit_true) {
    constexpr U conditions[] = {0,  1,  11,
                                13, 12, 10};  // eq, ne, lt, le, gt, ge
    word(0xeb03005f);                         // cmp x2, x3
    leave_if(conditions[U(op) - U(Op::Eq)] ^ !exit_true);
  }
  void arithmetic(Op op) {
    switch (op) {
      case Op::Add:
        word(0x8b030042);
        break;
      case Op::Sub:
        word(0xcb030042);
        break;
      case Op::Mul:
        word(0x9b037c42);
        break;
      case Op::Div:
      case Op::Mod:
        word(0xf100007f);  // cmp x3, #0
        leave_if(0);
        word(0x9ac30c48);  // sdiv x8,x2,x3
        if (op == Op::Mod) {
          word(0x9b038902);  // msub x2,x8,x3,x2
          return;
        }
        word(0xaa0803e2);
        break;
      case Op::BitAnd:
        word(0x8a030042);
        return;
      case Op::BitOr:
        word(0xaa030042);
        return;
      case Op::BitXor:
        word(0xca030042);
        return;
      default:
        return;  // validated by the translator
    }
    // Products need the full 64-bit check. Sums, differences and
    // quotients of two signed 31-bit operands always fit a signed i32.
    if (op == Op::Mul) {
      word(0x93407843);  // sbfx x3, x2, #0, #31
      word(0xeb03005f);  // cmp x2, x3
      leave_if(1);
    } else {
      word(0x2b020043);  // adds w3,w2,w2
      leave_if(6);       // overflow iff x2 is outside signed 31 bits
    }
  }
  void finish() {
    word(0x71000421);  // subs w1, w1, #1
    word(0x54000001 | ((((loop - pos()) / 4) & 0x7ffff) << 5));
    for (auto p : exits)
      patch(p, 0x54000000 | (code[p] & 15) | (((pos() - p) / 4) << 5));
    word(0x52800000 | max_trips << 5);
    word(0x4b010000);  // sub w0, w0, w1
    word(0xd65f03c0);
  }
#elif defined(__x86_64__)
  // System V rdi = frame, ecx = remaining trips, rax/rdx = arithmetic scratch.
  void begin() {
    word(0xfa1e0ff3);  // endbr64
    byte(0xb9);
    word(max_trips);
    loop = pos();
  }
  void memory(U op, U reg, U slot) {
    byte(op);
    if (slot < 32) {
      byte(0x47 | (reg << 3));
      byte(slot * 4);
    } else {
      byte(0x87 | (reg << 3));
      word(slot * 4);
    }
  }
  void load(Operand value, U reg = 2) {
    U dst = reg == 2 ? 0 : 2;
    byte(0x48);
    if (value.immediate) {
      byte(0xc7);
      byte(0xc0 | dst);
      word(U(value.data));
    } else
      memory(0x63, dst, U(value.data));  // movsxd
  }
  void store(U slot) { memory(0x89, 0, slot); }
  void leave_if(U cc) {
    byte(0x0f);
    byte(cc);
    exits.push_back(pos());
    word(0);
  }
  void compare(Op op, bool exit_true) {
    constexpr U conditions[] = {0x84, 0x85, 0x8c, 0x8e, 0x8f, 0x8d};
    byte(0x48);
    byte(0x39);
    byte(0xd0);  // cmp rax, rdx
    leave_if(conditions[U(op) - U(Op::Eq)] ^ !exit_true);
  }
  void arithmetic(Op op) {
    byte(0x48);
    switch (op) {
      case Op::Add:
        byte(0x01);
        byte(0xd0);
        break;
      case Op::Sub:
        byte(0x29);
        byte(0xd0);
        break;
      case Op::Mul:
        byte(0x0f);
        byte(0xaf);
        byte(0xc2);
        break;
      case Op::Div:
      case Op::Mod:
        // Inputs fit signed 31 bits. idiv cannot trap after the zero guard.
        byte(0x85);
        byte(0xd2);
        leave_if(0x84);
        byte(0x41);
        byte(0x89);
        byte(0xd1);  // r9d = divisor
        byte(0x99);
        byte(0x41);
        byte(0xf7);
        byte(0xf9);
        if (op == Op::Mod) {
          byte(0x89);
          byte(0xd0);
          byte(0x48);
          byte(0x98);  // cdqe: forward negative remainders too
          return;
        }
        byte(0x48);
        byte(0x98);
        break;
      case Op::BitAnd:
        byte(0x21);
        byte(0xd0);
        return;
      case Op::BitOr:
        byte(0x09);
        byte(0xd0);
        return;
      case Op::BitXor:
        byte(0x31);
        byte(0xd0);
        return;
      default:
        return;
    }
    // Two signed 31-bit operands cannot overflow a signed 64-bit result.
    // Fit a value exactly when unsigned (result + 2^30) < 2^31.
    byte(0x48);
    byte(0x8d);
    byte(0x90);
    word(1u << 30);  // lea rdx, [rax+2^30]
    byte(0x48);
    byte(0xc1);
    byte(0xea);
    byte(31);  // shr rdx, 31
    leave_if(0x85);
  }
  void finish() {
    byte(0xff);
    byte(0xc9);  // dec ecx
    byte(0x0f);
    byte(0x85);
    word(loop - (pos() + 4));
    for (auto p : exits) patch(p, pos() - (p + 4));
    byte(0xb8);
    word(max_trips);
    byte(0x29);
    byte(0xc8);  // sub eax, ecx
    byte(0xc3);
  }
#else
  void begin() {}
  void load(Operand, U = 2) {}
  void store(U) {}
  void compare(Op, bool) {}
  void arithmetic(Op) {}
  void finish() {}
#endif
};

struct Variable {
  U index;
  bool global;
  Operand next;
  bool changed;
  Value* address(std::span<Value> locals, std::span<Value> globals) const {
    auto source = global ? globals : locals;
    return index < source.size() ? &source[index] : nullptr;
  }
};

// A pool is private to one executing VM or an unpublished preload image.
// No native code runs during installation. Published images are immutable.
struct CodePages {
  struct Block {
    void* base;
    size_t size, used;
  };
  std::vector<Block> pages;
  ~CodePages() {
    for (auto b : pages) munmap(b.base, b.size);
  }
  void* install(const std::vector<uint8_t>& code, RegionJit& jit) {
    if (code.empty() || code.size() > 16384) return nullptr;
    const size_t n = (code.size() + 15) & ~size_t(15);
    Block* block = nullptr;
    for (auto& b : pages)
      if (b.size - b.used >= n) {
        block = &b;
        break;
      }
    int flags = MAP_PRIVATE | MAP_ANONYMOUS, prot = PROT_READ | PROT_WRITE;
#if defined(__APPLE__) && defined(__aarch64__) && defined(MAP_JIT)
    if (!pthread_jit_write_protect_supported_np()) return nullptr;
    flags |= MAP_JIT;
    prot |= PROT_EXEC;
#endif
    if (!block) {
      size_t page = getpagesize(), len = (n + page - 1) / page * page;
      pages.push_back({});
      void* mem = mmap(nullptr, len, prot, flags, -1, 0);
      if (mem == MAP_FAILED) {
        pages.pop_back();
        return nullptr;
      }
      block = &pages.back();
      *block = {mem, len, 0};
      jit.mapped += len;
    }
    auto dst = static_cast<char*>(block->base) + block->used;
#if defined(__APPLE__) && defined(__aarch64__) && defined(MAP_JIT)
    pthread_jit_write_protect_np(0);
    std::memcpy(dst, code.data(), code.size());
    pthread_jit_write_protect_np(1);
#else
    if (block->used && mprotect(block->base, block->size, prot)) return nullptr;
    std::memcpy(dst, code.data(), code.size());
    if (mprotect(block->base, block->size, PROT_READ | PROT_EXEC)) {
      if (block->used)
        throw std::runtime_error("cannot restore executable page");
      munmap(block->base, block->size);
      jit.mapped -= block->size;
      pages.pop_back();
      return nullptr;
    }
#endif
    __builtin___clear_cache(dst, dst + code.size());
    block->used += n;
    if (jit.dump_jit && jit.dump_ir) {
      std::fprintf(stderr, "jit code %llu %zu ",
                   (unsigned long long)jit.compiles, code.size());
      for (auto byte : code) std::fprintf(stderr, "%02x", unsigned(byte));
      std::fputc('\n', stderr);
    }
    return dst;
  }
};
struct Region {
  std::vector<Variable> variables;
  U instructions = 0;
  std::unique_ptr<NativeLoop> numeric;
  void* memory = nullptr;

  Variable* variable(const Ins& ins) {
    bool global = ins.op == Op::Global || ins.op == Op::SetGlobal;
    for (auto& v : variables)
      if (v.global == global && v.index == ins.a) return &v;
    if (variables.size() == max_vars) return nullptr;
    variables.push_back(
        {ins.a, global, Operand::slot(U(variables.size())), false});
    return &variables.back();
  }

  // Follow actual bytecode order (a for-loop can jump over the update).
  // There must be a single integer comparison controlling the trip, before
  // any store. Reject additional branches, calls, mixed values and effects.
  bool translate(Assembler& a, const Function& fn, U head, U back,
                 Trace* trace = nullptr) {
    U pc = head, depth = 0, temporary = max_vars;
    Operand stack[max_program];
    bool condition = false;
    a.begin();
    while (pc != back) {
      if (pc >= fn.count() || ++instructions >= max_program) return false;
      const auto& ins = fn.op(pc++);
      auto op = ins.op;
      switch (op) {
        case Op::Int:
          if (ins.flags != 1 || !Value{ins.a}.small()) return false;
          stack[depth++] = Operand::literal(Value{ins.a}.small_int());
          break;
        case Op::Load:
        case Op::Global:
        case Op::Store:
        case Op::SetGlobal: {
          auto v = variable(ins);
          if (!v) return false;
          if (op == Op::Load || op == Op::Global)
            stack[depth++] = v->next;
          else {
            if (!depth || !condition) return false;
            v->next = stack[depth - 1];
            v->changed = true;
          }
          break;
        }
        case Op::Check:
          // Linker marks checks statically satisfied by any small integer.
          if (ins.flags != 1 || !depth) return false;
          break;
        case Op::Pop:
          if (!depth) return false;
          --depth;
          break;
        case Op::Dup:
          if (!depth) return false;
          stack[depth] = stack[depth - 1];
          ++depth;
          break;
        case Op::Swap:
          if (depth < 2) return false;
          std::swap(stack[depth - 1], stack[depth - 2]);
          break;
        case Op::Jump:
          pc = ins.a;
          break;
        case Op::Eq:
        case Op::Ne:
        case Op::Lt:
        case Op::Le:
        case Op::Gt:
        case Op::Ge: {
          if (condition || depth != 2 || pc >= fn.count()) return false;
          auto branch = fn.op(pc++).op;
          if (branch != Op::JumpTrue && branch != Op::JumpFalse) return false;
          ++instructions;
          a.load(stack[0]);
          a.load(stack[1], 3);
          if (trace)
            trace->operation(op, stack[0], stack[1], 0, branch == Op::JumpTrue);
          a.compare(op, branch == Op::JumpTrue);
          depth = 0;
          condition = true;
          break;
        }
        case Op::Neg:
        case Op::BitNot:
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor: {
          bool unary = op == Op::Neg || op == Op::BitNot;
          if (depth < (unary ? 1u : 2u)) return false;
          auto b = stack[--depth];
          auto lhs =
              unary ? Operand::literal(op == Op::Neg ? 0 : -1) : stack[--depth];
          a.load(lhs);
          a.load(b, 3);
          auto arithmetic = op == Op::Neg      ? Op::Sub
                            : op == Op::BitNot ? Op::BitXor
                                               : op;
          if (trace) trace->operation(arithmetic, lhs, b, temporary);
          a.arithmetic(arithmetic);
          a.store(temporary);
          stack[depth++] = Operand::slot(temporary++);
          break;
        }
        default:
          return false;
      }
    }
    if (!condition || depth || ++instructions > max_program) return false;
    // Parallel assignment. No slot visible to the next trip changes until
    // every overflow guard has passed. Copies also handle swaps and cycles.
    bool writes = false;
    for (U i = 0; i < variables.size(); ++i) {
      const auto& v = variables[i];
      if (!v.changed) continue;
      writes = true;
      if (!v.next.immediate && U(v.next.data) < max_vars) {
        a.load(v.next);
        a.store(staged + i);
      }
    }
    if (!writes) return false;
    for (U i = 0; i < variables.size(); ++i) {
      const auto& v = variables[i];
      if (!v.changed) continue;
      auto operand = v.next;
      if (!operand.immediate && U(operand.data) < max_vars)
        operand = Operand::slot(staged + i);
      a.load(operand);
      a.store(i);
    }
    a.finish();
    return !a.code.empty();
  }

  void dump(const Function& fn, U head, U back, size_t bytes,
            const Trace* trace) const {
    std::fprintf(stderr, "jit %s [%u, %u] %zu bytes\n", fn.name.c_str(), head,
                 back, bytes);
    if (!trace) return;
    for (U i = 0; i < variables.size(); ++i) {
      auto& v = variables[i];
      std::fprintf(stderr, "  %%%u = small_int %s[%u]\n", i,
                   v.global ? "global" : "local", v.index);
    }
    std::fputs(trace->body.c_str(), stderr);
    for (U i = 0; i < variables.size(); ++i)
      if (variables[i].changed)
        std::fprintf(stderr, "  commit %%%u <- %s\n", i,
                     Trace::show(variables[i].next).c_str());
  }

  bool inputs(std::span<Value> locals, std::span<Value> globals,
              I* frame) const {
    for (U i = 0; i < variables.size(); ++i) {
      auto p = variables[i].address(locals, globals);
      if (!p || !p->small()) return false;
      frame[i] = p->small_int();
    }
    return true;
  }
};

// Recursive integer functions use a bounded stack of private frames. Each
// frame mirrors the VM locals and expression stack, including live operands
// across a self-call. The last four words hold control and accounting data.
// There are no native calls, allocated objects or embedded heap pointers.
constexpr U width = 32, frames = 32, limit = 28;
constexpr I empty = INT32_MIN, buffer = INT32_MIN + 1;
struct Recursive {
  const Function* fn;
  U stride = width, high = 0, layout = UINT32_MAX;
  // Symbol/offset pairs, never pointers into the managed heap.
  std::vector<std::pair<U, U>> fields;
  unsigned heat = 0;
  bool rejected = false, array = false;
  uint16_t required_length = 0;
  std::unique_ptr<Region> region;
  // The operand stack is virtual. Each side exit names the slots or
  // immediates needed to materialize its pending operands in the VM.
  struct Snapshot {
    // At most 192 instructions, each with fewer than 28 operands.
    uint16_t start, depth;
    U assigned = 0;
  };
  std::vector<Snapshot> snapshots;
  std::vector<Operand> values;
  explicit Recursive(const Function* f) : fn(f) {}
};
#if defined(__x86_64__) || defined(__aarch64__)
// The first argument points at the current frame, the second at frame zero.
// The remaining arguments are a checked int buffer and its element count.
struct Body : Assembler {
  U stride = width;
  // A private call returns its result in x2/rax. Carry propagates a
  // side exit up the bounded hardware call chain without replaying stores.
  U call() {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0xf81f0ffe);  // str x30,[sp,#-16]!
    U at = pos();
    word(0x94000000);
    word(0xf84107fe);  // ldr x30,[sp],#16
#else
    byte(0xe8);
    U at = pos();
    word(0);
#endif
    return at;
  }
  void target(U at, U dest) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    patch(at, 0x94000000 | (((dest - at) >> 2) & 0x3ffffff));
#else
    patch(at, dest - at - 4);
#endif
  }
  void return_value(bool fail) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(fail ? 0x6b1f03ff : 0xab1f03ff);  // adds xzr,xzr,xzr clears carry
    word(0xd65f03c0);
#else
    emit({fail ? 0xf9u : 0xf8u, 0xc3});
#endif
  }
  U failed() {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    leave_if(2);
#else
    leave_if(0x82);
#endif
    return take();
  }
  U wrapper() {
    entry();
    U start = call(), skip = failed();
    store(0);
    put(stride - 2, 0);
    link(skip, pos());
    finish_body();
    target(start, pos());
    return pos();
  }
  void invoke(U start) {
    descend();
    target(call(), start);
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0x54000043);
    word(0xd65f03c0);  // b.cc +8; ret
#else
    emit({0x73, 1, 0xc3});
#endif
    ascend();
  }

  void emit(std::initializer_list<U> bytes) {
    for (auto x : bytes) byte(x);
  }
  void link(U at, U dest) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    patch(at,
          0x54000000 | (code[at] & 15) | ((((dest - at) >> 2) & 0x7ffff) << 5));
#else
    patch(at, dest - at - 4);
#endif
  }
  U take() {
    U at = exits.back();
    exits.pop_back();
    return at;
  }
  U branch() {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    leave_if(14);
#else
    byte(0xe9);
    exits.push_back(pos());
    word(0);
#endif
    return take();
  }
  void call_guard() {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    // Admit a call iff w7 < 4096 and the last-frame marker is zero.
    word(0xb9400002 | ((stride - 4) << 10));
    word(0x714004ff);  // cmp w7,#4096
    word(0x7a403840);  // ccmp w2,#0,#0,lo
    leave_if(1);
#else
    budget();
    load(Operand::slot(stride - 4));
    load(Operand::literal(0), 3);
    compare(Op::Ne, true);
#endif
  }
  void check_loaded_int() {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    // LDRSW already sign-extended the value. Doubling in w3 sets V
    // exactly when the signed i32 cannot fit a signed 31-bit immediate.
    word(0x2b020043);
    leave_if(6);
#else
    load(Operand::literal(0), 3);
    arithmetic(Op::Add);
#endif
  }
  void put(U dst, I value) {
    load(Operand::literal(value));
    store(dst);
  }
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
  void entry() {
    word(0xd503245f);
    word(0xaa0203e4);
    word(0x2a0303e5);
    word(0x52800006);
    word(0x52800027);
  }
  void charge(U n) {
    if (n) word(0x110000c6 | (n << 10));
  }
  void descend() {
    word(0x110004e7);
    word(0x91000000 | (stride << 12));
  }
  void ascend() { word(0xd1000000 | (stride << 12)); }
  void check_index() {
    word(0xeb05005f);  // cmp x2, x5 (unsigned, before narrowing)
    leave_if(2);
  }
  void access(bool write) { word(write ? 0xb8225883 : 0xb8a25882); }
  void finish_body() {
    word(0xb9000026 | ((stride - 3) << 10));
    word(0xb9000027 | ((stride - 1) << 10));
    word(0xd65f03c0);
  }
#else
  void entry() {
    emit({0xf3, 0x0f, 0x1e, 0xfa, 0x49, 0x89, 0xd0, 0x45, 0x31, 0xd2, 0x41,
          0xbb});
    word(1);
  }
  void charge(U n) {
    if (n) {
      emit({0x41, 0x81, 0xc2});
      word(n);
    }
  }
  void descend() {
    emit({0x41, 0xff, 0xc3, 0x48, 0x81, 0xc7});
    word(stride * 4);
  }
  void ascend() { emit({0x48, 0x83, 0xc7, (256 - stride * 4) & 255}); }
  void budget() {
    emit({0x41, 0x81, 0xfb});
    word(max_trips);
    leave_if(0x83);
  }
  void check_index() {
    emit({0x39, 0xc8});
    leave_if(0x83);
  }
  void access(bool write) {
    if (write)
      emit({0x41, 0x89, 0x14, 0x80});
    else
      emit({0x49, 0x63, 0x04, 0x80});
  }
  void finish_body() {
    emit({0x44, 0x89, 0x56, (stride - 3) * 4, 0x44, 0x89, 0x5e,
          (stride - 1) * 4, 0xc3});
  }
#endif
};

// Tagged record operations use the same bounded calls and exits as integer
// recursion. x4/r8 is the arena; w5/ecx is the current shape. Only valid VM
// values enter these frames. Reject every non-reference tag before a load.
struct RecordBody : Body {
  void field(U slot, bool write) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0x7201085f);
    // Valid references have no tag bits set and are nonzero.
    word(0x7a400844);  // ccmp w2, #0, #4, eq
    leave_if(0);
    word(0x8b224088);
    word(0xb85fc109);
    word(0x6b05013f);
    leave_if(1);
    word((write ? 0xb9000103u : 0xb9400102u) | ((slot - 1) << 10));
    if (write) word(0x2a0303e2);
#else
    byte(0xa9);
    word(0x80000003);
    leave_if(0x85);
    emit({0x85, 0xc0});
    leave_if(0x84);
    emit({0x41, 0x39, 0x4c, 0x00, 0xfc});
    leave_if(0x85);
    if (write)
      emit({0x41, 0x89, 0x54, 0, 4 * (slot - 1), 0x89, 0xd0});
    else
      emit({0x41, 0x8b, 0x44, 0, 4 * (slot - 1)});
#endif
  }
  void not_nil() {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0x7100005f);
    leave_if(0);
#else
    emit({0x85, 0xc0});
    leave_if(0x84);
#endif
  }
  void test_nil(bool eq) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0xf100007f);
    leave_if(1);
    word(0x7100005f);
    word(eq ? 0x1a9f17e2 : 0x1a9f07e2);
    word(0x531e7442);
    word(0x32010042);
#else
    emit({0x85, 0xd2});
    leave_if(0x85);
    emit({0x85, 0xc0, 0x0f, eq ? 0x94u : 0x95u, 0xc0, 0x0f, 0xb6, 0xc0, 0xc1,
          0xe0, 2, 0x0d});
    word(0x80000000);
#endif
  }
  U condition(bool yes) {
    // Only nil and false (0x80000000) become zero after this shift.
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0x2b020042);
    leave_if(yes ? 1 : 0);
#else
    emit({0x01, 0xc0});
    leave_if(yes ? 0x85 : 0x84);
#endif
    return take();
  }
  void construct(U first, U n) {
    static_assert(offsetof(Heap::RecordSpace, cursor) == 8 &&
                  offsetof(Heap::RecordSpace, bound) == 12);
    // cursor and bound are byte offsets into the word arena. Guard before
    // the first store, then publish exactly one fully initialized record.
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0xb9400882);
    word(0xb9400c83);
    word(0x6b03005f);
    leave_if(2);
    word(0xf9400088);
    word(0x8b224108);
    word(0xb9000105);
    for (U j = 0; j < n; j++) {
      word(0xb9400003 | ((first + j) << 10));
      word(0xb9000103 | ((1 + j) << 10));
    }
    word(0x11000043 | ((n + 1) << 12));
    word(0xb9000883);
    word(0x11001042);
#else
    emit({0x41, 0x8b, 0x40, 8, 0x41, 0x3b, 0x40, 12});
    leave_if(0x83);
    emit({0x4d, 0x8b, 0x08, 0x41, 0x89, 0x0c, 0x01});
    for (U j = 0; j < n; j++) {
      emit({0x8b, 0x57, (first + j) * 4, 0x41, 0x89, 0x54, 0x01, (j + 1) * 4});
    }
    emit({0x41, 0x81, 0x40, 8});
    word(4 * (n + 1));
    emit({0x83, 0xc0, 4});
#endif
  }
  void tagged_math(Op op) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    word(0x0a030048);  // and w8, w2, w3
    word(0x7200011f);  // tst w8, #1: both operands must be small
    leave_if(0);
    if (op == Op::Gt) {
      word(0xeb03005f);
      word(0x1a9fd7e2);
      word(0x531e7442);
      word(0x32010042);
      return;
    }
    if (op == Op::Add) {
      word(0xd1000442);
      word(0x8b030042);
    } else {
      word(0xcb030042);
      word(0x91000442);
    }
    word(0x93407c43);
    word(0xeb03005f);
    leave_if(1);
#else
    emit({0xa8, 1});
    leave_if(0x84);
    emit({0xf6, 0xc2, 1});
    leave_if(0x84);
    if (op == Op::Gt) {
      emit({0x39, 0xd0, 0x0f, 0x9f, 0xc0, 0x0f, 0xb6, 0xc0, 0xc1, 0xe0, 2,
            0x0d});
      word(0x80000000);
      return;
    }
    if (op == Op::Add)
      emit({0x48, 0x8d, 0x44, 0x10, 0xff});
    else
      emit({0x48, 0x29, 0xd0, 0x48, 0xff, 0xc0});
    emit({0x48, 0x63, 0xd0, 0x48, 0x39, 0xd0});
    leave_if(0x85);
#endif
  }
};

// Inline a pure projection, including a nil-default branch on its non-nil
// path. A missing value exits before the call, so the VM chooses the default.
bool projection(const Function& f, U& symbol, U& cost) {
  if (f.arity != 1 || f.variadic || !f.captures.empty() ||
      f.flavor != Flavor::Plain || f.count() < 3 || f.op(0).op != Op::Load ||
      f.op(0).a || f.op(1).op != Op::Field)
    return false;
  symbol = f.op(1).a;
  if (f.op(2).op == Op::Return) {
    cost = 3;
    return true;
  }
  if (f.count() < 10 || f.op(2).op != Op::Null || f.op(3).op != Op::Eq ||
      f.op(4).op != Op::JumpFalse || f.op(4).a != 7 || f.op(7).op != Op::Load ||
      f.op(7).a || f.op(8).op != Op::Field || f.op(8).a != symbol ||
      f.op(9).op != Op::Return)
    return false;
  cost = 8;
  return true;
}

bool compile_record(Recursive& r, const Unit& u, U id, RecordBody& a,
                    Heap& heap, Value first) {
  const auto& f = *r.fn;
  U n = U(f.count());
  if (f.arity != 1 || f.locals < 1 || f.locals >= limit || !n || n > 192 ||
      !f.captures.empty() || f.op(n - 1).op != Op::Return)
    return false;
  std::vector<U> depth(n, UINT32_MAX), labels(n);
  struct Edge {
    U site, pc;
  };
  std::vector<Edge> jumps, fail;
  depth[0] = f.locals;
  r.snapshots.resize(n);
  a.stride = r.stride;
  U begin = a.wrapper();
  for (U slot = 1; slot < f.locals; slot++) a.put(slot, 0);
  bool recursive = false;
  for (U pc = 0; pc < n; ++pc) {
    U top = depth[pc];
    if (top == UINT32_MAX) continue;
    if (!top || top >= limit) return false;
    r.high = std::max(r.high, top);
    labels[pc] = a.pos();
    auto x = f.op(pc);
    U arg = x.a, cost = 1;
    auto merge = [&](U to) {
      if (to <= pc || to >= n || (depth[to] != UINT32_MAX && depth[to] != top))
        return false;
      depth[to] = top;
      return true;
    };
    auto load = [&](U slot, U reg = 2) { a.load(Operand::slot(slot), reg); };
    auto field = [&](U name, bool write) {
      if (r.layout != UINT32_MAX) return false;
      U offset = heap.field_offset(first, u.module.strings.at(name));
      if (!offset) return false;
      auto key = std::pair{name, offset};
      if (std::find(r.fields.begin(), r.fields.end(), key) == r.fields.end())
        r.fields.push_back(key);
      a.field(offset, write);
      return true;
    };
    switch (x.op) {
      case Op::Load:
        if (arg >= f.locals) return false;
        load(arg);
        a.store(top++);
        break;
      case Op::Store:
        if (arg >= f.locals || top <= f.locals) return false;
        load(top - 1);
        a.store(arg);
        break;
      case Op::Object:
        if (x.flags != 1 || arg != r.layout || arg >= u.records.size() ||
            x.b != u.records[arg].size() || !x.b || top < f.locals + x.b)
          return false;
        top -= x.b;
        a.construct(top, x.b);
        a.store(top++);
        break;
      case Op::Dup:
        if (top <= f.locals) return false;
        load(top - 1);
        a.store(top++);
        break;
      case Op::Pop:
        if (top <= f.locals) return false;
        --top;
        break;
      case Op::Null:
      case Op::True:
      case Op::False:
        a.put(top++,
              x.op == Op::Null ? 0 : I(heap.boolean(x.op == Op::True).bits));
        break;
      case Op::Int:
        if (x.flags != 1) return false;
        a.put(top++, I(arg));
        break;
      case Op::Field:
      case Op::SetField: {
        bool write = x.op == Op::SetField;
        if (top < f.locals + (write ? 2u : 1u)) return false;
        if (write) load(--top, 3);
        load(top - 1);
        if (!field(arg, write)) return false;
        a.store(top - 1);
        break;
      }
      case Op::Eq:
      case Op::Ne:
      case Op::Gt:
      case Op::Sub:
      case Op::Add:
        if (top < f.locals + 2) return false;
        load(--top, 3);
        load(top - 1);
        if (x.op != Op::Eq && x.op != Op::Ne)
          a.tagged_math(x.op);
        else
          a.test_nil(x.op == Op::Eq);
        a.store(top - 1);
        break;
      case Op::Jump:
        if (x.flags || !merge(arg)) return false;
        a.charge(1);
        jumps.push_back({a.branch(), arg});
        continue;
      case Op::JumpFalse:
      case Op::JumpTrue:
        if (top <= f.locals) return false;
        load(--top);
        if (!merge(arg)) return false;
        a.charge(1);
        jumps.push_back({a.condition(x.op == Op::JumpTrue), arg});
        cost = 0;
        break;
      case Op::Call: {
        if (top <= f.locals || x.b != 1 || x.flags == 2 ||
            arg >= u.calls.size())
          return false;
        const auto& target = u.calls[arg];
        if (target.global || target.unit != &u) return false;
        if (target.index != id) {
          U name, extra;
          if (!projection(u.module.functions[target.index], name, extra))
            return false;
          load(top - 1);
          if (!field(name, false)) return false;
          if (extra > 3) a.not_nil();
          a.store(top - 1);
          cost += extra;
          break;
        }
        recursive = true;
        a.call_guard();
        a.charge(1);
        cost = 0;
        load(top - 1);
        a.store(r.stride);
        a.put(r.stride - 2, I(pc));
        a.invoke(begin);
        a.store(top - 1);
        break;
      }
      case Op::Return:
        if (top != f.locals + 1) return false;
        load(f.locals);
        a.charge(1);
        a.return_value(false);
        continue;
      default:
        return false;
    }
    if (!merge(pc + 1)) return false;
    a.charge(cost);
    r.snapshots[pc] = {0, uint16_t(depth[pc] - f.locals)};
    while (!a.exits.empty()) fail.push_back({a.take(), pc});
  }
  for (auto e : jumps) a.link(e.site, labels[e.pc]);
  for (auto e : fail) {
    a.link(e.site, a.pos());
    a.put(r.stride - 2, ~I(e.pc));
    a.return_value(true);
  }
  return recursive && (!r.fields.empty() || r.layout != UINT32_MAX);
}

// Private recursive convention. Keep local and expression slots in
// caller-saved x9..x15 within a basic block. Materialize the live set
// before a call or join and the pre-instruction set on a side exit.
struct FrameValues {
  Body& a;
  U first;
  U cached = 0;
  U forwarded = UINT32_MAX, after = 0;

  void load(Operand v, U dst = 2) {
    if (!v.immediate) {
      U slot = U(v.data);
      if (dst == 2 && slot == forwarded && a.pos() == after) return;
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
      if (cached & (1u << slot)) {
        a.word(0xaa0003e0 | ((9 + slot - first) << 16) | dst);
        return;
      }
#endif
    }
    a.load(v, dst);
  }
  void store(U slot) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    if (slot >= first && slot - first < 7) {
      a.word(0xaa0203e0 | (9 + slot - first));
      cached |= 1u << slot;
    } else
#endif
      a.store(slot);
    forwarded = slot;
    after = a.pos();
  }
  void spill(U mask) {
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
    while (mask) {
      U slot = std::countr_zero(mask);
      a.word(0xb9000000 | (slot << 10) | (9 + slot - first));
      mask &= mask - 1;
    }
#else
    (void)mask;
#endif
  }
  void flush() {
    spill(cached);
    cached = 0;
    forwarded = UINT32_MAX;
  }
};

bool compile_body(Recursive& r, const Unit& unit, U id, Body& a) {
  auto& f = *r.fn;
  U n = U(f.count()), top = f.locals;
  if (!n || n > 192 || !f.arity || f.arity > top || top >= limit ||
      !f.captures.empty() || f.op(f.count() - 1).op != Op::Return)
    return false;
  r.snapshots.resize(n);
  std::array<Operand, limit> values{};
  U assigned = (1u << f.arity) - 1;
  std::vector<U> incoming(n, UINT32_MAX);
  std::vector<U> labels(n, UINT32_MAX), returns, joins(n);
  struct Edge {
    U loc, pc, uncharged = 0, spill = 0;
  };
  std::vector<Edge> jumps, fail;
  bool self_call = false;
  for (U k = 0; k < n; k++) {
    auto ins = f.op(k);
    if (ins.op == Op::Get || ins.op == Op::Set) r.array = true;
    if (ins.op == Op::Jump || ins.op == Op::JumpTrue ||
        ins.op == Op::JumpFalse) {
      if (ins.a >= n) return false;
      joins[ins.a] = 1;
    }
  }
  a.stride = r.stride;
  U begin = a.wrapper();
  FrameValues slots{a, f.arity};
  const U locals = (1u << f.locals) - 1;
  bool reachable = true;
  bool is_array[limit] = {};
  // The array view cannot change in this region, including across self
  // calls. Facts from a single predecessor are discarded at every join.
  // Hoist literal bounds in the unconditional prefix to the region
  // entry. A short view takes the VM path before any native store.
  bool prefix = true;
  U known_length = r.required_length;
  U checked_pc = UINT32_MAX;
  U pending = 0;
  for (U pc = 0; pc < n; ++pc) {
    if (joins[pc]) {
      if (reachable && top != f.locals) return false;
      a.charge(pending);
      pending = 0;
      slots.flush();
      known_length = r.required_length;
      assigned = reachable ? assigned & incoming[pc] : incoming[pc];
      reachable = true;
      top = f.locals;
    }
    if (!reachable) continue;
    labels[pc] = a.pos();
    auto ins = f.op(pc);
    U arg = ins.a, depth = top - f.locals;
    auto op = ins.op;
    if (op == Op::Jump || op == Op::Call || op == Op::Return ||
        (op >= Op::Eq && op <= Op::Ge))
      prefix = false;
    // A popped temporary may still have a register but is no longer
    // part of the operand stack. A literal or alias can reuse its slot.
    U live = locals;
    for (U j = f.locals; j < top; ++j)
      if (!values[j].immediate) live |= 1u << U(values[j].data);
    slots.cached &= live;
    U before_regs = slots.cached;
    auto before = values;
    auto snapshot = [&](U site) {
      r.snapshots[site] = {uint16_t(r.values.size()), uint16_t(depth),
                           assigned};
      r.values.insert(r.values.end(), before.begin() + f.locals,
                      before.begin() + f.locals + depth);
    };
    // Forward an arithmetic result directly into a local if the following
    // store is its sole consumer. No branch can enter the fused sequence.
    auto result = [&](U slot) {
      U dest = slot;
      if (slot == f.locals && pc + 2 < n && !joins[pc + 1] && !joins[pc + 2] &&
          f.op(pc + 1).op == Op::Store && f.op(pc + 2).op == Op::Pop)
        dest = f.op(pc + 1).a;
      if (dest < limit) slots.store(dest);
      values[slot] = Operand::slot(dest);
    };
    r.high = std::max(r.high, top);
    if (top >= limit) return false;
    auto ints = [&](U k) {
      if (depth < k) return false;
      for (U j = 1; j <= k; j++)
        if (is_array[top - j]) return false;
      return true;
    };
    switch (op) {
      case Op::Load:
        if (arg >= limit || arg >= f.locals) return false;
        is_array[top] = r.array && arg == 0;
        if (!(assigned & (1u << arg))) return false;
        values[top++] = Operand::slot(arg);
        break;
      case Op::Int:
        if (ins.flags != 1 || !Value{arg}.small()) return false;
        is_array[top] = false;
        values[top++] = Operand::literal(Value{arg}.small_int());
        break;
      case Op::Store:
        if (!ints(1) || arg >= limit || arg >= f.locals ||
            (r.array && arg == 0))
          return false;
        if (depth != 1) return false;
        if (values[top - 1].immediate || U(values[top - 1].data) != arg) {
          slots.load(values[top - 1]);
          slots.store(arg);
        }
        assigned |= 1u << arg;
        values[top - 1] = Operand::slot(arg);
        break;
      case Op::Pop:
        if (!depth) return false;
        --top;
        break;
      case Op::Get:
      case Op::Set: {
        bool write = op == Op::Set;
        U k = write ? 3 : 2;
        if (depth < k || !is_array[top - k] || !ints(k - 1)) return false;
        top -= k;
        slots.load(values[top + 1]);
        if (write) slots.load(values[top + 2], 3);
        auto index = values[top + 1];
        if (prefix && index.immediate && U(index.data) < UINT16_MAX) {
          known_length = std::max(known_length, U(index.data) + 1);
          r.required_length = uint16_t(known_length);
        }
        if (pc != checked_pc &&
            (!index.immediate || U(index.data) >= known_length)) {
          a.check_index();
          if (index.immediate && index.data >= 0)
            known_length = U(index.data) + 1;
        }
        a.access(write);
        if (write) {
          if (pc + 1 >= n || f.op(pc + 1).op != Op::Pop) {
            slots.load(values[top + 2]);
            result(top);
          }
        } else {
          a.check_loaded_int();
          result(top);
        }
        is_array[top] = false;
        ++top;
        break;
      }
      case Op::Add:
      case Op::Sub:
      case Op::Mul:
      case Op::Mod:
      case Op::Div:
      case Op::BitAnd:
      case Op::BitOr:
      case Op::BitXor:
        if (!ints(2)) return false;
#if defined(__aarch64__) || defined(SJ_TEST_EMIT_ARM64)
        // An immediately consumed index can use one full-width unsigned
        // comparison for the small-int range, nonnegativity and bounds.
        // A failed guard resumes BEFORE arithmetic, including its cost.
        if (depth >= 3 && is_array[top - 3] &&
            (op == Op::Add || op == Op::Sub || op == Op::Mul)) {
          U next = pc + 1;
          auto factor = values[top - 1];
          U offset = 0;
          // For k > d >= 0, 0 <= x*k+d < count also proves x*k
          // fits the signed small-int range. No intermediate may escape.
          if (op == Op::Mul && factor.immediate && factor.data > 0 &&
              next + 1 < n && !joins[next] && !joins[next + 1] &&
              f.op(next).op == Op::Int && f.op(next).flags == 1 &&
              f.op(next + 1).op == Op::Add) {
            Value v{f.op(next).a};
            if (v.small() && U(v.small_int()) < U(factor.data)) {
              offset = U(v.small_int());
              next += 2;
            }
          }
          if (next < n && !joins[next] &&
              (f.op(next).op == Op::Load || f.op(next).op == Op::Int) &&
              next + 1 < n && !joins[next + 1] && f.op(next + 1).op == Op::Set)
            checked_pc = next + 1;
          else if (next < n && !joins[next] && f.op(next).op == Op::Get)
            checked_pc = next;
          if (checked_pc > pc && checked_pc < n) {
            slots.load(values[top - 2]);
            if (op == Op::Mul && factor.immediate && factor.data > 0 &&
                std::has_single_bit(U(factor.data))) {
              if (offset) slots.load(Operand::literal(I(offset)), 3);
              // add x2, x3 (or xzr), x2, lsl #shift
              a.word((offset ? 0x8b020062u : 0x8b0203e2u) |
                     (U(std::countr_zero(U(factor.data))) << 10));
            } else {
              slots.load(factor, 3);
              a.word(op == Op::Mul   ? 0x9b037c42
                     : op == Op::Add ? 0x8b030042
                                     : 0xcb030042);
              if (offset) {
                slots.load(Operand::literal(I(offset)), 3);
                a.word(0x8b030042);
              }
            }
            a.check_index();
            snapshot(pc);
            fail.push_back({a.take(), pc, pending, before_regs});
            pending += next - pc - 1;
            pc = next - 1;
            result(top - 2);
            --top;
            break;
          }
        }
#endif
        slots.load(values[top - 2]);
        slots.load(values[top - 1], 3);
        a.arithmetic(op);
        result(top - 2);
        --top;
        break;
      case Op::Eq:
      case Op::Ne:
      case Op::Lt:
      case Op::Le:
      case Op::Gt:
      case Op::Ge: {
        if (depth != 2 || !ints(2) || pc + 1 >= n || joins[pc + 1])
          return false;
        auto test = f.op(++pc);
        if ((test.op != Op::JumpTrue && test.op != Op::JumpFalse) ||
            test.a <= pc)
          return false;
        slots.flush();
        a.charge(pending + 2);
        pending = 0;
        slots.load(values[top - 2]);
        slots.load(values[top - 1], 3);
        a.compare(op, test.op == Op::JumpTrue);
        top -= 2;
        incoming[test.a] &= assigned;
        jumps.push_back({a.take(), test.a});
        continue;
      }
      case Op::Jump:
        if (depth || arg <= pc || ins.flags) return false;
        slots.flush();
        a.charge(pending + 1);
        pending = 0;
        incoming[arg] &= assigned;
        jumps.push_back({a.branch(), arg});
        reachable = false;
        continue;
      case Op::Call: {
        if (ins.flags == 2 || ins.b != f.arity || depth < ins.b ||
            arg >= unit.calls.size())
          return false;
        auto& b = unit.calls[arg];
        if (b.global || b.unit != &unit || b.index != id) return false;
        for (U j = 0; j < ins.b; j++)
          if (is_array[top - ins.b + j] != (r.array && j == 0)) return false;
        a.charge(pending);
        pending = 0;
        snapshot(pc);
        a.call_guard();
        a.charge(1);
        top -= ins.b;
        // The verified array parameter always aliases the same view.
        // Its base and count already live in registers for the entire call.
        for (U j = r.array ? 1 : 0; j < ins.b; j++) {
          slots.load(values[top + j]);
          a.store(r.stride + j);
        }
        // Argument temporaries have already reached the child frame.
        // The suspended caller only needs the operands below them.
        slots.cached &= (1u << top) - 1;
        slots.flush();
        a.put(r.stride - 2, I(pc));
        a.invoke(begin);
        self_call = true;
        is_array[top] = false;

        result(top++);
        while (!a.exits.empty()) fail.push_back({a.take(), pc, 0, before_regs});
        continue;
      }
      case Op::Return:
        if (depth != 1 || !ints(1)) return false;
        a.charge(pending + 1);
        pending = 0;
        slots.load(values[top - 1]);
        returns.push_back(a.branch());
        reachable = false;
        continue;
      default:
        return false;
    }
    if (!a.exits.empty()) {
      snapshot(pc);
      // Guard exits resume before the faulting opcode, preserving prior writes.
      while (!a.exits.empty())
        fail.push_back({a.take(), pc, pending, before_regs});
    }
    ++pending;
  }
  if (reachable || !self_call || returns.empty()) return false;
  for (auto e : jumps) {
    if (labels[e.pc] == UINT32_MAX) return false;
    a.link(e.loc, labels[e.pc]);
  }
  for (U at : returns) a.link(at, a.pos());
  a.return_value(false);
  // Multiple guards of one instruction share the same cold continuation.
  U last = UINT32_MAX, target = 0;
  for (auto e : fail) {
    if (last == e.pc) {
      a.link(e.loc, target);
      continue;
    }
    last = e.pc;
    target = a.pos();
    a.link(e.loc, target);
    slots.spill(e.spill);
    a.charge(e.uncharged);
    a.put(r.stride - 2, ~I(e.pc));
    a.return_value(true);
  }
  return true;
}
#endif

struct Site {
  const Function* fn;
  U head, back;
  unsigned heat = 0;
  bool rejected = false;
  std::unique_ptr<Region> region;
};
}  // namespace

struct RegionJit::State {
  CodePages pool;
  U allocated = 0, last_stride = 0;
  std::vector<Site> sites;
  std::vector<Recursive> functions;
  std::unique_ptr<I[]> scratch;
};
RegionJit::RegionJit() = default;
RegionJit::~RegionJit() = default;

bool RegionJit::recurse(const Unit& unit, U id, Heap& heap,
                        std::vector<Value>& stack, size_t& base, U& pc,
                        std::vector<Continuation>& callers, unsigned threshold,
                        size_t until_gc, bool lookup_only) {
#if defined(__x86_64__) || defined(__aarch64__)
  if (callers.size() + frames >= 65535 || base + frames * width >= 1024 * 1024)
    return true;
  auto& fn = unit.module.functions[id];
  if (!state) state = std::make_unique<State>();
  auto& entries = state->functions;
  auto it = std::find_if(entries.begin(), entries.end(),
                         [&](auto& r) { return r.fn == &fn; });
  if (lookup_only && (it == entries.end() || !it->region)) return false;
  if (it == entries.end()) {
    if (entries.size() >= max_regions) return false;
    entries.emplace_back(&fn);
    it = entries.end() - 1;
  }
  auto& r = *it;
  if (r.rejected) return false;
  if (!r.region) {
    if (++r.heat < threshold) return true;
    RecordBody a;
    auto region = std::make_unique<Region>();
    if (fn.arity == 1 && fn.count() <= 192) {
      for (U pc = 0; pc < fn.count(); pc++) {
        auto ins = fn.op(pc);
        if (ins.op == Op::Object && ins.flags == 1) r.layout = ins.a;
      }
    }
    auto translate = [&]() {
      if (r.layout != UINT32_MAX ||
          (fn.arity == 1 && heap.record_view(stack[base]).words))
        return compile_record(r, unit, id, a, heap, stack[base]);
      return compile_body(r, unit, id, a);
    };
    bool valid = translate();
    if (valid && r.high + 4 < width) {
      r.stride = r.high + 4;
      a.code.clear();
      a.exits.clear();
      r.snapshots.clear();
      r.values.clear();
      valid = translate();
    }
    if (!valid || !(region->memory = state->pool.install(a.code, *this))) {
      r.rejected = true;
      std::vector<Recursive::Snapshot>().swap(r.snapshots);
      std::vector<Operand>().swap(r.values);
      r.fields.clear();
      return false;
    }
    if (dump_jit)
      std::fprintf(
          stderr, "jit frame %s stride=%u bytes, exits=%zu, values=%zu\n",
          fn.name.c_str(), r.stride * 4, r.snapshots.size(), r.values.size());
    r.region = std::move(region);
    ++compiles;
    bytes += a.code.size();
    if (dump_jit || dump_ir)
      std::fprintf(stderr, "jit recursive %s %zu bytes\n", fn.name.c_str(),
                   a.code.size());
  }
  auto first = stack[base];
  Heap::LoopView view;
  bool constructor = r.layout != UINT32_MAX;
  bool tagged = constructor || !r.fields.empty();
  if (tagged && !constructor) {
    auto arena = heap.record_view(first);
    if (!arena.words) return true;
    for (auto [name, offset] : r.fields)
      if (heap.field_offset(first, unit.module.strings[name]) != offset)
        return true;
    view.data = arena.words;
    view.count = arena.shape;
  } else if (r.array) {
    view = heap.loop_view(first);
    if (view.layout != Heap::LoopView::Integers ||
        view.count < r.required_length)
      return true;
    // Larger indices require VM numbers even when the backing view is larger.
    view.count = std::min(view.count, 1u << 30);
  }
  for (U i = r.array || tagged; i < fn.arity; i++)
    if (!stack[base + i].small()) return true;
  U stride = r.stride;
  if (state->allocated < stride) {
    state->scratch = std::make_unique<I[]>(stride * frames);
    state->allocated = stride;
    scratch_bytes = stride * frames * sizeof(I);
  }
  if (state->last_stride != stride) {
    for (U i = 1; i <= frames; i++)
      state->scratch[i * stride - 4] = i == frames;
    state->last_stride = stride;
  }
  auto data = state->scratch.get();
  for (U i = 0; i < fn.arity; i++)
    data[i] = tagged          ? I(first.bits)
              : r.array && !i ? buffer
                              : stack[base + i].small_int();
  Heap::RecordSpace space{};
  if (constructor) {
    space = heap.reserve_records(&unit.records.at(r.layout), until_gc);
    if (!space.words) return true;
    view.data = &space;
    view.count = space.shape;
  }
  using Run = void (*)(I*, I*, void*, U);
  reinterpret_cast<Run>(r.region->memory)(data, data, view.data, view.count);
  ++runs;
  if (constructor) native_allocations += heap.commit_records(space);
  instructions += data[stride - 3];
  recursive_calls += data[stride - 1];
  if (tagged) record_calls += data[stride - 1];
  if (!data[stride - 2]) {
    // Let the normal VM return path pop the outer continuation.
    stack.push_back(tagged ? Value{U(data[0])} : Value::immediate(data[0]));
    pc = U(fn.count() - 1);
    --instructions;
    return true;
  }
  // A guard or poll can fire deep in a call. Recreate each suspended frame
  // below its argument list, then resume exactly at the failing instruction.
  ++recursive_exits;
  stack.resize(base);
  for (U i = 0; i < frames; ++i, data += stride) {
    bool last = data[stride - 2] < 0;
    pc = U(last ? ~data[stride - 2] : data[stride - 2]);
    auto saved = r.snapshots[pc];
    U end = fn.locals + saved.depth - (last ? 0 : fn.arity);
    for (U j = 0; j < end; j++) {
      if (tagged) {
        stack.push_back(Value{U(data[j])});
        continue;
      }
      // Only definitely assigned locals can ever be loaded in this
      // verified forward CFG. Rebuild nils here, not on every native entry.
      if (j < fn.locals && !(saved.assigned & (1u << j))) {
        stack.push_back(Value{});
        continue;
      }
      auto operand = j < fn.locals ? Operand::slot(j)
                                   : r.values[saved.start + j - fn.locals];
      if (r.array && !operand.immediate && operand.data == 0) {
        stack.push_back(first);
        continue;
      }
      I v = operand.immediate ? operand.data : data[operand.data];
      stack.push_back(v == empty    ? Value{}
                      : v == buffer ? first
                                    : Value::immediate(v));
    }
    if (last) {
      if (fn.op(pc).op == Op::Call &&
          data == state->scratch.get() + (frames - 1) * stride)
        ++depth_exits;
      else if (fn.op(pc).op == Op::Call &&
               state->scratch[stride - 1] >= I(max_trips))
        ++budget_exits;
      else
        ++guard_exits;
      return true;
    }
    callers.push_back({pc + 1, U(base), fn.arity});
    base = stack.size();
  }
#endif
  return false;
}

void RegionJit::prepare(const Module& module) {
  for (const auto& fn : module.functions) {
    for (U back = 0; back < fn.count(); ++back) {
      if (compiles >= max_regions) return;
      const auto& ins = fn.op(back);
      if (ins.op != Op::Jump || ins.a >= back) continue;
      if (!state) state = std::make_unique<State>();
      auto region = std::make_unique<Region>();
      Assembler a;
      Trace trace;
      if (!region->translate(a, fn, ins.a, back, dump_ir ? &trace : nullptr) ||
          !(region->memory = state->pool.install(a.code, *this)))
        continue;
      if (dump_jit || dump_ir)
        region->dump(fn, ins.a, back, a.code.size(),
                     dump_ir ? &trace : nullptr);
      state->sites.push_back({&fn, ins.a, back, 0, false, std::move(region)});
      bytes += a.code.size();
      ++compiles;
    }
  }
}

bool RegionJit::enter(const Function& fn, U head, U back,
                      std::span<Value> locals, std::span<Value> globals,
                      unsigned threshold, const RegionJit* prepared,
                      uint32_t* rejected, LoopContext* loop) {
  if (head >= back || back >= fn.count() || fn.op(back).op != Op::Jump ||
      fn.op(back).a != head)
    return false;
  I frame[frame_words];
  auto run = [&](const Region& r) {
    using Run = U (*)(I*);
    U completed = reinterpret_cast<Run>(r.memory)(frame);
    if (!completed) return false;
    for (U i = 0; i < r.variables.size(); ++i) {
      const auto& v = r.variables[i];
      if (v.changed) *v.address(locals, globals) = Value::immediate(frame[i]);
    }
    ++runs;
    steps += completed;
    instructions += std::uint64_t(completed) * r.instructions;
    return true;
  };
  // A preloaded image contains no VM values or writable counters.
  // Each caller still checks the current frame and owns all accounting.
  if (prepared && prepared->state) {
    for (const auto& s : prepared->state->sites) {
      if (s.fn != &fn || s.head != head || s.back != back) continue;
      if (!s.region->inputs(locals, globals, frame) || !run(*s.region))
        return false;
      ++prepared_runs;
      return true;
    }
  }
  if (!state) state = std::make_unique<State>();
  auto& sites = state->sites;
  auto site = std::find_if(sites.begin(), sites.end(), [&](const Site& s) {
    return s.fn == &fn && s.head == head && s.back == back;
  });
  if (site == sites.end()) {
    if (sites.size() >= max_regions) return false;
    sites.push_back({&fn, head, back, 0, false, {}});
    site = sites.end() - 1;
  }
  if (site->rejected) {
    if (rejected) *rejected = back;
    return false;
  }
  auto execute = [&](Region& r) {
    if (!r.numeric) return r.inputs(locals, globals, frame) && run(r);
    U n = 0;
    uint64_t work = 0;
    if (!loop || !r.numeric->run(r.memory, locals, *loop, n, work))
      return false;
    ++runs;
    steps += n;
    instructions += work;
    return true;
  };
  if (site->region && site->region->memory) return execute(*site->region);
  if (++site->heat < threshold) return false;
  {
    auto region = std::make_unique<Region>();
    Assembler a;
    Trace trace;
    bool integer =
        region->translate(a, fn, head, back, dump_ir ? &trace : nullptr);
    if (!integer || !region->inputs(locals, globals, frame)) {
      a.code.clear();
      if (loop)
        region->numeric = NativeLoop::compile(fn, head, back, locals, *loop,
                                              a.code, dump_jit || dump_ir);
      if (!region->numeric) {
        if (integer)
          site->heat = 0;
        else {
          site->rejected = true;
          if (rejected) *rejected = back;
        }
        return false;
      }
    }
    if (!(region->memory = state->pool.install(a.code, *this))) {
      site->rejected = true;
      return false;
    }
    if (!region->numeric && (dump_jit || dump_ir))
      region->dump(fn, head, back, a.code.size(), dump_ir ? &trace : nullptr);
    site->region = std::move(region);
    bytes += a.code.size();
    ++compiles;
  }

  return execute(*site->region);
}
}  // namespace sj
