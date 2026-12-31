#include <algorithm>
#include <charconv>
#include <cmath>

#include "ffi.hpp"
#include "functions.hpp"
#include "native_loop.hpp"
#include "numbers.hpp"
#include "runtime.hpp"
#include "zygote.hpp"

namespace sj {
using std::string;
using std::to_string;

void Runtime::tick() {
  if (task_state) task_tick();
  if (opt.deadline != Clock::time_point::max() && Clock::now() >= opt.deadline)
    throw Issue("E_TIMEOUT", "task deadline exceeded", true);
}
void Runtime::write(Text s) {
  if (s.size() > opt.max_output - output.size())
    throw Issue("E_OUTPUT_LIMIT", "stdout limit exceeded", true);
  output.append(s);
}
void Runtime::authorize(Text perm) {
  if (!cfg.permits(perm))
    throw Issue("E_PERMISSION", "denied capability " + string(perm), true);
}
void Runtime::effect(Text operation, Text name, Text status) {
  if (status == "started") tick();
  string encoded;
  Text event;
  if (operation == "sock_write" && name == "loopback") {
    if (status == "started") event = EffectSeries::started;
    if (status == "completed") event = EffectSeries::completed;
    if (status == "unknown") event = EffectSeries::unknown;
  }
  if (event.empty()) {
    name = name.substr(0, 256);
    while (!name.empty() && !valid_utf8(name)) name.remove_suffix(1);
    encoded.reserve(operation.size() + name.size() + status.size() + 36);
    encoded.append("{\"op\":")
        .append(quote(operation))
        .append(",\"target\":")
        .append(quote(name))
        .append(",\"state\":")
        .append(quote(status))
        .push_back('}');
    event = encoded;
  }
  if (status == "started" &&
      effects.size() + pending_effect_bytes + event.size() + 4 > 64 * 1024)
    throw Issue("E_EFFECT_LIMIT", "too many operations", true);
  if (ipc::on_effect) ipc::on_effect(event);
  // Reserve room for a matching terminal event even if multiple jobs
  // issue effects before another one completes. "completed" is longest.
  auto reserved = event.size() - status.size() + 10;
  if (status == "started") {
    pending_effect_bytes += reserved;
    return;
  }
  if (pending_effect_bytes >= reserved) pending_effect_bytes -= reserved;
  series.append(effects, event);
}
void Runtime::prepare_allocation(size_t bytes) {
  // An upcoming contiguous allocation can cross the pacing threshold
  // before the next VM poll. Retire dead buffers while all call arguments
  // are still on the VM stack. Avoid collecting a nearly empty arena.
  if (bytes < 32768) return;
  auto live = h.used();
  if (live >= 32768 && bytes >= next_gc - std::min(live, next_gc)) collect();
}
void Runtime::collect(Value result) {
  auto roots = stack;
  roots.insert(roots.end(), {input, args, str_arg, result});
  for (auto& [_, inst] : instances) {
    roots.insert(roots.end(), inst.globals.begin(), inst.globals.end());
    roots.insert(roots.end(), inst.literals.begin(), inst.literals.end());
  }
  if (task_state) task_roots(roots);
  h.collect(roots);
  ++gc_count;
  next_gc = h.used() + std::min(std::max<size_t>(32768, h.used() / 3),
                                (heap_limit - h.used()) / 2);
}
// The complete stats object is on the default IPC path. Format into
// the final reply without allocating one string for every counter.
void append_counter(string& out, Text prefix, uint64_t value) {
  char digits[20];
  auto end = std::to_chars(digits, digits + sizeof digits, value).ptr;
  out.append(prefix).append(digits, end);
}
void Runtime::append_stats(string& out) const {
  append_counter(out, "{\"steps\":", steps + jit.instructions);
  append_counter(out, ",\"heap_peak_bytes\":", h.peak());
  append_counter(out, ",\"heap_used_bytes\":", h.used());
  append_counter(out, ",\"allocations\":", h.allocations());
  append_counter(out, ",\"gc_count\":", gc_count);
  append_counter(
      out, ",\"stack_capacity_bytes\":", stack.capacity() * sizeof(Value));
  append_counter(out, ",\"jit_bytes\":", jit.bytes);
  append_counter(out, ",\"vm_code_bytes\":", code_bytes);
  append_counter(out, ",\"vm_position_bytes\":", position_bytes);
  append_counter(out, ",\"jit_mapped_bytes\":", jit.mapped);
  append_counter(out, ",\"jit_scratch_bytes\":", jit.scratch_bytes);
  append_counter(out, ",\"jit_recursive_exits\":", jit.recursive_exits);
  append_counter(out, ",\"jit_guard_exits\":", jit.guard_exits);
  append_counter(out, ",\"jit_depth_exits\":", jit.depth_exits);
  append_counter(out, ",\"jit_budget_exits\":", jit.budget_exits);
  append_counter(out, ",\"jit_record_calls\":", jit.record_calls);
  append_counter(out, ",\"jit_record_allocations\":", jit.native_allocations);
  append_counter(out, ",\"jit_runs\":", jit.runs);
  append_counter(out, ",\"jit_instructions\":", jit.instructions);
  append_counter(out, ",\"jit_iterations\":", jit.steps);
  if (jit.recursive_calls)
    append_counter(out, ",\"jit_recursive_calls\":", jit.recursive_calls);
  if (jit.prepared_runs)
    append_counter(out, ",\"jit_prepared_runs\":", jit.prepared_runs);
  append_counter(out, ",\"jit_compiles\":", jit.compiles);
  out.push_back('}');
}
Value Runtime::init(const Unit* u) {
  if (instances.contains(u)) return {};
  // Errors may be serialized after the entry module has unwound.
  for (auto& f : u->module.functions) {
    code_bytes += f.packed.capacity() * 4 + f.code.capacity() * sizeof(Ins);
    position_bytes += f.positions.capacity() + f.locs.capacity() * sizeof(Loc);
  }

  for (auto dep : u->deps) init(dep);
  auto& g = u->module.globals;
  auto it = instances
                .emplace(u, Instance{u, std::vector<Value>(g.size()),
                                     std::vector<Value>(u->constants.size()),
                                     uint32_t(instances.size())})
                .first;
  for (size_t i = 0; i < g.size(); ++i)
    if (g[i] == "input") it->second.globals[i] = input;
  return invoke(it->second, 0, 0);
}
Value Runtime::exec(const Unit* entry, Text target) {
  uint32_t id = 0;
  if (!target.empty()) {
    auto it = entry->symbols.find(target);
    if (it == entry->symbols.end())
      throw Issue("E_NAME", "unknown function " + string(target));
    id = it->second;
    const auto& fn = entry->module.functions[id];
    if (h.size(args) < fn.min_arity ||
        (!fn.variadic && h.size(args) > fn.arity))
      throw Issue("E_ARITY", "wrong argument count");
  }
  auto result = init(entry);
  if (!id) return result;
  for (size_t i = 0; i < h.size(args); ++i) stack.push_back(h.at(args, i));
  return invoke(instances.at(entry), id, 0);
}
void Runtime::check_type(Value v, Text label) {
  if (label.starts_with('?')) {
    if (!v.bits) return;
    label.remove_prefix(1);
  }
  if (label.starts_with('[') && h.kind(v) == Kind::Array) {
    auto type = label.substr(1);
    for (size_t i = 0; i < h.size(v); ++i) check_type(h.at(v, i), type);
    return;
  }
  if (h.kind(v) == Kind::Opaque && h.opaque_kind(v) == instance_kind) {
    auto payload = h.payload(v);
    const auto& cls =
        owner(payload).unit->module.classes.at(h.as_uint(h.at(payload, 1)));
    if (cls.name == label || label == "object") return;
  }
  if ((label == "coroutine" || label == "task") &&
      task_type(v) == "coroutine") {
    if (is_async_task(v) == (label == "task")) return;
    throw ValueError("E_TYPE", "expected " + string(label) + ", got " +
                                   (label == "task" ? "coroutine" : "task"));
  }
  if (numeric_check(h, v, label)) return;
  auto k = h.kind(v);
  if (label == "i32" && (k == Kind::Int || k == Kind::I64) &&
      h.as_int(v) >= INT32_MIN && h.as_int(v) <= INT32_MAX)
    return;
  if (label == type_name(h, v) ||
      (label == "number" && k >= Kind::Int && k <= Kind::Number) ||
      (label == "f64" && k >= Kind::Int && k <= Kind::Number) ||
      ((label == "int" || label == "i64") &&
       (k == Kind::I64 || k == Kind::Int)) ||
      (label == "u64" && (k == Kind::Int || k == Kind::I64) &&
       h.as_int(v) >= 0))
    return;
  throw ValueError("E_TYPE",
                   "expected " + string(label) + ", got " + type_name(h, v));
}
static Value field(Heap& h, Value o, Text key) {
  if (h.kind(o) == Kind::Object) return h.member(o, key);
  if (key == "length") return h.integer(h.size(o));
  throw ValueError("E_FIELD", "expected object for " + string(key));
}
static Value literal(Heap& h, Instance& inst, uint32_t index) {
  Value& slot = inst.literals[index];
  if (!slot.bits) {
    auto i = inst.unit->constants[index];
    const auto& text = inst.unit->module.strings.at(i.a);
    slot = i.op == Op::String ? h.string(text) : numeric_literal(h, i, text);
  }
  return slot;
}

// A straight-line chain of ordinary f64 operations needs just one boxed
// result. Never reorder operands, reassociate, or cross a poll, branch,
// allocation, type conversion or other observable instruction.
static double evaluate_real(Op op, double a, double b) {
  switch (op) {
    case Op::Add:
      return a + b;
    case Op::Sub:
      return a - b;
    case Op::Mul:
      return a * b;
    default:
      return a / b;
  }
}
// A pure leaf projection can return a parameter, follow a record path or
// choose a default on nil. Never speculate across a poll. On a shape miss
// leave the arguments untouched so invoke() can perform full field dispatch.
static bool project(Heap& heap, const Unit& unit, const Function& fn, Args args,
                    uint64_t& steps, Value& result) {
  const auto& code = fn;
  if (code.count() > 24 || fn.arity != args.size() || fn.variadic ||
      fn.flavor != Flavor::Plain || !fn.captures.empty() ||
      (steps & 255) + code.count() >= 256)
    return false;
  Value v;
  bool live = false;
  uint32_t pc = 0, cost = 0;
  while (pc < code.count()) {
    auto ins = code.op(pc++);
    ++cost;
    switch (ins.op) {
      case Op::Load:
        if (live || ins.a >= args.size()) return false;
        v = args[ins.a];
        live = true;
        break;
      case Op::Int:
        if (live || ins.flags != 1) return false;
        v = {ins.a};
        live = true;
        break;
      case Op::Field:
        if (!live || !heap.record_slot(v, unit.module.strings[ins.a], v, false))
          return false;
        break;
      case Op::Null: {
        if (!live) {
          v = {};
          live = true;
          break;
        }
        if (pc + 1 >= code.count()) return false;
        auto cmp = code.op(pc++).op;
        auto jump = code.op(pc++);
        if ((cmp != Op::Eq && cmp != Op::Ne) ||
            (jump.op != Op::JumpFalse && jump.op != Op::JumpTrue) ||
            jump.a < pc)
          return false;
        if (((v.bits == 0) == (cmp == Op::Eq)) == (jump.op == Op::JumpTrue))
          pc = jump.a;
        live = false;
        cost += 2;
        break;
      }
      case Op::Return:
        if (!live) return false;
        result = v;
        steps += cost;
        return true;
      default:
        return false;
    }
  }
  return false;
}

Value Runtime::invoke(Instance& inst, uint32_t fid, size_t base,
                      Value closure) {
  if (inst.unit->module.functions.at(fid).flavor != Flavor::Plain &&
      !task_entry())
    return start_task(inst, fid, base, closure);
  if (depth >= 256 || base > 1024 * 1024)
    throw Issue("E_STACK", "stack limit exceeded", true);
  ++depth;
  struct Frame {
    Runtime& vm;
    size_t base;
    ~Frame() {
      vm.stack.resize(base);
      --vm.depth;
    }
  } frame{*this, base};
  const auto& u = *inst.unit;
  const auto& fn = u.module.functions.at(fid);
  struct Handler {
    size_t height;
    uint32_t pc;
  };
  std::vector<Handler> handlers;
  // Same-function recursion reuses this interpreter activation. Keep callers'
  // operands in the GC-visible VM stack instead of using a native frame per
  // call.
  std::vector<Continuation> callers;
  size_t nargs = stack.size() - base;
  if (nargs < fn.min_arity || (!fn.variadic && nargs > fn.arity))
    throw ValueError("E_ARITY", "wrong argument count for " + fn.name);
  if (fn.variadic) {
    auto rest = h.array();
    auto fixed = fn.arity - 1;
    for (size_t i = fixed; i < nargs; ++i) h.push(rest, stack[base + i]);
    stack.resize(base + fixed);
    stack.push_back(rest);
  }
  stack.resize(base + fn.locals);
  auto pop = [&]() {
    auto v = stack.back();
    stack.pop_back();
    return v;
  };
  auto push = [&](Value v) { stack.push_back(v); };
  uint32_t pc = 0;
  // Cache only structurally unsupported regions for this activation.
  // A failed type guard must be retried on later trips.
  uint32_t rejected = UINT32_MAX;
  bool try_recursive = opt.jit && !opt.fuel;
  auto trap = [&](Issue& err) {
    auto pos = fn.location(pc - 1);
    if (err.path.empty()) {
      err.loc = pos;
      err.path = u.module.path;
    }
    err.trace.push_back(fn.name + "@" + u.module.path + ":" +
                        to_string(pos.line));
    if (err.fatal || handlers.empty()) {
      for (auto it = callers.rbegin();
           it != callers.rend() && err.trace.size() < 64; ++it)
        err.trace.push_back(fn.name + "@" + u.module.path + ":" +
                            to_string(fn.location(it->pc - 1).line));
      throw err;
    }
    auto handler = handlers.back();
    handlers.pop_back();
    stack.resize(handler.height);
    Value v = err.value;
    if (!err.thrown) {
      v = h.object();
      h.set(v, "code", h.string(err.code));
      h.set(v, "message", h.string(err.message));
      h.set(v, "line", h.integer(err.loc.line));
      h.set(v, "column", h.integer(err.loc.column));
      h.set(v, "file", h.string(err.path));
    }
    push(v);
    pc = handler.pc;
  };
  // Reuse an existing recursive entry for calls made from another function.
  // Cold functions never allocate a site here.
  if (try_recursive && jit.recursive_calls && nargs == fn.arity &&
      !closure.bits && fn.flavor == Flavor::Plain && !fn.variadic) {
    auto prior = jit.runs;
    jit.recurse(u, fid, h, stack, base, pc, callers, opt.threshold, next_gc,
                true);
    if (jit.runs != prior) tick();
  }
  while (pc < fn.count()) {
    auto op = fn.op(pc++);
    auto a = op.a;
    ++steps;
    try {
      if (opt.fuel && steps > opt.fuel)
        throw Issue("E_FUEL", "instruction budget exhausted", true);
      if (!(steps & 255)) {
        tick();
        if (h.used() >= next_gc) collect();
      }
      switch (op.op) {
        case Op::Null:
          push({});
          break;
        case Op::True:
        case Op::False:
          push(h.boolean(op.op == Op::True));
          break;
        case Op::Int:
        case Op::String:
        case Op::Float:
          push(op.flags == 1 ? Value{a} : literal(h, inst, a));
          break;
        case Op::Load:
        case Op::Global: {
          Value v = op.op == Op::Load ? stack[base + a] : inst.globals[a];
          if (!opt.fuel && (steps & 255) != 255 && pc < fn.count()) {
            auto next = fn.op(pc);
            if (next.op == Op::Load || next.op == Op::Global) {
              push(v);
              v = next.op == Op::Load ? stack[base + next.a]
                                      : inst.globals[next.a];
              ++pc;
              ++steps;
            } else if (next.op == Op::Field &&
                       h.record_slot(v, u.module.strings[next.a], v, false)) {
              ++pc;
              ++steps;
            }
          }
          // Consume an immediate operand without materializing it on the
          // stack. Leave overflow and non-integers to the normal operators.
          if (!opt.fuel && v.small() && (steps & 255) <= 253 &&
              pc + 1 < fn.count()) {
            auto imm = fn.op(pc);
            if (imm.op == Op::Int && imm.flags == 1) {
              auto op2 = fn.op(pc + 1).op;
              int x = v.small_int(), y = Value{imm.a}.small_int();
              if (op2 == Op::Add || op2 == Op::Sub) {
                int z = op2 == Op::Add ? x + y : x - y;
                if (z >= -(1 << 30) && z < (1 << 30)) {
                  v = Value::immediate(z);
                  pc += 2;
                  steps += 2;
                }
              } else if (op2 >= Op::Eq && op2 <= Op::Ge) {
                bool yes = op2 == Op::Eq   ? x == y
                           : op2 == Op::Ne ? x != y
                           : op2 == Op::Lt ? x < y
                           : op2 == Op::Le ? x <= y
                           : op2 == Op::Gt ? x > y
                                           : x >= y;
                pc += 2;
                steps += 2;
                if ((steps & 255) != 255 && pc < fn.count()) {
                  auto branch = fn.op(pc);
                  if (branch.op == Op::JumpFalse || branch.op == Op::JumpTrue) {
                    pc = yes == (branch.op == Op::JumpTrue) ? branch.a : pc + 1;
                    ++steps;
                    break;
                  }
                }
                v = h.boolean(yes);
              }
            }
          }
          // A nil comparison cannot call user code. Fuse the branch only
          // when its complete sequence fits in this polling window.
          if (!opt.fuel && (steps & 255) <= 251 && pc + 2 < fn.count() &&
              fn.op(pc).op == Op::Null) {
            auto cmp = fn.op(pc + 1).op;
            if (cmp == Op::Eq || cmp == Op::Ne) {
              bool yes = (!v.bits) == (cmp == Op::Eq);
              auto branch = fn.op(pc + 2);
              if (branch.op == Op::JumpFalse || branch.op == Op::JumpTrue) {
                pc = yes == (branch.op == Op::JumpTrue) ? branch.a : pc + 3;
                steps += 3;
                break;
              }
              v = h.boolean(yes);
              pc += 2;
              steps += 2;
            }
          }
          push(v);
          break;
        }
        case Op::SetGlobal:
        case Op::Store:
          (op.op == Op::Store ? stack[base + a] : inst.globals[a]) =
              stack.back();
          // A statement discards its assignment result. Fold the pop only
          // inside the current polling window, charging both instructions.
          if (!opt.fuel && (steps & 255) != 255 && pc < fn.count() &&
              fn.op(pc).op == Op::Pop) {
            ++pc;
            ++steps;
            pop();
          }
          break;
        case Op::Pop:
          pop();
          break;
        case Op::Dup:
          push(stack.back());
          break;
        case Op::Dup2:
          push(stack[stack.size() - 2]);
          push(stack[stack.size() - 2]);
          break;
        case Op::Swap:
          std::iter_swap(stack.end() - 1, stack.end() - 2);
          break;
        case Op::Array:
        case Op::Object: {
          if (op.op == Op::Object && op.flags == 1) {
            const auto& keys = u.records.at(a);
            auto values = Args(stack).last(keys.size());
            Value obj = h.fixed_record(&keys, values);
            if (!obj.bits) {
              Value pairs[62];
              for (size_t j = 0; j < keys.size(); ++j) {
                pairs[2 * j] = literal(h, inst, keys[j]);
                pairs[2 * j + 1] = values[j];
              }
              obj = h.record(Args(pairs, keys.size() * 2), &keys);
            }
            stack.resize(stack.size() - keys.size());
            push(obj);
            break;
          }
          bool arr = op.op == Op::Array;
          size_t start = stack.size() - a * (arr ? 1 : 2);
          Value o = arr ? h.array() : h.record(Args(stack).subspan(start));
          if (arr)
            for (size_t i = start; i < stack.size(); ++i) h.push(o, stack[i]);
          stack.resize(start);
          push(o);
          break;
        }
        case Op::Field:
          if (!h.record_slot(stack.back(), u.module.strings[a], stack.back(),
                             false))
            stack.back() =
                field(h, fields_of(stack.back()), u.module.strings[a]);
          break;
        case Op::SetField: {
          auto val = pop(), o = pop();
          if (!h.record_slot(o, u.module.strings[a], val, true))
            set_member(o, u.module.strings[a], val);
          push(val);
          break;
        }
        case Op::Len:
          stack.back() = h.integer(h.size(stack.back()));
          break;
        case Op::Extend: {
          auto src = pop(), dst = stack.back();
          if (h.kind(src) != h.kind(dst))
            throw ValueError("E_TYPE", "spread source and destination differ");
          auto count = h.size(src);
          for (size_t n = 0; n < count; ++n) {
            if (h.kind(dst) == Kind::Array)
              h.push(dst, h.at(src, n));
            else
              h.set(dst, h.as_string(h.key_at(src, n)), h.value_at(src, n));
          }
          break;
        }
        case Op::Rest: {
          auto skip = pop(), src = pop();
          if (h.kind(src) == Kind::Array) {
            Value r = h.array();
            for (size_t n = h.as_uint(skip); n < h.size(src); ++n)
              h.push(r, h.at(src, n));
            push(r);
          } else {
            Value r = h.object();
            for (size_t n = 0; n < h.size(src); ++n) {
              auto k = h.as_string(h.key_at(src, n));
              bool include = true;
              for (size_t j = 0; j < h.size(skip); ++j)
                if (h.as_string(h.at(skip, j)) == k) {
                  include = false;
                  break;
                }
              if (include) h.set(r, k, h.value_at(src, n));
            }
            push(r);
          }
          break;
        }
        case Op::GetOpt:
        case Op::Get: {
          auto key = pop();
          if (h.indexed(stack.back(), key, stack.back(), false)) break;
          auto o = fields_of(pop());
          auto kind = h.kind(o);
          if (kind == Kind::Object)
            push(op.op == Op::GetOpt ? h.get(o, h.as_string(key))
                                     : h.member(o, h.as_string(key)));
          else if (op.op == Op::GetOpt && h.as_uint(key) >= h.size(o))
            push({});
          else if (kind == Kind::String) {
            auto i = h.as_uint(key);
            auto s = h.as_string(o);
            if (i >= s.size())
              throw ValueError("E_BOUNDS", "string index out of bounds");
            push(h.string(s.substr(i, 1)));
          } else
            push(h.at(o, h.index(o, key)));
          break;
        }
        case Op::Set: {
          auto val = pop(), key = pop(), o = pop();
          if (h.indexed(o, key, val, true)) {
            push(val);
            break;
          }
          if (h.kind(fields_of(o)) == Kind::Object)
            set_member(o, h.as_string(key), val);
          else
            h.put(o, h.index(o, key), val);
          push(val);
          break;
        }
        case Op::Neg:
          stack.back() = numeric_neg(h, stack.back());
          break;
        case Op::Not:
          stack.back() = h.boolean(!truth(h, stack.back()));
          break;
        case Op::BitNot:
          stack.back() = h.integer(~h.as_int(stack.back()));
          break;
        case Op::Jump:
          if (a < pc - 1 && pc - 1 != rejected && opt.jit && !opt.fuel &&
              stack.size() == base + fn.locals) {
            auto locals = std::span<Value>(stack).subspan(base, fn.locals);
            LoopContext ctx{h, inst, a};
            const auto head = a;
            if (jit.enter(fn, a, pc - 1, locals, inst.globals, opt.threshold,
                          u.prepared, &rejected, &ctx)) {
              if (h.used() >= next_gc) collect();
              tick();
              if (a != head) {
                pc = a;
                break;
              }
            }
          }
          if (op.flags && uint32_t(op.b) + op.flags <= fn.locals)
            std::fill_n(stack.data() + base + op.b, op.flags, Value{});
          pc = a;
          break;
        case Op::JumpFalse:
        case Op::JumpTrue:
          if (truth(h, pop()) == (op.op == Op::JumpTrue)) pc = a;
          break;
        case Op::Native:
          push(foreign_call(*this, u.module.foreign.at(a),
                            Args(stack).subspan(base, nargs), u.module));
          break;
        case Op::Provided:
          push(h.boolean(a < nargs));
          break;
        case Op::Function:
          push(function_value(inst, op, base, closure));
          break;
        case Op::Capture:
          push(h.at(h.payload(closure), 2 + a));
          break;
        case Op::SetCapture:
          h.put(h.payload(closure), 2 + a, stack.back());
          break;
        case Op::Construct:
          stack.back() = construct(inst, a, stack.back());
          break;
        case Op::Invoke:
        case Op::Method:
        case Op::Call: {
          // A single call may have allocated several MiB since the last
          // instruction poll. All arguments still have stack roots here.
          if (h.used() >= std::max<size_t>(next_gc, 262144)) collect();
          bool meth = op.op == Op::Method;
          size_t offset = stack.size() - op.b - (op.op != Op::Call);
          if (op.flags == 2) {
            auto packed = pop();
            size_t size = h.size(packed);
            if (size > 65535)
              throw ValueError("E_ARITY", "too many spread arguments");
            for (size_t n = 0; n < size; ++n) push(h.at(packed, n));
          }
          Value result;
          auto argv = Args(stack).subspan(offset);
          if (op.op == Op::Invoke)
            result = apply(offset);
          else if (meth)
            result = member_call(u.module.strings[a], offset);
          else {
            const auto& target = u.calls.at(a);
            if (target.global)
              result = call_value(
                  instances.at(target.unit).globals.at(target.index), argv);
            else if (target.unit) {
              if (target.unit == &u && target.index == fid &&
                  fn.flavor == Flavor::Plain && handlers.empty() &&
                  !fn.variadic && !closure.bits && op.flags != 2) {
                if (callers.size() >= 65535 || offset + fn.locals > 1024 * 1024)
                  throw Issue("E_STACK", "VM stack limit exceeded", true);
                callers.push_back({pc, uint32_t(base), uint32_t(nargs)});
                pc = 0;
                base = offset;
                nargs = op.b;
                stack.resize(base + fn.locals);
                if (try_recursive && nargs == fn.arity) {
                  auto prior = jit.runs;
                  try_recursive = jit.recurse(u, fid, h, stack, base, pc,
                                              callers, opt.threshold, next_gc);
                  if (prior != jit.runs) tick();
                }
                continue;
              }
              if (opt.fuel || depth >= 256 || offset > 1024 * 1024 ||
                  target.unit != &u ||
                  !project(h, u, u.module.functions[target.index], argv, steps,
                           result))
                result =
                    invoke(instances.at(target.unit), target.index, offset);
            } else {
              if (op.flags == 2) {
                auto t = cfg.tools.find(target.builtin);
                if (t != cfg.tools.end()
                        ? t->second.arity != argv.size()
                        : !validate_builtin(target.builtin, argv.size()))
                  throw ValueError("E_ARITY", "wrong spread argument count");
              }
              result = builtin(target.builtin, argv, target.group);
            }
          }
          stack.resize(offset);
          push(result);
          break;
        }
        case Op::Try:
          handlers.push_back({stack.size(), a});
          break;
        case Op::EndTry:
          handlers.pop_back();
          break;
        case Op::Throw: {
          Issue issue("E_THROW", format(h, stack.back(), true));
          issue.thrown = true;
          issue.value = pop();
          throw issue;
        }
        case Op::Return: {
          auto result = pop();
          if (callers.empty()) return result;
          auto caller = callers.back();
          callers.pop_back();
          stack.resize(base);
          handlers.clear();
          base = caller.base;
          pc = caller.pc;
          nargs = caller.argc;
          push(result);
          break;
        }
        case Op::Check:
          check_type(stack.back(), u.module.strings[a]);
          break;
        default: {
          auto right = pop();
          auto& left = stack.back();
          // Immediate payloads are signed 31-bit. Division cannot overflow
          // int32 here. Non-inline results and errors use normal promotion.
          if (left.small() && right.small()) {
            auto x = left.small_int(), y = right.small_int();
            int64_t result;
            switch (op.op) {
              case Op::Add:
                result = x + y;
                break;
              case Op::Sub:
                result = x - y;
                break;
              case Op::Mul:
                result = int64_t(x) * y;
                break;
              case Op::Div:
                if (!y) goto general;
                result = x / y;
                break;
              case Op::Mod:
                if (!y) goto general;
                result = x % y;
                break;
              case Op::BitAnd:
                result = x & y;
                break;
              case Op::BitOr:
                result = x | y;
                break;
              case Op::BitXor:
                result = x ^ y;
                break;
              case Op::Eq:
                left = h.boolean(x == y);
                continue;
              case Op::Ne:
                left = h.boolean(x != y);
                continue;
              case Op::Lt:
                left = h.boolean(x < y);
                continue;
              case Op::Le:
                left = h.boolean(x <= y);
                continue;
              case Op::Gt:
                left = h.boolean(x > y);
                continue;
              case Op::Ge:
                left = h.boolean(x >= y);
                continue;
              default:
                goto general;
            }
            left = result >= -(1 << 30) && result < (1 << 30)
                       ? Value::immediate(int32_t(result))
                       : h.integer(result);
            break;
          }
          if (op.op == Op::Eq || op.op == Op::Ne) {
            // nil has no numeric conversion or overloaded equality.
            if (!left.bits || !right.bits) {
              left = h.boolean((left == right) == (op.op == Op::Eq));
              break;
            }
          }
          if (op.op >= Op::Add && op.op <= Op::Div && !opt.fuel) {
            double x, y;
            if (!h.read_real(left, x) || !h.read_real(right, y)) goto general;
            auto v = evaluate_real(op.op, x, y);
            while (pc < fn.count() && (steps & 255) != 255) {
              auto load = fn.op(pc);
              // In a nested expression the previous operand can already
              // be on the stack. Do not consume a local or another frame.
              if (load.op >= Op::Add && load.op <= Op::Div &&
                  stack.size() > base + fn.locals + 1) {
                Value lhs = stack[stack.size() - 2];
                if (lhs.small())
                  x = lhs.small_int();
                else if (!h.read_real(lhs, x))
                  break;
                v = evaluate_real(load.op, x, v);
                stack.pop_back();
                ++pc;
                ++steps;
                continue;
              }
              if (pc + 1 >= fn.count() || (steps & 255) == 254) break;
              auto arithmetic = fn.op(pc + 1).op;
              if (arithmetic < Op::Add || arithmetic > Op::Div) break;
              Value more;
              if (load.op == Op::Load)
                more = stack[base + load.a];
              else if (load.op == Op::Global)
                more = inst.globals[load.a];
              else if (load.op == Op::Int && load.flags == 1)
                more = Value{load.a};
              else
                break;
              if (more.small())
                y = more.small_int();
              else if (!h.read_real(more, y))
                break;
              v = evaluate_real(arithmetic, v, y);
              pc += 2;
              steps += 2;
            }
            stack.back() = h.real(v);
            break;
          }
        general:
          left = binary(h, op.op, left, right);
          break;
        }
      }
    } catch (Issue& e) {
      trap(e);
    } catch (const ValueError& e) {
      Issue err(e.code, e.what(),
                e.code == "E_HEAP_LIMIT" || e.code == "E_OUTPUT_LIMIT");
      trap(err);
    } catch (const Error& e) {
      Issue err(e.code, e.what(), e.code == "E_PERMISSION");
      trap(err);
    }
  }
  return {};
}
}  // namespace sj
