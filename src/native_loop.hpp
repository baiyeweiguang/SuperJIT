#pragma once
#include "code.hpp"
#include "heap.hpp"

namespace sj {
struct Instance;
struct LoopContext {
  Heap& heap;
  Instance& instance;
  uint32_t& resume;
};

// A numeric region has no pointers into a runtime. Each invocation borrows
// the live frame and arrays again and checks all input representations.
class NativeLoop {
 public:
  struct Plan;
  ~NativeLoop();
  static std::unique_ptr<NativeLoop> compile(const Function&, uint32_t head,
                                             uint32_t back, std::span<Value>,
                                             LoopContext&,
                                             std::vector<uint8_t>&, bool trace);
  bool run(void* code, std::span<Value>, LoopContext&, uint32_t& trips,
           uint64_t& work);

 private:
  std::unique_ptr<Plan> plan;
};
}  // namespace sj
