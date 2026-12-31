#include "native_loop.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#include "parse_number.hpp"
#include "runtime.hpp"

#if defined(__x86_64__) || defined(__aarch64__)
#include "loop_asm.hpp"
namespace sj {
namespace loops {
enum class Type { Int, Real, Byte, Wide, Array };
struct Ref {
  Type type;
  U slot;
};
struct Variable {
  U index;
  bool global, internal, changed;
  Ref ref;
  Value& get(std::span<Value> locals, Instance& env) const {
    return global ? env.globals[index] : locals[index];
  }
};
struct Array {
  View::Layout layout;
  bool boxed, compact, writable = false, direct = false;
  std::vector<double> buffer;
};
constexpr U kShadowLimit = 8192;
constexpr U kMaxOps = 384;
constexpr U kBail = 1u << 31;
bool is_num(Type t) { return t != Type::Array && t != Type::Wide; }
bool same(double a, double b) {
  return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
}
bool real_array(Heap& h, const View& v) {
  double tmp;
  return v.layout == View::Tagged &&
         h.read_real(Value{*static_cast<uint32_t*>(v.data)}, tmp);
}
}  // namespace loops
using namespace loops;

struct NativeLoop::Plan {
  std::vector<Variable> vars;
  std::vector<Array> arrays;
  std::vector<double> constants;
  U head, back, slots = 0, entry, exit;
  bool expanded = false, disabled = false;
};

namespace loops {
// Substitute a non-recursive procedure called as a statement. Restrict
// actuals to stable loads and literals. All externally visible array writes
// in such regions must use private shadows: a failed guard in the inlined
// body abandons the whole chunk, without reconstructing a partial call.
bool expand(const Function& fn, U head, U back, Instance& instance,
            Function& out) {
  const Unit& unit = *instance.unit;
  for (U pc = head; pc < back; pc++) {
    auto call = fn.code[pc];
    if (call.op != Op::Call || call.flags == 2 || call.a >= unit.calls.size() ||
        call.b > pc - head || fn.code[pc + 1].op != Op::Pop)
      continue;
    auto& target = unit.calls[call.a];
    if (target.global || target.unit != &unit) continue;
    auto& f = unit.module.functions.at(target.index);
    if (&f == &fn || f.arity != call.b || f.variadic || !f.captures.empty() ||
        f.flavor != Flavor::Plain || f.code.size() < 3 ||
        f.code.size() + back - head >= kMaxOps ||
        f.code.back().op != Op::Return ||
        f.code[f.code.size() - 2].op != Op::Null ||
        f.locals + uint64_t(fn.locals) > UINT16_MAX)
      continue;
    U first = pc - call.b;
    for (U j = first; j < pc; j++) {
      auto op = fn.code[j].op;
      if (op != Op::Load && op != Op::Global && op != Op::Int &&
          op != Op::Float)
        return false;
    }
    U size = U(f.code.size()) - 2;
    out.locals = fn.locals + f.locals;
    for (U j = head; j <= back; j++) {
      if (j == first) {
        U offset = U(out.code.size());
        for (U k = 0; k < size; k++) {
          auto x = f.code[k];
          if (x.op == Op::Load || x.op == Op::Store) {
            if (x.a < f.arity) {
              if (x.op == Op::Store) return false;
              x = fn.code[first + x.a];
            } else
              x.a += fn.locals;
          } else if (x.op == Op::Jump || x.op == Op::JumpFalse ||
                     x.op == Op::JumpTrue) {
            if (x.a > size) return false;
            x.a += offset;
            if (x.flags) x.b = uint16_t(x.b + fn.locals);
          } else if (x.op == Op::SetGlobal || x.op == Op::Return)
            return false;
          out.code.push_back(x);
        }
        j = pc + 1;
        continue;
      }
      auto x = fn.code[j];
      if (x.op == Op::Jump || x.op == Op::JumpFalse || x.op == Op::JumpTrue) {
        if (x.a < head || x.a > back + 1 || (x.a > first && x.a <= pc + 1))
          return false;
        if (x.a > pc + 1) x.a = x.a - (pc + 2 - first) + size;
        x.a -= head;
      }
      out.code.push_back(x);
    }
    return true;
  }
  return false;
}

struct Edge {
  U pos, target;
};
struct Point {
  U location = UINT32_MAX;
  uint64_t defined = 0, needs = 0, writes = 0, clears = 0;
  U next = 0, branch = 0;
  bool reached = false;
};

// An exit can restart only at a bytecode boundary with an empty expression
// stack. A store ends its statement, so a guard never replays a write.
// Side-effect-free direct calls may be substituted inside an expression.
struct Compiler {
  NativeLoop::Plan& plan;
  const Function& fn;
  std::span<Value> locals;
  LoopContext& ctx;
  Machine cpu;
  std::vector<Point> points;
  std::vector<Edge> jumps, exits;
  std::vector<Ref> stack;
  U start = 0, operations = 0, inlined = 0;
  Point& point(U pc) { return points[pc - plan.head]; }

