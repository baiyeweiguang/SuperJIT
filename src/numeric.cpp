#include <charconv>
#include <climits>
#include <cmath>
#include <limits>

#include "numbers.hpp"
namespace sj {
using std::string;
bool truth(const Heap& h, Value x) {
  if (x.small()) return true;
  return x != Value{} && x != h.boolean(false);
}
static bool numeric(Kind k) { return k >= Kind::Int && k <= Kind::Number; }
static bool fp(Kind k) { return k == Kind::F64 || k == Kind::Number; }
static bool integral(Kind k) { return k >= Kind::Int && k <= Kind::U64; }
string type_name(Heap& h, Value v) {
  auto k = h.kind(v);
  if (k >= Kind::Int && k <= Kind::F64)
    return string(number_names[unsigned(h.numtype(v))]);
  if (k == Kind::Opaque) {
    switch (h.opaque_kind(v)) {
      case 1:
        return "function";
      case 2:
        return "object";
      case 10000:
        return "missing";
      case 10001:
        return "regex";
      case 10002:
        return "process";
      case 20000:
        return "coroutine";
      case 20001:
        return "int";
      case 20002:
        return "atomic";
      case 20003:
        return "mutex";
      case 20004:
        return "cond";
      case 20005:
        return "socket";
      default:
        return "handle";
    }
  }
  constexpr const char* types[] = {"nil",   "bool",  "int",    "i64",
                                   "u64",   "f64",   "number", "string",
                                   "array", "object"};
  return types[int(k)];
}
static void display(Heap& h, Value v, string& s, int depth, bool summary) {
  if (depth > 64 || s.size() > 512 * 1024)
    throw ValueError("E_OUTPUT_LIMIT", "cyclic or excessive print value");
  Kind k = h.kind(v);
  if (k == Kind::Opaque) {
    if (h.opaque_kind(v) == 10001)
      s += h.as_string(h.payload(v));
    else
      s += "<" + type_name(h, v) + ">";
  } else if (k == Kind::F64 && !std::isfinite(h.as_double(v))) {
    auto x = h.as_double(v);
    s += std::isnan(x) ? "nan" : x < 0 ? "-inf" : "inf";
  } else if (k == Kind::Null)
    s += "nil";
  else if (k == Kind::String && !depth)
    s += h.as_string(v);
  else if (k == Kind::Array || k == Kind::Object) {
    size_t n = h.size(v);
    if (summary) {
      s += "<" +
           (k == Kind::Array ? string(h.array_type(v)) : type_name(h, v)) +
           ":" + std::to_string(n) + ">";
      return;
    }
    s += k == Kind::Array ? '[' : '{';
    for (size_t j = 0; j < n; ++j) {
      if (j) s += ", ";
      if (k == Kind::Object) {
        s += h.as_string(h.key_at(v, j));
        s += ": ";
        display(h, h.value_at(v, j), s, depth + 1, false);
      } else
        display(h, h.at(v, j), s, depth + 1, false);
    }
    s += k == Kind::Array ? ']' : '}';
  } else
    s += json_stringify(h, v);
}
string format(Heap& h, Value v, bool summary) {
  string out;
  display(h, v, out, 0, summary);
  return out;
}
template <class T>
static Value cmp(Heap& h, Op op, T x, T y) {
  switch (op) {
    case Op::Eq:
      return h.boolean(x == y);
    case Op::Ne:
      return h.boolean(x != y);
    case Op::Gt:
      return h.boolean(x > y);
    case Op::Lt:
      return h.boolean(x < y);
    case Op::Ge:
      return h.boolean(x >= y);
    case Op::Le:
      return h.boolean(x <= y);
    default:
      throw ValueError("E_TYPE", "expected numeric operands");
  }
}
template <class T>
static Value arithmetic(Heap& h, Op op, T a, T b, Num type = Num::Int) {
  T r = 0;
  bool overflow = false;
  switch (op) {
    case Op::Add:
      overflow = __builtin_add_overflow(a, b, &r);
      break;
    case Op::Sub:
      overflow = __builtin_sub_overflow(a, b, &r);
      break;
    case Op::Mul:
      overflow = __builtin_mul_overflow(a, b, &r);
      break;
    case Op::Div:
    case Op::Mod:
      if (!b) throw ValueError("E_DIV_ZERO", "integer division by zero");
      if constexpr (std::is_signed_v<T>) {
        if (a == std::numeric_limits<T>::min() && b == -1) {
          overflow = op == Op::Div;
          break;
        }
      }
      r = op == Op::Div ? a / b : a % b;
      break;
    case Op::BitAnd:
      r = a & b;
      break;
    case Op::BitOr:
      r = a | b;
      break;
    case Op::BitXor:
      r = a ^ b;
      break;
    case Op::Shl:
    case Op::Shr:
      if (uint64_t(b) >= 64) throw ValueError("E_RANGE", "invalid shift count");
      r = op == Op::Shl ? T(uint64_t(a) << b) : a >> b;
      break;
    default:
      return cmp(h, op, a, b);
  }
  if (overflow) throw ValueError("E_OVERFLOW", "integer arithmetic overflow");
  if (type == Num::Int) return h.integer(r);
  return h.fixed(type, std::uint64_t(r));
}
static Num promotion(Num x, Num y) {
  if (x == y) return x;
  if (x >= Num::F32 || y >= Num::F32)
    return x == Num::F64 || y == Num::F64 ? Num::F64 : Num::F32;
  if (x == Num::U64 || y == Num::U64) return Num::U64;
  if (num_bits(x) < num_bits(y)) std::swap(x, y);
  if (is_unsigned(x) == is_unsigned(y)) {
    if ((x == Num::Int && y == Num::I32) || (x == Num::I32 && y == Num::Int))
      return Num::I32;
    return x;
  }
  if (!is_unsigned(x) && num_bits(x) > num_bits(y)) return x;
  if (num_bits(x) == 8) return Num::I16;
  if (num_bits(x) == 16) return Num::Int;
  return Num::I64;
}
Value numeric_neg(Heap& h, Value x) {
  Num t = h.numtype(x);
  if (t == Num::Invalid) throw ValueError("E_TYPE", "expected numeric operand");
  if (t == Num::F32) return h.real32(-float(h.as_double(x)));
  if (t == Num::F64) return h.real(-h.as_double(x));
  if (is_unsigned(t)) {
    auto u = h.as_uint(x);
    if (u > (1ull << 63))
      throw ValueError("E_OVERFLOW", "integer negation overflow");
    t = t == Num::U8 ? Num::I16 : t == Num::U16 ? Num::Int : Num::I64;
    return h.fixed(t, 0ull - u);
  }
  return arithmetic<std::int64_t>(h, Op::Sub, 0, h.as_int(x), t);
}
Value binary(Heap& h, Op op, Value x, Value y) {
  if (x.small() && y.small())
    return arithmetic<int64_t>(h, op, x.small_int(), y.small_int());
  // Two full-width IEEE values need no promotion, number-text parsing
  // or integer precision guards. Keep f32 and mixed values on the slow path.
  double dx, dy;
  if (h.read_real(x, dx) && h.read_real(y, dy)) {
    switch (op) {
      case Op::Add:
        return h.real(dx + dy);
      case Op::Sub:
        return h.real(dx - dy);
      case Op::Mul:
        return h.real(dx * dy);
      case Op::Div:
        return h.real(dx / dy);
      case Op::Mod:
        return h.real(std::fmod(dx, dy));
      default:
        return cmp(h, op, dx, dy);
    }
  }
  auto a = h.kind(x), b = h.kind(y);
  if (a == Kind::String && b == Kind::String) {
    if (op == Op::Add)
      return h.string(string(h.as_string(x)) + string(h.as_string(y)));
    return cmp(h, op, h.as_string(x), h.as_string(y));
  }
  if (a == Kind::Array && h.raw(x)) {
    if (b == Kind::Array && h.raw(y) && (op == Op::Eq || op == Op::Ne))
      return h.boolean((h.raw_address(x) == h.raw_address(y)) ==
                       (op == Op::Eq));
    if (op == Op::Add || op == Op::Sub) {
      auto delta = h.as_int(y);
      if (op == Op::Sub && delta == INT64_MIN)
        throw ValueError("E_BOUNDS", "pointer offset too large");
      return h.raw_view(x, op == Op::Sub ? -delta : delta);
    }
  }
  if (!numeric(a) || !numeric(b)) {
    if (op == Op::Eq || op == Op::Ne)
      return h.boolean((x == y) == (op == Op::Eq));
    throw ValueError("E_TYPE", "expected numeric operands");
  }
  auto lhs = h.numtype(x), rhs = h.numtype(y);
  if (op >= Op::Add && op <= Op::Mod && mixed_u64(lhs, rhs))
    throw ValueError("E_TYPE", mixed_message);
  auto dest = promotion(lhs, rhs);
  if (fp(a) || fp(b)) {
    auto real = [&](double d) {
      return dest == Num::F32 ? h.real32(float(d)) : h.real(d);
    };
    auto checked = [&](Value v, Kind k) {
      if (integral(k)) {
        if (k == Kind::U64 ? h.as_uint(v) > 9007199254740992ULL
                           : (h.as_int(v) > 9007199254740992LL ||
                              h.as_int(v) < -9007199254740992LL))
          throw ValueError("E_PRECISION",
                           "explicit f64 conversion required for wide integer");
      }
      if (k == Kind::Number &&
          h.as_string(v).find_first_of(".eE") == Text::npos &&
          h.as_string(v) != "-0")
        throw ValueError("E_PRECISION", "integer exceeds machine range");
      return h.as_double(v);
    };
    double u = checked(x, a), v = checked(y, b);
    switch (op) {
      case Op::Add:
        return real(u + v);
      case Op::Sub:
        return real(u - v);
      case Op::Mul:
        return real(u * v);
      case Op::Div:
        return real(u / v);
      case Op::Mod:
        return real(std::fmod(u, v));
      default:
        return cmp(h, op, u, v);
    }
  }
  if (a == Kind::U64 || b == Kind::U64) {
    if (op >= Op::Eq && op <= Op::Ge) {
      if (a != Kind::U64 && h.as_int(x) < 0) return cmp(h, op, -1, 0);
      if (b != Kind::U64 && h.as_int(y) < 0) return cmp(h, op, 0, -1);
    }
    if (is_unsigned(dest))
      return arithmetic(h, op, h.as_uint(x), h.as_uint(y), dest);
  }
  return arithmetic(h, op, h.as_int(x), h.as_int(y), dest);
}
}  // namespace sj
