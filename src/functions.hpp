#pragma once
#include "runtime.hpp"

namespace sj {
// Opaque payloads cannot be forged by JSON input or by object literals.
// Their references participate in the normal tracing collector.
inline constexpr uint32_t function_kind = 1, instance_kind = 2;
}  // namespace sj
