#pragma once
#include <memory>
#include <span>

#include "code.hpp"
#include "heap.hpp"

namespace sj {
struct LoopContext;
struct Unit;
struct Continuation {
  uint32_t pc, base, argc;
};

// One instance per runtime. The module and its immutable functions must outlive
// this cache. Each native invocation commits at most 4096 complete loop trips.
class RegionJit {
  struct State;
  std::unique_ptr<State> state;

 public:
  RegionJit();
  ~RegionJit();
  RegionJit(const RegionJit&) = delete;
  RegionJit& operator=(const RegionJit&) = delete;

  // Called only by the single-threaded host before publishing an
  // immutable module graph to workers. Does not execute any user code.
  void prepare(const Module& module);
  bool enter(const Function& fn, std::uint32_t head, std::uint32_t back,
             std::span<Value> locals, std::span<Value> globals,
             unsigned threshold, const RegionJit* prepared = nullptr,
             uint32_t* rejected = nullptr, LoopContext* loop = nullptr);
  // Called at a direct self-call after the VM has populated its frame.
  // Updates the VM stack and PC on a completed call or a guarded exit.
  // False means the function is structurally ineligible for this activation.
  bool recurse(const Unit& unit, uint32_t id, Heap& heap,
               std::vector<Value>& stack, size_t& base, uint32_t& pc,
               std::vector<Continuation>& callers, unsigned threshold,
               size_t until_gc, bool lookup_only = false);
  uint64_t guard_exits = 0, budget_exits = 0, depth_exits = 0;
  uint64_t native_allocations = 0, record_calls = 0, recursive_calls = 0,
           mapped = 0, scratch_bytes = 0, recursive_exits = 0;
  bool dump_jit = false, dump_ir = false;
  std::uint64_t prepared_runs = 0;
  std::uint64_t bytes = 0, runs = 0, compiles = 0, steps = 0, instructions = 0;
};
}  // namespace sj