  void guard(U location) {
    if (location) exits.push_back({location, start | kBail});
  }
  void jump(Machine::Test test, U target) {
    U location = cpu.jump(test);
    if (target < plan.head || target > plan.back)
      exits.push_back({location, target});
    else
      jumps.push_back({location, target});
  }
  Ref pop() {
    Ref r = stack.back();
    stack.pop_back();
    return r;
  }
  void temp(Type type) {
    U id = kVars + U(stack.size());
    cpu.store(id);
    stack.push_back({type, id});
  }
  bool literal(double x, Type type) {
    U id = 0;
    for (double c : plan.constants) {
      if (same(c, x)) break;
      ++id;
    }
    if (id + kConstants >= kSlots) return false;
    if (id == plan.constants.size()) plan.constants.push_back(x);
    stack.push_back({type, kConstants + id});
    return true;
  }
  Variable* variable(Ins ins, bool store) {
    bool global = ins.op == Op::Global || ins.op == Op::SetGlobal;
    for (auto& v : plan.vars)
      if (v.global == global && v.index == ins.a) return &v;
    if (plan.slots >= kVars) return nullptr;
    auto& globals = ctx.instance.globals;
    if (ins.a >= (global ? globals.size() : fn.locals)) return nullptr;
    bool scratch = !global && ins.a >= locals.size();
    auto v = scratch ? Value{} : global ? globals[ins.a] : locals[ins.a];
    auto end = fn.code[plan.back];
    bool internal =
        scratch || (!global && ins.a >= end.b && ins.a - end.b < end.flags);
    Ref ref = {Type::Int, plan.slots};
    double d;
    if (internal) {
      if (!store) return nullptr;
      ref.type = stack.back().type;
    } else if (ctx.heap.read_real(v, d))
      ref.type = Type::Real;
    else if (!v.small() && ctx.heap.numtype(v) == Num::I64)
      ref.type = Type::Wide;
    else if (!v.small()) {
      View view = ctx.heap.loop_view(v);
      if (!view.layout || plan.arrays.size() >= kViews) return nullptr;
      ref = {Type::Array, U(plan.arrays.size())};
      bool boxed = real_array(ctx.heap, view);
      bool compact =
          view.layout == View::Tagged &&
          ((*static_cast<U*>(view.data) & 0xfc000003u) == 0xa0000000u);
      plan.arrays.push_back({boxed ? View::Doubles : view.layout,
                             boxed,
                             compact,
                             false,
                             false,
                             {}});
    }
    if (ref.type != Type::Array) ++plan.slots;
    plan.vars.push_back({ins.a, global, internal, false, ref});
    return &plan.vars.back();
  }
  bool call(Ins op, U depth) {
    auto& unit = *ctx.instance.unit;
    if (op.flags == 2 || op.a >= unit.calls.size() || stack.size() < op.b ||
        depth >= 4)
      return false;
    auto& callee = unit.calls[op.a];
    if (callee.global) return false;
    if (!callee.unit) {
      if (op.b != 1 || callee.group != BuiltinGroup::Numeric ||
          !is_num(stack.back().type))
        return false;
      if (callee.builtin == "f64") {
        stack.back().type = Type::Real;
        return true;
      }
      if (callee.builtin != "sqrt") return false;
      cpu.load(pop().slot, 0);
      cpu.math(Op::Call);
      temp(Type::Real);
      return true;
    }
    if (callee.unit != &unit) return false;
    const auto& f = unit.module.functions.at(callee.index);
    if (f.arity != op.b || f.variadic || f.flavor != Flavor::Plain ||
        !f.captures.empty() || f.code.size() > 64)
      return false;
    size_t base = stack.size() - op.b;
    size_t limit = stack.size();
    for (size_t ip = 0; ip < f.code.size(); ++ip) {
      auto ins = f.code[ip];
      if (++operations > kMaxOps * 2 || stack.size() >= kConstants - kVars)
        return false;
      if (ins.op == Op::Return) {
        if (stack.size() != limit + 1 || !is_num(stack.back().type))
          return false;
        auto result = pop();
        cpu.load(result.slot, 0);
        stack.resize(base);
        temp(result.type);
        ++inlined;
        return true;
      }
      if (ins.op == Op::Store) {
        // A straight-line local definition can reuse its expression slot.
        if (ins.a != limit - base || stack.size() != limit + 1 ||
            ip + 1 >= f.code.size() || f.code[++ip].op != Op::Pop)
          return false;
        ++limit;
      } else if (ins.op == Op::Load) {
        if (ins.a >= limit - base) return false;
        Ref arg = stack[base + ins.a];
        stack.push_back(arg);
      } else if (!expression(ins, limit, depth + 1))
        return false;
    }
    return false;
  }

