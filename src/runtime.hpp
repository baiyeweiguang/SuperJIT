#pragma once
#include <poll.h>

#include <chrono>
#include <map>
#include <memory>
#include <span>
#include <vector>

#include "code.hpp"
#include "effects.hpp"
#include "engine.hpp"
#include "heap.hpp"
#include "jit.hpp"
namespace sj {
using namespace std::literals;
using Text = std::string_view;
using Args = std::span<const Value>;
using Clock = std::chrono::steady_clock;
void append_counter(std::string& out, Text prefix, uint64_t value);
struct Tool {
  unsigned arity;
  Engine::Callback callback;
};
struct Config {
  std::string root, allow;
  std::map<std::string, Tool, std::less<>> tools;
  size_t read_bytes = 16u << 20;
  bool permits(Text name) const;
  std::string resolve(Text file, const std::string& from,
                      bool writing = false) const;
};
struct Unit;
enum class BuiltinGroup : uint8_t { Dynamic, Core, Numeric, Task, Extra };
struct Binding {
  const Unit* unit = nullptr;
  uint32_t index = 0;
  std::string builtin;
  bool global = false;
  BuiltinGroup group = BuiltinGroup::Dynamic;
};
struct Unit {
  Module module;
  std::vector<const Unit*> deps;
  std::map<std::string, uint32_t, std::less<>> symbols;
  std::vector<Binding> calls;
  std::vector<Ins> constants;
  std::vector<std::vector<uint32_t>> records;
  size_t instructions = 0;
  const RegionJit* prepared = nullptr;
  bool pinned = false;
};
struct Instance {
  const Unit* unit;
  std::vector<Value> globals;
  std::vector<Value> literals;
  uint32_t serial = 0;
};
struct Issue {
  std::string code, message, path;
  Loc loc;
  std::vector<std::string> trace;
  Value value;
  bool thrown = false;
  bool fatal = false;
  Issue(std::string c, std::string m, bool hard = false)
      : code(std::move(c)), message(std::move(m)), fatal(hard) {}
};
struct Options {
  size_t max_output = 512 * 1024;
  bool jit = true, check = false, dump = false;
  unsigned threshold = 64;
  Clock::time_point deadline = Clock::time_point::max();
  uint64_t fuel = 0;
};
namespace tasks {
struct Network;
}
struct TaskState;
struct Runtime {
  const Config& cfg;
  Heap& h;
  Options opt;
  Value input{}, args{}, str_arg{};
  std::string output, effects;
  size_t pending_effect_bytes = 0;
  EffectSeries series;
  unsigned gc_count = 0;
  size_t code_bytes = 0, position_bytes = 0;
  uint64_t steps = 0;
  RegionJit jit;
  friend struct TaskState;
  friend Value foreign_call(Runtime&, const Foreign&, Args, const Module&);
  // Stop jobs before releasing sockets (reverse destruction order).
  std::shared_ptr<tasks::Network> network;
  std::shared_ptr<TaskState> task_state;
  bool task_entry() const;
  Value start_task(Instance& inst, uint32_t fid, size_t base,
                   Value closure = {});
  Value task_builtin(Text name, Args args);
  Text task_type(Value v) const;
  bool is_async_task(Value v) const;
  void task_roots(std::vector<Value>& roots) const;
  void drain_tasks(Value result);
  void stop_tasks() noexcept;
  void task_tick();
  void socket_closed(int fd);
  int cooperative_poll(::pollfd* fds, size_t count, int timeout_ms);
  std::shared_ptr<struct SystemState> system_state;
  std::shared_ptr<struct ForeignState> foreign_state;
  std::string task_dir;
  const std::string& current_dir() const {
    return task_dir.empty() ? cfg.root : task_dir;
  }
  std::map<std::string, std::string> env_changes;
  void tick();
  void write(Text text);
  void effect(Text operation, Text name, Text state);
  void authorize(Text perm);
  void collect(Value result = {});
  void prepare_allocation(size_t bytes);
  Value builtin(Text name, Args a, BuiltinGroup group = BuiltinGroup::Dynamic);
  Value method(Text name, Args a);
  Value exec(const Unit* entry, Text target);
  Value call_value(Value callee, Args arguments);
  void append_stats(std::string& out) const;
  Runtime(const Config& c, Heap& heap, size_t limit)
      : cfg(c),
        h(heap),
        heap_limit(limit),
        next_gc(limit < 65536 ? limit / 2 : 32768) {}

 private:
  std::vector<Value> stack;
  std::map<const Unit*, Instance> instances;
  unsigned depth = 0;
  size_t heap_limit, next_gc;
  Value init(const Unit* u);
  Value invoke(Instance& ins, uint32_t fid, size_t base, Value closure = {});
  Instance& owner(Value payload);
  Value function_value(Instance& inst, Ins op, size_t base, Value closure);
  Value apply(size_t base);
  Value member_call(Text method_name, size_t base);
  Value construct(Instance& inst, uint32_t class_id, Value fields);
  Value fields_of(Value obj);
  void set_member(Value obj, Text name, Value value);
  void check_type(Value v, Text type);
};
Value http_call(Runtime& vm, Text name, Args a);
Value run_process(Runtime& vm, Args a, bool internal = false);
std::string format(Heap&, Value, bool summary = false);
std::string type_name(Heap&, Value);
Value binary(Heap&, Op op, Value x, Value y);
bool truth(const Heap&, Value);
std::string describe_tools(const Config&, const Unit* app);
std::string std_symbol(Text module, Text name);
bool validate_builtin(Text name, int count,
                      BuiltinGroup* group = nullptr);  // -1 for imports
std::string encode_issue(const Issue&, Text phase);
}  // namespace sj
