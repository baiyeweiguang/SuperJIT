#include "jit.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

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
    word(0x93407843);  // sbfx x3, x2, #0, #31
    word(0xeb03005f);  // cmp x2, x3
    leave_if(1);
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

struct Region {
  std::vector<Variable> variables;
  U instructions = 0;
  std::unique_ptr<NativeLoop> numeric;
  void* memory = nullptr;
  std::size_t mapped = 0;

  Region() = default;
  Region(const Region&) = delete;
  Region& operator=(const Region&) = delete;
  ~Region() {
    if (memory) munmap(memory, mapped);
  }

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
      if (pc >= fn.code.size() || ++instructions >= max_program) return false;
      const auto& ins = fn.code[pc++];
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
          if (condition || depth != 2 || pc >= fn.code.size()) return false;
          auto branch = fn.code[pc++].op;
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

  bool install(const std::vector<std::uint8_t>& code) {
    if (code.empty() || code.size() > 16384) return false;
    // mmap returns an aligned base. mprotect and munmap cover all pages
    // intersecting this byte range, including the final partial page.
    mapped = code.size();
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    int prot = PROT_READ | PROT_WRITE;
#if defined(__APPLE__) && defined(__aarch64__) && defined(MAP_JIT)
    if (!pthread_jit_write_protect_supported_np()) return false;
    flags |= MAP_JIT;
    prot |= PROT_EXEC;
#endif
    void* p = mmap(nullptr, mapped, prot, flags, -1, 0);
    if (p == MAP_FAILED) return false;
    memory = p;
#if defined(__APPLE__) && defined(__aarch64__) && defined(MAP_JIT)
    pthread_jit_write_protect_np(0);
    std::memcpy(p, code.data(), code.size());
    pthread_jit_write_protect_np(1);
#else
    std::memcpy(p, code.data(), code.size());
    if (mprotect(p, mapped, PROT_READ | PROT_EXEC) != 0) return false;
#endif
    auto start = static_cast<char*>(p);
    __builtin___clear_cache(start, start + code.size());
    return true;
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
constexpr U width = 32, frames = 32, limit = 28, work = 29, resume = 30,
            calls = 31;
constexpr I empty = INT32_MIN, buffer = INT32_MIN + 1;
struct Recursive {
  const Function* fn;
  unsigned heat = 0;
  bool rejected = false, array = false;
  std::unique_ptr<Region> region;
  // The operand stack is virtual. Each side exit names the slots or
  // immediates needed to materialize its pending operands in the VM.
  struct Snapshot {
    U start, depth;
  };
  std::vector<Snapshot> snapshots;
  std::vector<Operand> values;
  explicit Recursive(const Function* f) : fn(f) {}
};
#if defined(__x86_64__) || defined(__aarch64__)
// The first argument points at the current frame, the second at frame zero.
// The remaining arguments are a checked int buffer and its element count.
struct Body : Assembler {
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
    word(0x91020000);  // ++calls, frame += 128
  }
  void ascend() { word(0xd1020000); }
  U root() {
    word(0xeb01001f);
    leave_if(0);
    return take();
  }
  void budget() {
    word(0x714004ff);
    leave_if(2);
  }  // cmp w7, #4096
  void access(bool write) {
    word(0x6b05005f);
    leave_if(2);
    word(write ? 0xb8225883 : 0xb8a25882);
  }
  void finish_body() {
    word(0xb9000026 | (work << 10));
    word(0xb9000027 | (calls << 10));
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
    word(128);
  }
  void ascend() { emit({0x48, 0x83, 0xc7, 0x80}); }
  U root() {
    emit({0x48, 0x39, 0xf7});
    leave_if(0x84);
    return take();
  }
  void budget() {
    emit({0x41, 0x81, 0xfb});
    word(max_trips);
    leave_if(0x83);
  }
  void access(bool write) {
    emit({0x39, 0xc8});
    leave_if(0x83);
    if (write)
      emit({0x41, 0x89, 0x14, 0x80});
    else
      emit({0x49, 0x63, 0x04, 0x80});
  }
  void finish_body() {
    emit({0x44, 0x89, 0x56, work * 4, 0x44, 0x89, 0x5e, calls * 4, 0xc3});
  }
#endif
};

bool compile_body(Recursive& r, const Unit& unit, U id, Body& a) {
  auto& f = *r.fn;
  U n = U(f.code.size()), top = f.locals;
  if (!n || n > 192 || !f.arity || f.arity > top || top >= limit ||
      !f.captures.empty() || f.code.back().op != Op::Return)
    return false;
  r.snapshots.resize(n);
  std::array<Operand, limit> values{};
  U assigned = (1u << f.arity) - 1;
  std::vector<U> incoming(n, UINT32_MAX);
  std::vector<U> labels(n, UINT32_MAX), returns, joins(n);
  struct Edge {
    U loc, pc, uncharged = 0;
  };
  std::vector<Edge> jumps, continuations, fail;
  for (auto ins : f.code) {
    if (ins.op == Op::Get || ins.op == Op::Set) r.array = true;
    if (ins.op == Op::Jump || ins.op == Op::JumpTrue ||
        ins.op == Op::JumpFalse) {
      if (ins.a >= n) return false;
      joins[ins.a] = 1;
    }
  }
  a.entry();
  U begin = a.pos();
  if (top > f.arity) {
    a.load(Operand::literal(empty));
    for (U j = f.arity; j < top; j++) a.store(j);
  }
  bool reachable = true;
  bool is_array[limit] = {};
  U pending = 0;
  for (U pc = 0; pc < n; ++pc) {
    if (joins[pc]) {
      if (reachable && top != f.locals) return false;
      a.charge(pending);
      pending = 0;
      assigned = reachable ? assigned & incoming[pc] : incoming[pc];
      reachable = true;
      top = f.locals;
    }
    if (!reachable) continue;
    labels[pc] = a.pos();
    auto ins = f.code[pc];
    U arg = ins.a, depth = top - f.locals;
    auto op = ins.op;
    auto before = values;
    auto snapshot = [&](U site) {
      r.snapshots[site] = {U(r.values.size()), depth};
      r.values.insert(r.values.end(), before.begin() + f.locals,
                      before.begin() + f.locals + depth);
    };
    // Forward an arithmetic result directly into a local if the following
    // store is its sole consumer. No branch can enter the fused sequence.
    auto result = [&](U slot) {
      U dest = slot;
      if (slot == f.locals && pc + 2 < n && !joins[pc + 1] && !joins[pc + 2] &&
          f.code[pc + 1].op == Op::Store && f.code[pc + 2].op == Op::Pop)
        dest = f.code[pc + 1].a;
      if (dest < limit) a.store(dest);
      values[slot] = Operand::slot(dest);
    };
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
          a.load(values[top - 1]);
          a.store(arg);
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
        a.load(values[top + 1]);
        if (write) a.load(values[top + 2], 3);
        a.access(write);
        if (write) {
          if (pc + 1 >= n || f.code[pc + 1].op != Op::Pop) {
            a.load(values[top + 2]);
            result(top);
          }
        } else {
          a.load(Operand::literal(0), 3);
          a.arithmetic(Op::Add);  // guard a full i32 load before unboxing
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
        a.load(values[top - 2]);
        a.load(values[top - 1], 3);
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
        auto test = f.code[++pc];
        if ((test.op != Op::JumpTrue && test.op != Op::JumpFalse) ||
            test.a <= pc)
          return false;
        a.charge(pending + 2);
        pending = 0;
        a.load(values[top - 2]);
        a.load(values[top - 1], 3);
        a.compare(op, test.op == Op::JumpTrue);
        top -= 2;
        incoming[test.a] &= assigned;
        jumps.push_back({a.take(), test.a});
        continue;
      }
      case Op::Jump:
        if (depth || arg <= pc || ins.flags) return false;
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
        a.budget();
        a.load(Operand::slot(limit));
        a.load(Operand::literal(0), 3);
        a.compare(Op::Ne, true);
        a.charge(1);
        top -= ins.b;
        for (U j = 0; j < ins.b; j++) {
          a.load(values[top + j]);
          a.store(width + j);
        }
        a.put(resume, I(pc));
        a.descend();
        a.link(a.branch(), begin);
        continuations.push_back({a.pos(), pc});
        is_array[top] = false;
        a.load(Operand::slot(width));
        result(top++);
        while (!a.exits.empty()) fail.push_back({a.take(), pc});
        continue;
      }
      case Op::Return:
        if (depth != 1 || !ints(1)) return false;
        a.charge(pending + 1);
        pending = 0;
        a.load(values[top - 1]);
        a.store(0);
        returns.push_back(a.branch());
        reachable = false;
        continue;
      default:
        return false;
    }
    if (!a.exits.empty()) {
      snapshot(pc);
      // Guard exits resume before the faulting opcode, preserving prior writes.
      while (!a.exits.empty()) fail.push_back({a.take(), pc, pending});
    }
    ++pending;
  }
  if (reachable || continuations.empty() || returns.empty()) return false;
  for (auto e : jumps) {
    if (labels[e.pc] == UINT32_MAX) return false;
    a.link(e.loc, labels[e.pc]);
  }
  for (U at : returns) a.link(at, a.pos());
  U done = a.root();
  a.ascend();
  for (auto e : continuations) {
    a.load(Operand::slot(resume));
    a.load(Operand::literal(I(e.pc)), 3);
    a.compare(Op::Eq, true);
    a.link(a.take(), e.loc);
  }
  a.link(done, a.pos());
  a.put(resume, 0);
  a.finish_body();
  for (auto e : fail) {
    a.link(e.loc, a.pos());
    a.charge(e.uncharged);
    a.put(resume, ~I(e.pc));
    a.finish_body();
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
  std::vector<Site> sites;
  std::vector<Recursive> functions;
  std::unique_ptr<I[]> scratch;
};
RegionJit::RegionJit() = default;
RegionJit::~RegionJit() = default;

