#include "numbers.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <numbers>
#include <numeric>

#include "parse_number.hpp"
namespace sj {
namespace {
constexpr auto table = [] {
  std::array specs = std::to_array<NumericSpec>({
      {"char_code", 2, 2},
      {"str_find", 2, 3},
      {"append", 2, 2},
      {"seq_slice", 2, 3},
      {"raw_alloc", 1, 1},
      {"raw_ptr_of", 1, 1},
      {"raw_slice_of", 2, 2},
      {"raw_null", 0, 0},
      {"raw_free_memory", 1, 1},
      {"raw_address", 1, 1},
      {"raw_ptr_from_address", 1, 1},
      {"raw_slice_from_address", 2, 2},
      {"int", 1, 1},
      {"i8", 1, 1},
      {"i16", 1, 1},
      {"i32", 1, 1},
      {"i64", 1, 1},
      {"u8", 1, 1},
      {"u16", 1, 1},
      {"u32", 1, 1},
      {"u64", 1, 1},
      {"f32", 1, 1},
      {"f64", 1, 1},
      {"int_array", 1, 2},
      {"byte_array", 1, 2},
      {"i8_array", 1, 2},
      {"i16_array", 1, 2},
      {"i32_array", 1, 2},
      {"i64_array", 1, 2},
      {"u8_array", 1, 2},
      {"u16_array", 1, 2},
      {"u32_array", 1, 2},
      {"u64_array", 1, 2},
      {"f32_array", 1, 2},
      {"f64_array", 1, 2},
      {"int8_array", 1, 2},
      {"int16_array", 1, 2},
      {"int32_array", 1, 2},
      {"int64_array", 1, 2},
      {"uint8_array", 1, 2},
      {"uint16_array", 1, 2},
      {"uint32_array", 1, 2},
      {"uint64_array", 1, 2},
      {"float32_array", 1, 2},
      {"float64_array", 1, 2},
      {"uint_array", 1, 2},
      {"float_array", 1, 2},
      {"double_array", 1, 2},
      {"abs", 1, 1},
      {"fabs", 1, 1},
      {"floor", 1, 1},
      {"ceil", 1, 1},
      {"round", 1, 1},
      {"trunc", 1, 1},
      {"sign", 1, 1},
      {"sqrt", 1, 1},
      {"cbrt", 1, 1},
      {"exp", 1, 1},
      {"exp2", 1, 1},
      {"expm1", 1, 1},
      {"log", 1, 2},
      {"log2", 1, 1},
      {"log10", 1, 1},
      {"log1p", 1, 1},
      {"pow", 2, 2},
      {"sin", 1, 1},
      {"cos", 1, 1},
      {"tan", 1, 1},
      {"asin", 1, 1},
      {"acos", 1, 1},
      {"atan", 1, 1},
      {"atan2", 2, 2},
      {"sinh", 1, 1},
      {"cosh", 1, 1},
      {"tanh", 1, 1},
      {"asinh", 1, 1},
      {"acosh", 1, 1},
      {"atanh", 1, 1},
      {"degrees", 1, 1},
      {"deg", 1, 1},
      {"radians", 1, 1},
      {"rad", 1, 1},
      {"hypot", 0, 65535},
      {"fmod", 2, 2},
      {"remainder", 2, 2},
      {"copysign", 2, 2},
      {"fma", 3, 3},
      {"ldexp", 2, 2},
      {"scalbn", 2, 2},
      {"nextafter", 2, 2},
      {"frexp", 1, 1},
      {"modf", 1, 1},
      {"isnan", 1, 1},
      {"isinf", 1, 1},
      {"isfinite", 1, 1},
      {"signbit", 1, 1},
      {"erf", 1, 1},
      {"erfc", 1, 1},
      {"gamma", 1, 1},
      {"lgamma", 1, 1},
      {"fround", 1, 1},
      {"clz32", 1, 1},
      {"imul", 2, 2},
      {"isclose", 2, 4},
      {"gcd", 0, 65535},
      {"lcm", 0, 65535},
      {"isqrt", 1, 1},
      {"min", 0, 65535},
      {"max", 0, 65535},
      {"clamp", 3, 3},
      {"random", 0, 1},
  });
  std::sort(specs.begin(), specs.end(),
            [](auto& a, auto& b) { return a.name < b.name; });
  return specs;
}();
[[noreturn]] void range() {
  throw ValueError("E_RANGE", "numeric value out of range");
}
Value convert(Heap& h, Num t, Value v) {
  if (t == Num::F64) return h.real(h.as_double(v));
  if (t == Num::F32) return h.real32(float(h.as_double(v)));
  if (h.kind(v) == Kind::F64) {
    // C++ floating-to-integer conversions truncate toward zero. Guard
    // the representable truncated range before doing the conversion.
    auto d = h.as_double(v);
    if (is_unsigned(t)) {
      if (!(d > -1 && d < 0x1p64)) range();
      return h.fixed(t, std::uint64_t(d));
    }
    if (!(d >= -0x1p63 && d < 0x1p63)) range();
    return h.fixed(t, std::uint64_t(std::int64_t(d)));
  }
  return h.fixed(t, is_unsigned(t) ? h.as_uint(v) : std::uint64_t(h.as_int(v)));
}
Value raw(Heap& h, Text n, Args a) {
  auto open = n.find('<');
  Num t = open == Text::npos
              ? Num::Int
              : element_type(n.substr(open + 1, n.size() - open - 2));
  n = n.substr(0, open);
  auto length = [&](Value v) {
    auto x = h.as_uint(v);
    if (x > INT32_MAX) range();
    return std::int64_t(x);
  };
  if (n == "raw_alloc") return h.raw_alloc(t, length(a[0]));
  if (n == "raw_null") return h.raw_from(t, 0);
  if (n == "raw_ptr_from_address") return h.raw_from(t, h.as_uint(a[0]));
  if (n == "raw_slice_from_address")
    return h.raw_from(t, h.as_uint(a[0]), length(a[1]));
  if (n == "raw_ptr_of") return h.raw_view(a[0], 0);
  if (n == "raw_slice_of") return h.raw_view(a[0], 0, length(a[1]));
  if (n == "raw_address") return h.uinteger(h.raw_address(a[0]));
  if (n == "raw_free_memory") {
    h.raw_free(a[0]);
    return {};
  }
  throw ValueError("E_NAME", "unknown raw operation");
}
Value sequence(Runtime& vm, Text n, Args a) {
  auto& h = vm.h;
  bool append = n == "append", slice = n == "seq_slice";
  Value src = a[0];
  bool copy = h.kind(src) == Kind::Array;
  if ((append || slice) && !copy)
    throw ValueError("E_TYPE", "sequence expected");
  size_t start = 0, count = copy ? h.size(src) : h.as_uint(src);
  if (slice) {
    if (h.as_uint(a[1]) > count) range();
    start = h.as_uint(a[1]);
    size_t end = a.size() == 3 ? h.as_uint(a[2]) : count;
    if (end < start || end > count) range();
    count = end - start;
  }
  // Heap allocation checks the header length and byte budget for each
  // element width. Byte arrays can span the whole available payload.
  std::string array_name;
  if (append || slice) {
    if (h.raw(src)) throw ValueError("E_TYPE", "cannot resize raw view");
    n = h.array_type(src);
  } else {
    auto t = element_type(n);
    if (t == Num::Invalid) throw ValueError("E_TYPE", "unknown array type");
    array_name = std::string(number_names[unsigned(t)]) + "_array";
    n = array_name;
  }
  auto fill = !copy && a.size() == 2 ? a[1] : Value{};
  auto width = n == "array" ? sizeof(Value) : num_bits(element_type(n)) / 8;
  if (count > vm.h.capacity() / width)
    throw ValueError("E_HEAP_LIMIT", "heap limit exceeded");
  vm.prepare_allocation((count + append) * width);
  auto out = n == "array" ? h.filled_array(count + append, {})
                          : h.typed_array(n, count + append, fill);
  if (copy) {
    for (size_t i = 0; i < count; ++i) {
      if (!(i & 4095)) vm.tick();
      auto v = h.at(src, start + i);
      if (n != "array" && h.kind(v) == Kind::F64 && element_type(n) < Num::F32)
        v = convert(h, element_type(n), v);
      h.put(out, i, v);
    }
    if (append) h.put(out, count, a[1]);
  }
  return out;
}
std::uint64_t magnitude(Heap& h, Value v) {
  if (h.kind(v) == Kind::U64) return h.as_uint(v);
  auto x = h.as_int(v);
  return x < 0 ? 0ull - std::uint64_t(x) : std::uint64_t(x);
}
Value number_math(Heap& h, Text n, Args a) {
  if (n == "gcd" || n == "lcm") {
    std::uint64_t acc = n == "lcm";
    for (auto v : a) {
      auto x = magnitude(h, v), g = std::gcd(acc, x);
      if (n == "gcd")
        acc = g;
      else if (x == 0)
        acc = 0;
      else if (__builtin_mul_overflow(acc / g, x, &acc))
        range();
    }
    return acc <= INT64_MAX ? h.integer(acc) : h.uinteger(acc);
  }
  if (n == "isqrt") {
    auto x = h.as_uint(a[0]);
    auto root = std::uint64_t(std::sqrt(double(x)));
    if (root && root > x / root) --root;
    if (root + 1 <= x / (root + 1)) ++root;
    return h.integer(root);
  }
  if (n == "random") {
    // Non-cryptographic. Mix in the PID after a zygote fork.
    thread_local std::uint64_t seed = Clock::now().time_since_epoch().count();
    auto x = (seed += 0x9e3779b97f4a7c15ull) ^ std::uint64_t(getpid());
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    x ^= x >> 31;
    if (a.empty()) return h.real(double(x >> 11) * 0x1p-53);
    auto bound = h.as_uint(a[0]);
    if (!bound || bound > INT64_MAX) range();
    return h.integer(x % bound);
  }
  if (n == "min" || n == "max") {
    bool min = n == "min";
    if (a.empty()) return h.real(min ? INFINITY : -INFINITY);
    auto v = a[0];
    for (auto y : a.subspan(1)) {
      if (h.kind(y) == Kind::F64 && std::isnan(h.as_double(y))) return y;
      if (h.as_bool(binary(h, min ? Op::Lt : Op::Gt, y, v)) ||
          (h.as_double(y) == 0 && h.as_double(v) == 0 &&
           std::signbit(h.as_double(y)) == min))
        v = y;
    }
    return v;
  }
  if (n == "clamp") {
    if (h.as_bool(binary(h, Op::Gt, a[1], a[2]))) range();
    if (h.as_bool(binary(h, Op::Lt, a[0], a[1]))) return a[1];
    if (h.as_bool(binary(h, Op::Gt, a[0], a[2]))) return a[2];
    return a[0];
  }
  if (n == "hypot" && a.empty()) return h.real(0);
  auto first = a[0];
  auto type = h.numtype(first);
  bool narrow = false;
  for (auto v : a) {
    auto t = h.numtype(v);
    if (t == Num::F64) {
      narrow = false;
      break;
    }
    if (t == Num::F32) narrow = true;
  }
  auto real = [&](double x) { return narrow ? h.real32(float(x)) : h.real(x); };
  auto x = h.as_double(first), y = a.size() > 1 ? h.as_double(a[1]) : 0.;
  if (n == "signbit") return h.boolean(std::signbit(x));
  if (n == "isnan") return h.boolean(std::isnan(x));
  if (n == "isfinite") return h.boolean(std::isfinite(x));
  if (n == "isinf") return h.boolean(std::isinf(x));
  if (n == "fround") return h.real32(float(x));
  if (n == "abs" && type < Num::F32)
    return x < 0 ? numeric_neg(h, first) : first;
  if (n == "abs" || n == "fabs") return real(std::fabs(x));
  if (n == "sign") {
    if (std::isnan(x) || x == 0) return first;
    return type < Num::F32 ? h.fixed(type, x > 0 ? 1 : std::uint64_t(-1))
                           : real(std::copysign(1., x));
  }
  if (n == "ceil" || n == "floor" || n == "round" || n == "trunc") {
    if (type < Num::F32) return first;
    if (n == "ceil") return real(std::ceil(x));
    if (n == "floor") return real(std::floor(x));
    if (n == "trunc") return real(std::trunc(x));
    auto bottom = std::floor(x);
    return real(std::copysign(x - bottom >= .5 ? bottom + 1 : bottom, x));
  }
  if (n == "isclose") {
    auto rel = a.size() >= 3 ? h.as_double(a[2]) : 1e-9,
         abs = a.size() >= 4 ? h.as_double(a[3]) : 0.;
    if (rel < 0 || abs < 0) range();
    return h.boolean(
        x == y ||
        (std::isfinite(x) && std::isfinite(y) &&
         std::abs(x - y) <=
             std::max(abs, rel * std::max(std::abs(x), std::abs(y)))));
  }
  if (n == "imul" || n == "clz32") {
    auto low = [&](Value v) {
      auto k = h.kind(v);
      if (k == Kind::U64) return std::uint32_t(h.as_uint(v));
      if (k == Kind::Int || k == Kind::I64) return std::uint32_t(h.as_int(v));
      auto d = h.as_double(v);
      if (!std::isfinite(d)) return std::uint32_t(0);
      return std::uint32_t(std::int64_t(std::fmod(std::trunc(d), 0x1p32)));
    };
    auto bits = low(a[0]);
    if (n == "clz32") return h.integer(std::countl_zero(bits));
    return h.integer(std::int32_t(bits * low(a[1])));
  }
  if (n == "frexp" || n == "modf") {
    auto pair = h.filled_array(2, {});
    int expo = 0;
    double whole = 0;
    double part = n == "frexp" ? std::frexp(x, &expo) : std::modf(x, &whole);
    h.put(pair, 0, real(part));
    h.put(pair, 1, n == "frexp" ? h.integer(expo) : real(whole));
    return pair;
  }
  if (n == "hypot") {
    double value = 0;
    for (auto v : a) {
      auto z = h.as_double(v);
      if (std::isinf(z)) return real(INFINITY);
      value = std::hypot(value, z);
    }
    return real(value);
  }
  if (n == "ldexp" || n == "scalbn") {
    auto e = h.as_int(a[1]);
    if (e < INT32_MIN || e > INT32_MAX) range();
    return real(std::ldexp(x, int(e)));
  }
  if (n == "nextafter")
    return real(narrow ? std::nextafter(float(x), float(y))
                       : std::nextafter(x, y));
  if (n == "degrees" || n == "deg") return real(x * 180 / std::numbers::pi);
  if (n == "radians" || n == "rad") return real(x * std::numbers::pi / 180);
  if (n == "log")
    return real(a.size() == 1 ? std::log(x) : std::log(x) / std::log(y));
  if (n == "fma")
    return real(narrow ? std::fma(float(x), float(y), float(h.as_double(a[2])))
                       : std::fma(x, y, h.as_double(a[2])));
  if (n == "atan2") return real(std::atan2(x, y));
  if (n == "pow") return real(std::pow(x, y));
  if (n == "fmod") return real(std::fmod(x, y));
  if (n == "copysign") return real(std::copysign(x, y));
  if (n == "remainder") return real(std::remainder(x, y));
  if (n == "gamma") return real(std::tgamma(x));
#define SJ_UNARY(fn) \
  if (n == #fn) return real(std::fn(x))
  SJ_UNARY(sin);
  SJ_UNARY(cos);
  SJ_UNARY(tan);
  SJ_UNARY(asin);
  SJ_UNARY(acos);
  SJ_UNARY(atan);
  SJ_UNARY(sinh);
  SJ_UNARY(cosh);
  SJ_UNARY(tanh);
  SJ_UNARY(asinh);
  SJ_UNARY(acosh);
  SJ_UNARY(atanh);
  if (n == "sqrt") return real(std::sqrt(x));
  if (n == "cbrt") {
    auto root = std::cbrt(x);
    // Correct one rounding error in libm at exact integer cubes.
    if (std::abs(x) <= 0x1p53) {
      auto nearest = std::round(root);
      if (nearest * nearest * nearest == x) return real(nearest);
    }
    return real(root);
  }
  SJ_UNARY(log2);
  SJ_UNARY(log1p);
  SJ_UNARY(log10);
  SJ_UNARY(exp);
  SJ_UNARY(exp2);
  SJ_UNARY(expm1);
  SJ_UNARY(erf);
  SJ_UNARY(erfc);
  SJ_UNARY(lgamma);
#undef SJ_UNARY
  throw ValueError("E_NAME", "unknown math operation");
}
}  // namespace
std::span<const NumericSpec> numeric_specs() { return table; }
bool validate_numeric(Text n, int count) {
  if (n.empty()) return false;
  if (auto i = n.find('<'); i != Text::npos) {
    if (!n.ends_with('>') || i + 2 >= n.size() ||
        num_type(n.substr(i + 1, n.size() - i - 2)) == Num::Invalid)
      return false;
    n = n.substr(0, i);
    if (n != "raw_alloc" && n != "raw_null" && n != "raw_ptr_from_address" &&
        n != "raw_slice_from_address")
      return false;
  }
  auto it =
      std::lower_bound(table.begin(), table.end(), n,
                       [](auto& spec, Text name) { return spec.name < name; });
  return it != table.end() && it->name == n &&
         (count == -1 || (count >= it->min && count <= it->max));
}
Value numeric_builtin(Runtime& vm, Text n, Args a) {
  auto& h = vm.h;
  if (n.starts_with("raw_")) return raw(h, n, a);
  if (auto t = num_type(n); t != Num::Invalid) return convert(h, t, a[0]);
  if (n.ends_with("_array") || n == "seq_slice" || n == "append")
    return sequence(vm, n, a);
  if (n == "char_code") {
    auto text = h.as_string(a[0]);
    auto i = h.as_uint(a[1]);
    if (i >= text.size()) range();
    return h.integer(static_cast<unsigned char>(text[i]));
  }
  if (n == "str_find") {
    auto p = h.as_string(a[0]).find(h.as_string(a[1]),
                                    a.size() == 3 ? h.as_uint(a[2]) : 0);
    return h.integer(p == Text::npos ? -1 : std::int64_t(p));
  }
  return number_math(h, n, a);
}
bool numeric_check(Heap& h, Value v, Text label) {
  if (h.kind(v) == Kind::Array) {
    if (label == "array") return true;
    if (h.raw(v) && label.starts_with("raw_")) {
      auto i = label.find('<');
      auto base = label.substr(0, i);
      // An owning slice or bounded pointer may be used as a checked
      // view of its remaining elements. Never reinterpret element bits.
      if (base != "raw_slice" && base != "raw_ptr") return false;
      if (base == "raw_ptr" && h.array_type(v) != "raw_ptr") return false;
      return i == Text::npos ||
             (label.ends_with('>') &&
              num_type(label.substr(i + 1, label.size() - i - 2)) ==
                  h.raw_element(v));
    }
    if (label.ends_with("_array"))
      return element_type(label) == element_type(h.array_type(v)) &&
             element_type(label) != Num::Invalid;
    return false;
  }
  auto k = h.kind(v);
  if (k < Kind::Int || k > Kind::Number) return false;
  if (label == "number") return true;
  auto t = num_type(label);
  if (t == Num::Invalid) return false;
  if (t == Num::F32 || t == Num::F64) return true;
  if (k >= Kind::F64) return false;
  if (t == Num::Int) return k != Kind::U64 || h.as_uint(v) <= INT64_MAX;
  unsigned bits = num_bits(t);
  bool u = is_unsigned(t);
  if (k == Kind::U64)
    return h.as_uint(v) <= (UINT64_MAX >> (64 - bits + unsigned(!u)));
  auto n = h.as_int(v);
  if (u) return n >= 0 && std::uint64_t(n) <= (UINT64_MAX >> (64 - bits));
  if (bits == 64) return true;
  return n >= -(1ll << (bits - 1)) && n < (1ll << (bits - 1));
}
Value numeric_literal(Heap& h, const Ins& i, Text s) {
  auto type = Num(i.b);
  auto read = [&](auto& value) {
    auto r = number_io::from_chars(s.data(), s.data() + s.size(), value);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size()) range();
  };
  if (i.op == Op::Float) {
    if (type == Num::F32) {
      float f = 0;
      read(f);
      return h.real32(f);
    }
    double d = 0;
    read(d);
    return h.real(d);
  }
  if (is_unsigned(type)) {
    std::uint64_t u = 0;
    read(u);
    return h.fixed(type, u);
  }
  std::int64_t n = 0;
  read(n);
  return h.fixed(type, n);
}
}  // namespace sj
