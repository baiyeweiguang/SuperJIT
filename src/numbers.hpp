#pragma once
#include "runtime.hpp"
namespace sj {
struct NumericSpec {
  Text name;
  int min, max;
};
std::span<const NumericSpec> numeric_specs();
bool validate_numeric(Text name, int count);
Value numeric_builtin(Runtime&, Text name, Args);
bool numeric_check(Heap&, Value, Text label);
Value numeric_literal(Heap&, const Ins&, Text);
Value numeric_neg(Heap&, Value);
}  // namespace sj