bool RegionJit::recurse(const Unit& unit, U id, Heap& heap,
                        std::vector<Value>& stack, size_t& base, U& pc,
                        std::vector<Continuation>& callers,
                        unsigned threshold) {
#if defined(__x86_64__) || defined(__aarch64__)
  if (callers.size() + frames >= 65535 || base + frames * width >= 1024 * 1024)
    return true;
  auto& fn = unit.module.functions[id];
  if (!state) state = std::make_unique<State>();
  auto& entries = state->functions;
  auto it = std::find_if(entries.begin(), entries.end(),
                         [&](auto& r) { return r.fn == &fn; });
  if (it == entries.end()) {
    if (entries.size() >= max_regions) return false;
    entries.emplace_back(&fn);
    it = entries.end() - 1;
  }
  auto& r = *it;
  if (r.rejected) return false;
  if (!r.region) {
    if (++r.heat < threshold) return true;
    Body a;
    auto region = std::make_unique<Region>();
    if (!compile_body(r, unit, id, a) || !region->install(a.code)) {
      r.rejected = true;
      r.snapshots = {};
      r.values = {};
      return false;
    }
    r.region = std::move(region);
    ++compiles;
    bytes += a.code.size();
    if (dump_jit || dump_ir)
      std::fprintf(stderr, "jit recursive %s %zu bytes\n", fn.name.c_str(),
                   a.code.size());
  }
  auto first = stack[base];
  Heap::LoopView view;
  if (r.array) {
    view = heap.loop_view(first);
    if (view.layout != Heap::LoopView::Integers) return true;
  }
  for (U i = r.array; i < fn.arity; i++)
    if (!stack[base + i].small()) return true;
  if (!state->scratch) {
    state->scratch = std::make_unique<I[]>(width * frames);
    state->scratch[(frames - 1) * width + limit] = 1;
  }
  auto data = state->scratch.get();
  for (U i = 0; i < fn.arity; i++)
    data[i] = r.array && !i ? buffer : stack[base + i].small_int();
  using Run = void (*)(I*, I*, void*, U);
  reinterpret_cast<Run>(r.region->memory)(data, data, view.data, view.count);
  ++runs;
  instructions += data[work];
  recursive_calls += data[calls];
  if (!data[resume]) {
    // Let the normal VM return path pop the outer continuation.
    stack.push_back(Value::immediate(data[0]));
    pc = U(fn.code.size() - 1);
    --instructions;
    return true;
  }
  // A guard or poll can fire deep in a call. Recreate each suspended frame
  // below its argument list, then resume exactly at the failing instruction.
  stack.resize(base);
  for (U i = 0; i < frames; ++i, data += width) {
    bool last = data[resume] < 0;
    pc = U(last ? ~data[resume] : data[resume]);
    auto saved = r.snapshots[pc];
    U end = fn.locals + saved.depth - (last ? 0 : fn.arity);
    for (U j = 0; j < end; j++) {
      auto operand = j < fn.locals ? Operand::slot(j)
                                   : r.values[saved.start + j - fn.locals];
      I v = operand.immediate ? operand.data : data[operand.data];
      stack.push_back(v == empty    ? Value{}
                      : v == buffer ? first
                                    : Value::immediate(v));
    }
    if (last) return true;
    callers.push_back({pc + 1, U(base), fn.arity});
    base = stack.size();
  }
#endif
  return false;
}

void RegionJit::prepare(const Module& module) {
  for (const auto& fn : module.functions) {
    for (U back = 0; back < fn.code.size(); ++back) {
      if (compiles >= max_regions) return;
      const auto& ins = fn.code[back];
      if (ins.op != Op::Jump || ins.a >= back) continue;
      auto region = std::make_unique<Region>();
      Assembler a;
      Trace trace;
      if (!region->translate(a, fn, ins.a, back, dump_ir ? &trace : nullptr) ||
          !region->install(a.code))
        continue;
      if (dump_jit || dump_ir)
        region->dump(fn, ins.a, back, a.code.size(),
                     dump_ir ? &trace : nullptr);
      if (!state) state = std::make_unique<State>();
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
  if (head >= back || back >= fn.code.size() || fn.code[back].op != Op::Jump ||
      fn.code[back].a != head)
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
    if (!region->install(a.code)) {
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