  bool expression(Ins ins, size_t floor, U depth) {
    auto& unit = *ctx.instance.unit;
    auto op = ins.op;
    size_t n = stack.size() - floor;
    switch (op) {
      case Op::Int:
        if (ins.flags == 1)
          return Value{ins.a}.small() &&
                 literal(Value{ins.a}.small_int(), Type::Int);
        if (ins.a < unit.constants.size()) {
          auto c = unit.constants[ins.a];
          if (c.op == Op::Int && Num(c.b) == Num::I64) {
            const auto& text = unit.module.strings.at(c.a);
            int64_t value;
            auto r = number_io::from_chars(text.data(),
                                           text.data() + text.size(), value);
            return r.ec == std::errc() && r.ptr == text.data() + text.size() &&
                   literal(std::bit_cast<double>(value), Type::Wide);
          }
        }
        return false;
      case Op::Float: {
        if (ins.a >= unit.constants.size()) return false;
        auto c = unit.constants[ins.a];
        if (c.op != Op::Float || Num(c.b) == Num::F32) return false;
        auto& s = unit.module.strings.at(c.a);
        double x;
        auto r = number_io::from_chars(s.data(), s.data() + s.size(), x);
        return r.ec == std::errc() && r.ptr == s.data() + s.size() &&
               literal(x, Type::Real);
      }
      case Op::Load:
      case Op::Global: {
        auto* v = variable(ins, false);
        if (!v) return false;
        if (v->internal)
          point(start).needs |=
              (uint64_t{1} << v->ref.slot) & ~point(start).writes;
        stack.push_back(v->ref);
        return true;
      }
      case Op::Check: {
        if (!n || ins.flags != 1 || !is_num(stack.back().type)) return false;
        const auto& type = unit.module.strings.at(ins.a);
        return type == "number" || type == "f64" ||
               stack.back().type == Type::Int;
      }
      case Op::Call:
        return n >= ins.b && call(ins, depth);
      case Op::Dup:
        if (!n) return false;
        stack.push_back(stack.back());
        return true;
      case Op::Dup2:
        if (n < 2) return false;
        stack.push_back(stack[stack.size() - 2]);
        stack.push_back(stack[stack.size() - 2]);
        return true;
      case Op::Neg: {
        if (!n || stack.back().type == Type::Byte || !is_num(stack.back().type))
          return false;
        Ref x = pop();
        cpu.load(x.slot, 0);
        cpu.math(op);
        if (x.type == Type::Int) guard(cpu.small());
        temp(x.type);
        return true;
      }
      case Op::Add:
      case Op::Sub:
      case Op::Mul:
      case Op::Mod:
      case Op::Div: {
        if (n < 2) return false;
        auto rhs = pop(), lhs = pop();
        bool l = lhs.type == Type::Wide, r = rhs.type == Type::Wide;
        if (l || r ||
            ((op == Op::Mod || op == Op::Div) && lhs.type == Type::Int &&
             rhs.type == Type::Int)) {
          if ((!l && lhs.type != Type::Int) || (!r && rhs.type != Type::Int))
            return false;
          cpu.load(lhs.slot, 0);
          cpu.load(rhs.slot, 1);
          guard(cpu.wide_math(op, l, r));
          temp(l || r ? Type::Wide : Type::Int);
          return true;
        }
        if (!is_num(lhs.type) || !is_num(rhs.type)) return false;
        if (op == Op::Mod) return false;
        bool real = lhs.type == Type::Real || rhs.type == Type::Real;
        if (!real && (op == Op::Div ||
                      (lhs.type == Type::Byte && rhs.type == Type::Byte)))
          return false;
        cpu.load(lhs.slot, 0);
        cpu.load(rhs.slot, 1);
        cpu.math(op);
        if (!real) guard(cpu.small());
        temp(real ? Type::Real : Type::Int);
        return true;
      }
      case Op::Get: {
        if (n < 2) return false;
        auto key = pop(), a = pop();
        if (a.type != Type::Array ||
            (key.type != Type::Int && key.type != Type::Wide))
          return false;
        auto kind = plan.arrays[a.slot].layout;
        cpu.load(key.slot, 0);
        if (key.type == Type::Wide) guard(cpu.wide_index());
        guard(cpu.bounds(a.slot));
        if (plan.arrays[a.slot].compact) {
          guard(cpu.compact_get());
          temp(Type::Wide);
          return true;
        }
        if (plan.arrays[a.slot].direct)
          cpu.boxed_get([&](U pos) { guard(pos); });
        else
          guard(cpu.get(kind));
        temp(kind == View::Doubles ? Type::Real
             : kind == View::Bytes ? Type::Byte
                                   : Type::Int);
        return true;
      }
      default:
        return false;
    }
  }
  bool assign(Ins ins) {
    if (ins.op == Op::Set) {
      if (stack.size() != 3) return false;
      auto val = pop(), key = pop(), arr = pop();
      if (arr.type != Type::Array ||
          (key.type != Type::Int && key.type != Type::Wide) ||
          val.type == Type::Array)
        return false;
      auto& a = plan.arrays[arr.slot];
      if (plan.expanded && !a.boxed) return false;
      if (a.boxed && val.type != Type::Real) return false;
      if (a.layout != View::Doubles && val.type == Type::Real) return false;
      if (val.type == Type::Wide && a.layout != View::Tagged) return false;
      if (a.layout == View::Tagged && val.type == Type::Byte) return false;
      a.writable = true;
      cpu.load(key.slot, 0);
      if (key.type == Type::Wide) guard(cpu.wide_index());
      cpu.load(val.slot, 1);
      guard(cpu.bounds(arr.slot));
      guard(val.type == Type::Wide ? cpu.compact_set() : cpu.set(a.layout));
      return true;
    }
    if (stack.size() != 1 || stack.back().type == Type::Array ||
        stack.back().type == Type::Byte)
      return false;
    auto* v = variable(ins, true);
    if (!v || v->ref.type != stack.back().type) return false;
    v->changed = true;
    if (v->internal) point(start).writes |= uint64_t{1} << v->ref.slot;
    cpu.load(pop().slot, 0);
    cpu.store(v->ref.slot);
    return true;
  }
  bool branch(Op op, Ins next, U pc) {
    if (stack.size() != 2 ||
        (next.op != Op::JumpFalse && next.op != Op::JumpTrue) || next.a <= pc)
      return false;
    auto rhs = pop(), lhs = pop();
    if (!is_num(lhs.type) || !is_num(rhs.type)) return false;
    static constexpr Machine::Test yes[] = {
        Machine::Equal,      Machine::Different, Machine::Below,
        Machine::BelowEqual, Machine::Above,     Machine::AboveEqual};
    static constexpr Machine::Test no[] = {Machine::Different,  Machine::Equal,
                                           Machine::AboveEqual, Machine::Above,
                                           Machine::BelowEqual, Machine::Below};
    cpu.load(lhs.slot, 0);
    cpu.load(rhs.slot, 1);
    cpu.compare();
    if (lhs.type == Type::Real || rhs.type == Type::Real)
      guard(cpu.jump(Machine::Unordered));
    point(start).branch = next.a;
    jump((next.op == Op::JumpTrue ? yes : no)[unsigned(op) - unsigned(Op::Eq)],
         next.a);
    return true;
  }

