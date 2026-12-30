#pragma once
#include <memory>
#include <span>

#include "code.hpp"
#include "heap.hpp"

namespace sj {
struct LoopContext;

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
  bool dump_jit = false, dump_ir = false;
  std::uint64_t prepared_runs = 0;
  std::uint64_t bytes = 0, runs = 0, compiles = 0, steps = 0, instructions = 0;
};
}  // namespace sj
