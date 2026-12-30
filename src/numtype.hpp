#pragma once
#include <cstdint>
#include <string_view>
namespace sj {
// The literal opcode stores this value in b. Zero means an unsuffixed token.
enum class Num : std::uint16_t {
  Int,
  U64,
  I8,
  U8,
  I16,
  U16,
  I32,
  U32,
  I64,
  F32,
  F64,
  Invalid
};
inline constexpr std::string_view number_names[]{
    "int", "u64", "i8", "u8", "i16", "u16", "i32", "u32", "i64", "f32", "f64"};
constexpr Num num_type(std::string_view name) {
  for (unsigned i = 0; i < unsigned(Num::Invalid); ++i)
    if (number_names[i] == name) return Num(i);
  return Num::Invalid;
}
constexpr Num element_type(std::string_view n) {
  if (n.ends_with("_array")) n.remove_suffix(6);
  if (n == "byte" || n == "uint8") return Num::U8;
  if (n == "int8") return Num::I8;
  if (n == "int16") return Num::I16;
  if (n == "int32") return Num::I32;
  if (n == "int64") return Num::I64;
  if (n == "uint16") return Num::U16;
  if (n == "uint32" || n == "uint") return Num::U32;
  if (n == "uint64") return Num::U64;
  if (n == "float32" || n == "float") return Num::F32;
  if (n == "float64" || n == "double") return Num::F64;
  return num_type(n);
}
constexpr bool is_unsigned(Num t) {
  return t == Num::U8 || t == Num::U16 || t == Num::U32 || t == Num::U64;
}
constexpr bool mixed_u64(Num x, Num y) {
  return (x == Num::U64 && y < Num::F32 && !is_unsigned(y)) ||
         (y == Num::U64 && x < Num::F32 && !is_unsigned(x));
}
constexpr auto mixed_message =
    "mixed u64 and signed integer requires an explicit conversion";
constexpr unsigned num_bits(Num t) {
  switch (t) {
    case Num::I8:
    case Num::U8:
      return 8;
    case Num::I16:
    case Num::U16:
      return 16;
    case Num::I32:
    case Num::U32:
    case Num::Int:
    case Num::F32:
      return 32;
    default:
      return 64;
  }
}
}  // namespace sj