  bool validate() {
    // Propagate definite assignment through both arms and every backedge.
    // A loop-local slot cleared by a scope exit cannot be read on re-entry.
    point(plan.head).reached = true;
    bool changed;
    do {
      changed = false;
      for (auto& p : points) {
        if (!p.reached) continue;
        if (p.location == UINT32_MAX || (p.needs & ~p.defined)) return false;
        uint64_t out = (p.defined | p.writes) & ~p.clears;
        for (U target : {p.next, p.branch}) {
          if (target < plan.head || target > plan.back) continue;
          auto& q = point(target);
          if (!q.reached) {
            q.reached = true;
            q.defined = out;
            changed = true;
          } else if (q.defined & ~out) {
            q.defined &= out;
            changed = true;
          }
        }
      }
    } while (changed);
    return true;
  }

  bool translate() {
    points.resize(plan.back - plan.head + 1);
    cpu.begin();
    // The plan is discovered in one pass. Unused input registers are zero
    // initialized by the caller, so all internal slots have defined bits.
    for (U i = 0; i < Machine::registers; i++)
      cpu.memory(i, Machine::reg(i), false);
    for (U pc = plan.head; pc <= plan.back;) {
      if (!stack.empty()) return false;
      start = pc;
      auto& p = point(pc);
      p.location = cpu.pos();
      p.branch = UINT32_MAX;
      for (;;) {
        if (pc > plan.back || stack.size() >= kConstants - kVars ||
            ++operations > kMaxOps * 2)
          return false;
        Ins ins = fn.code[pc++];
        if (ins.op == Op::Jump) {
          if (!stack.empty() || ins.a < plan.head || ins.a > plan.back + 1)
            return false;
          cpu.charge(pc - start);
          if (ins.flags) {
            for (auto& v : plan.vars)
              if (!v.global && v.index >= ins.b &&
                  v.index - ins.b < ins.flags) {
                if (!v.internal) return false;
                p.clears |= uint64_t{1} << v.ref.slot;
              }
          }
          if (ins.a < pc) {
            cpu.decrement();
            if (plan.expanded && pc - 1 == plan.back) {
              // Stop at the call boundary with enough room for another
              // complete iteration. Interior timeouts roll back instead.
              cpu.low();
              exits.push_back({cpu.jump(Machine::BelowEqual), plan.head});
            } else {
              exits.push_back(
                  {cpu.jump(Machine::Equal), plan.expanded ? kBail : ins.a});
            }
          }
          jump(Machine::Always, ins.a);
          p.next = ins.a;
          break;
        }
        if (ins.op >= Op::Eq && ins.op <= Op::Ge) {
          if (pc > plan.back) return false;
          cpu.charge(pc + 1 - start);
          if (!branch(ins.op, fn.code[pc], pc) || fn.code[pc].a > plan.back + 1)
            return false;
          p.next = ++pc;
          break;
        }
        if (ins.op == Op::Pop && stack.size() == 1) {
          pop();
          cpu.charge(pc - start);
          p.next = pc;
          break;
        }
        // Postfix operators save their operand to a compiler temporary.
        // It is local to the iteration and the expression still owns it.
        if (ins.op == Op::Store && pc <= plan.back &&
            fn.code[pc].op != Op::Pop) {
          if (stack.size() != 1) return false;
          auto* v = variable(ins, true);
          if (!v || !v->internal || v->ref.type != stack.back().type ||
              !is_num(v->ref.type) || v->ref.type == Type::Byte)
            return false;
          v->changed = true;
          p.writes |= uint64_t{1} << v->ref.slot;
          cpu.load(stack.back().slot, 0);
          cpu.store(v->ref.slot);
          continue;
        }
        if (ins.op == Op::Set || ins.op == Op::Store ||
            ins.op == Op::SetGlobal) {
          if (pc > plan.back || fn.code[pc++].op != Op::Pop || !assign(ins))
            return false;
          cpu.charge(pc - start);
          p.next = pc;
          break;
        }
        if (!expression(ins, 0, 0)) return false;
      }
    }
    if (!validate()) return false;
    for (auto& j : jumps) {
      if (point(j.target).location == UINT32_MAX) return false;
      cpu.link(j.pos, point(j.target).location);
    }
    for (auto& e : exits) {
      cpu.link(e.pos, cpu.pos());
      cpu.resume(e.target);
      e.pos = cpu.jump(Machine::Always);
    }
    for (auto& e : exits) cpu.link(e.pos, cpu.pos());
    for (U i = 0; i < std::min(Machine::registers, plan.slots); i++)
      cpu.memory(i, Machine::reg(i), true);
    cpu.end();
    return cpu.pos() <= 16384;
  }
};
}  // namespace loops

std::unique_ptr<NativeLoop> NativeLoop::compile(const Function& fn, U head,
                                                U back, std::span<Value> locals,
                                                LoopContext& ctx,
                                                std::vector<uint8_t>& code,
                                                bool trace) {
  if (back - head >= kMaxOps || back + 1 >= kBail) return {};
  auto result = std::make_unique<NativeLoop>();
  auto& plan = result->plan;
  plan = std::make_unique<Plan>();
  Function expanded;
  plan->expanded = expand(fn, head, back, ctx.instance, expanded);
  plan->entry = head;
  plan->exit = back + 1;
  plan->head = plan->expanded ? 0 : head;
  plan->back = plan->expanded ? U(expanded.code.size() - 1) : back;
  Compiler c{
      *plan, plan->expanded ? expanded : fn, locals, ctx, {code}, {}, {}, {},
      {}};
  if (plan->expanded) ++c.inlined;
  if (!c.translate()) return {};
  // The discovery pass has seen every write, including inlined calls. Only
  // read-only arrays can bypass the shadow and read immutable boxes directly.
  bool reemit = false;
  for (auto& a : plan->arrays)
    if (a.boxed && !a.writable) {
      a.direct = true;
      reemit = true;
    }
  if (plan->slots > Machine::registers) {
    // Prefer operands of nested loops over one-off setup and outer counters.
    std::vector<U> weights(plan->back - plan->head + 1, 1);
    for (U i = plan->head; i <= plan->back; i++) {
      auto x = c.fn.code[i];
      if (x.op == Op::Jump && x.a < i && x.a >= plan->head)
        for (U j = x.a; j <= i; j++)
          weights[j - plan->head] =
              std::min(4096u, weights[j - plan->head] * 8);
    }
    U scores[kVars] = {};
    for (auto& v : plan->vars) {
      if (v.ref.type == Type::Array) continue;
      U score = 0;
      for (U i = plan->head; i <= plan->back; i++) {
        auto x = c.fn.code[i];
        if (x.a == v.index &&
            (v.global ? (x.op == Op::Global || x.op == Op::SetGlobal)
                      : (x.op == Op::Load || x.op == Op::Store)))
          score += weights[i - plan->head];
      }
      scores[v.ref.slot] = score;
    }
    // At most 64 scalar slots. Rank by score and original slot without
    // allocating a sort buffer or moving variables referenced by the plan.
    for (auto& v : plan->vars) {
      if (v.ref.type == Type::Array) continue;
      U old = v.ref.slot, rank = 0;
      for (U j = 0; j < plan->slots; ++j)
        rank +=
            scores[j] > scores[old] || (scores[j] == scores[old] && j < old);
      v.ref.slot = rank;
    }
    reemit = true;
  }
  if (reemit) {
    code.clear();
    Compiler lowered{*plan, c.fn, locals, ctx, {code}, {}, {}, {}, {}};
    // Keep capacity, but discard all discovery offsets and flow facts.
    c.points.clear();
    c.jumps.clear();
    c.exits.clear();
    lowered.points.swap(c.points);
    lowered.jumps.swap(c.jumps);
    lowered.exits.swap(c.exits);
    lowered.stack.swap(c.stack);
    if (!lowered.translate()) return {};
  }
  if (trace)
    std::fprintf(stderr,
                 "jit numeric %s [%u, %u] %zu bytes, %u slots, %zu views, %u "
                 "inlined calls\n",
                 fn.name.c_str(), head, back, code.size(), plan->slots,
                 plan->arrays.size(), c.inlined);
  return result;
}

bool NativeLoop::run(void* code, std::span<Value> locals, LoopContext& ctx,
                     U& trips, uint64_t& work) {
  auto& p = *plan;
  if (p.disabled) return false;
  Heap& h = ctx.heap;
  Frame f;
  std::fill_n(f.data, std::max(p.slots, Machine::registers), 0.);
  std::copy(p.constants.begin(), p.constants.end(), f.data + kConstants);
  f.remaining = kBudget;
  f.work = 0;
  U total = 0;
  void* original[kViews];
  for (auto& v : p.vars) {
    if (v.internal) continue;
    Value val = v.get(locals, ctx.instance);
    U i = v.ref.slot;
    if (v.ref.type == Type::Int) {
      if (!val.small()) return false;
      f.data[i] = val.small_int();
    } else if (v.ref.type == Type::Wide) {
      if (h.numtype(val) != Num::I64) return false;
      f.data[i] = std::bit_cast<double>(int64_t(h.as_int(val)));
    } else if (v.ref.type == Type::Real) {
      if (!h.read_real(val, f.data[i])) return false;
    } else {
      auto& a = p.arrays[i];
      View view = h.loop_view(val);
      original[i] = view.data;
      for (U j = 0; j < i; ++j)
        if (original[j] == view.data && (a.boxed || p.arrays[j].boxed))
          return false;
      if (a.direct) {
        if (view.layout != View::Tagged) return false;
        f.arena = h.real_arena();
      } else if (a.boxed) {
        // Ordinary arrays carry tagged, possibly shared values. A bounded
        // private shadow avoids modifying immutable boxes or losing aliases.
        if (view.layout != View::Tagged || view.count > kShadowLimit - total)
          return false;
        total += view.count;
        a.buffer.resize(view.count);
        auto* items = static_cast<uint32_t*>(view.data);
        for (U j = 0; j < view.count; ++j)
          if (!h.read_real(Value{items[j]}, a.buffer[j])) return false;
        view = {View::Doubles, view.count, a.buffer.data()};
      } else if (view.layout != a.layout)
        return false;
      f.arrays[i] = view;
    }
  }
  using Run = U (*)(Frame*);
  U result = reinterpret_cast<Run>(code)(&f);
  if (p.expanded && (result & kBail)) {
    p.disabled = true;
    return false;
  }
  U resume = result & ~kBail;
  if (!f.work && resume == p.head) return false;
  // All synchronous borrows end here. Reacquire ordinary slots by handle
  // after each allocating write. No native pointer survives a task poll.
  for (auto& v : p.vars) {
    U i = v.ref.slot;
    if (!v.global && v.index >= locals.size()) continue;
    auto& dest = v.get(locals, ctx.instance);
    if (v.ref.type == Type::Array) {
      auto& a = p.arrays[i];
      if (a.boxed && a.writable) {
        for (U j = 0; j < a.buffer.size(); ++j) {
          double x;
          if (!h.read_real(h.at(dest, j), x) || !same(x, a.buffer[j]))
            h.put(dest, j, h.real(a.buffer[j]));
        }
      }
    } else if (v.changed) {
      if (v.internal && (resume == p.head || resume > p.back)) {
        dest = {};
        continue;
      }
      if (v.ref.type == Type::Int)
        dest = Value::immediate(int32_t(f.data[i]));
      else if (v.ref.type == Type::Wide)
        dest = h.fixed(Num::I64, std::bit_cast<uint64_t>(f.data[i]));
      else {
        double x;
        if (!h.read_real(dest, x) || !same(x, f.data[i]))
          dest = h.real(f.data[i]);
      }
    }
  }
  trips = kBudget - f.remaining;
  work = f.work;
  ctx.resume = p.expanded ? (resume == p.head ? p.entry : p.exit) : resume;
  return true;
}
}  // namespace sj
#else
namespace sj {
struct NativeLoop::Plan {};
std::unique_ptr<NativeLoop> NativeLoop::compile(const Function&, uint32_t,
                                                uint32_t, std::span<Value>,
                                                LoopContext&,
                                                std::vector<uint8_t>&, bool) {
  return {};
}
bool NativeLoop::run(void*, std::span<Value>, LoopContext&, uint32_t&,
                     uint64_t&) {
  return false;
}
}  // namespace sj
#endif

sj::NativeLoop::~NativeLoop() = default;
