#include "functions.hpp"

namespace sj {

// Serial numbers are local to a request and stable across a worker snapshot.
// Do not put host pointers or writable metadata in script-visible objects.
Instance& Runtime::owner(Value payload) {
  auto serial = h.as_uint(h.at(payload, 0));
  for (auto& [_, instance] : instances)
    if (instance.serial == serial) return instance;
  throw ValueError("E_FUNCTION", "missing module instance");
}

Value Runtime::function_value(Instance& inst, Ins op, size_t base,
                              Value closure) {
  auto source = &inst;
  uint32_t index = op.a;
  if (!op.b) {
    auto& binding = inst.unit->calls.at(op.a);
    if (!binding.unit)
      return h.opaque(function_kind, h.string(binding.builtin));
    source = &instances.at(binding.unit);
    index = binding.index;
    if (binding.global) return source->globals.at(index);
  }
  auto& captures = source->unit->module.functions.at(index).captures;
  auto payload = h.filled_array(2 + captures.size(), {});
  h.put(payload, 0, h.integer(source->serial));
  h.put(payload, 1, h.integer(index));
  // Snapshot each free variable when the lambda is evaluated. Later
  // capture writes affect this closure; references still alias their values.
  for (size_t n = 0; n < captures.size(); ++n) {
    auto cap = captures[n];
    Value value = cap.enclosing ? h.at(h.payload(closure), cap.index + 2)
                  : cap.global  ? inst.globals.at(cap.index)
                                : stack.at(base + cap.index);
    h.put(payload, n + 2, value);
  }
  return h.opaque(function_kind, payload);
}

Value Runtime::apply(size_t base) {
  auto callable = stack.at(base);
  if (h.opaque_kind(callable) != function_kind)
    throw ValueError("E_TYPE", "value is not callable");
  auto payload = h.payload(callable);
  if (h.kind(payload) == Kind::String) {
    auto name = h.as_string(payload);
    auto args = Args(stack).subspan(base + 1);
    auto t = cfg.tools.find(name);
    if (t != cfg.tools.end() ? t->second.arity != args.size()
                             : !validate_builtin(name, args.size()))
      throw ValueError("E_ARITY",
                       "wrong argument count for " + std::string(name));
    return builtin(name, args);
  }
  return invoke(owner(payload), h.as_uint(h.at(payload, 1)), base + 1,
                callable);
}

Value Runtime::call_value(Value callee, Args arguments) {
  // The caller may be forwarding an argument span backed by the VM stack.
  auto base = stack.size();
  std::vector<Value> copy(arguments.begin(), arguments.end());
  struct Restore {
    std::vector<Value>& stack;
    size_t base;
    ~Restore() { stack.resize(base); }
  } restore{stack, base};
  stack.push_back(callee);
  stack.insert(stack.end(), copy.begin(), copy.end());
  return apply(base);
}

Value Runtime::construct(Instance& inst, uint32_t class_id, Value fields) {
  auto payload = h.filled_array(3, {});
  h.put(payload, 0, h.integer(inst.serial));
  h.put(payload, 1, h.integer(class_id));
  h.put(payload, 2, fields);
  return h.opaque(instance_kind, payload);
}

Value Runtime::fields_of(Value obj) {
  return h.opaque_kind(obj) == instance_kind ? h.at(h.payload(obj), 2) : obj;
}
void Runtime::set_member(Value obj, Text name, Value value) {
  if (h.opaque_kind(obj) == instance_kind) {
    auto payload = h.payload(obj);
    auto& cls =
        owner(payload).unit->module.classes.at(h.as_uint(h.at(payload, 1)));
    for (auto& [key, type] : cls.fields)
      if (key == name) {
        if (!type.empty()) check_type(value, type);
        h.set(h.at(payload, 2), name, value);
        return;
      }
    throw ValueError("E_FIELD",
                     "unknown field " + std::string(name) + " in " + cls.name);
  }
  h.set(obj, name, value);
}
Value Runtime::member_call(Text name, size_t base) {
  auto obj = stack.at(base);
  if (h.opaque_kind(obj) == instance_kind) {
    auto payload = h.payload(obj);
    auto& inst = owner(payload);
    auto& cls = inst.unit->module.classes.at(h.as_uint(h.at(payload, 1)));
    for (auto& [key, fid] : cls.methods)
      if (key == name) return invoke(inst, fid, base);
    throw ValueError("E_METHOD",
                     "unknown method " + std::string(name) + " in " + cls.name);
  }
  if (h.kind(obj) == Kind::Object && h.has(obj, name)) {
    stack[base] = h.get(obj, name);
    return apply(base);
  }
  return method(name, Args(stack).subspan(base));
}
}  // namespace sj
