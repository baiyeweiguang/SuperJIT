#pragma once
#include "runtime.hpp"
namespace sj {
struct ExtraSpec {
  Text name;
  int min, max;
  Text module = "", member = "", perm = "";
};
std::span<const ExtraSpec> extra_specs();
bool validate_extra(Text, int);
Value extra_builtin(Runtime&, Text, Args);
Value process_handle(Runtime&, Text, Args);
Value arm_eval(Heap&, Args);
std::string canonical_json(const Heap&, Value);
}  // namespace sj
