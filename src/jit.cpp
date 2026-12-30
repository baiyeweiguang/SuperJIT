#include "jit.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include "native_loop.hpp"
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
};
RegionJit::RegionJit() = default;
RegionJit::~RegionJit() = default;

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
