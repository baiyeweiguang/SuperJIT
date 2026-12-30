#pragma once
#include <span>
#include <string_view>
namespace sj {
struct TaskSpec {
  std::string_view name;
  int min, max;
};
std::span<const TaskSpec> task_specs();
bool validate_task(std::string_view name, int count);
}  // namespace sj
