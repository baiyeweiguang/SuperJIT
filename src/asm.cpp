#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>

#include "extras.hpp"

namespace sj {
using std::string;
namespace {
[[noreturn]] void bad_asm() {
  throw ValueError("E_ASM", "invalid register-only ARM64 instruction");
}
using U = uint64_t;
using S = int64_t;
U immediate(Text arg) {
  if (!arg.starts_with('#')) bad_asm();
  arg.remove_prefix(1);
  bool minus = arg.starts_with('-');
  if (minus) arg.remove_prefix(1);
  int base = arg.starts_with("0x") ? 16 : 10;
  if (base == 16) arg.remove_prefix(2);
  U x = 0;
  auto parsed = std::from_chars(arg.begin(), arg.end(), x, base);
  if (parsed.ec != std::errc{} || parsed.ptr != arg.end()) bad_asm();
  return minus ? 0 - x : x;
}
}  // namespace
// A bounded register machine, with no instruction that can touch native memory,
// jump, or enter the operating system. The same semantics apply on both ISAs.
Value arm_eval(Heap& h, Args args) {
  Text source = h.as_string(args[0]);
  if (source.size() > 8192) bad_asm();
  std::array<U, 16> regs{};
  size_t count = 0;
  for (size_t i = 1; i < args.size(); ++i)
    regs[i - 1] = h.kind(args[i]) == Kind::U64 ? h.as_uint(args[i])
                                               : U(h.as_int(args[i]));
  U left = 0, right = 0;
  auto reg = [&](Text x) -> U& {
    if (!x.starts_with('x')) bad_asm();
    unsigned i = 0;
    auto p = std::from_chars(x.begin() + 1, x.end(), i);
    if (p.ec != std::errc{} || p.ptr != x.end() || i >= regs.size()) bad_asm();
    return regs[i];
  };
  auto read = [&](Text x) {
    return x.starts_with('#') ? immediate(x) : x == "xzr" ? U(0) : reg(x);
  };
  auto cond = [&](Text x) -> bool {
    if (x == "eq") return left == right;
    if (x == "ne") return left != right;
    if (x == "gt") return S(left) > S(right);
    if (x == "ge") return S(left) >= S(right);
    if (x == "lt") return S(left) < S(right);
    if (x == "le") return S(left) <= S(right);
    if (x == "hi") return left > right;
    if (x == "lo") return left < right;
    if (x == "hs") return left >= right;
    if (x == "ls") return left <= right;
    bad_asm();
  };
  while (!source.empty()) {
    size_t end = source.find_first_of(";\n");
    auto line = source.substr(0, end);
    source.remove_prefix(end == Text::npos ? source.size() : end + 1);
    line = line.substr(0, line.find("//"));
    std::array<Text, 5> words{};
    size_t n = 0;
    while (!line.empty()) {
      auto j = line.find_first_not_of(" \t,\r");
      if (j == Text::npos) break;
      line.remove_prefix(j);
      auto k = line.find_first_of(" \t,\r");
      if (n == words.size()) bad_asm();
      words[n++] = line.substr(0, k);
      line.remove_prefix(words[n - 1].size());
    }
    if (!n) continue;
    if (++count > 128) bad_asm();
    auto [op, d, x, y, z] = words;
    if (op == "nop" && n == 1) continue;
    if (op == "cmp" && n == 3) {
      left = read(d);
      right = read(x);
      continue;
    }
    U& dst = reg(d);
    if (op == "cset" && n == 3) {
      dst = cond(x);
      continue;
    }
    U a = read(x);
    if (n == 3) {
      if (op == "mov")
        dst = a;
      else if (op == "neg")
        dst = 0 - a;
      else if (op == "clz")
        dst = std::countl_zero(a);
      else if (op == "rbit") {
        U r = 0;
        for (unsigned i = 0; i < 64; i++) {
          r = r * 2 + (a & 1);
          a >>= 1;
        }
        dst = r;
      } else
        bad_asm();
      continue;
    }
    U b = read(y);
    if (op == "csel" && n == 5) {
      dst = cond(z) ? a : b;
      continue;
    }
    if (n != 4) bad_asm();
    if (op == "add")
      dst = a + b;
    else if (op == "sub")
      dst = a - b;
    else if (op == "mul")
      dst = a * b;
    else if (op == "udiv")
      dst = b ? a / b : 0;
    else if (op == "sdiv")
      dst =
          !b ? 0 : (a == (U(1) << 63) && b == UINT64_MAX ? a : U(S(a) / S(b)));
    else if (op == "and")
      dst = a & b;
    else if (op == "orr")
      dst = a | b;
    else if (op == "eor")
      dst = a ^ b;
    else if (op == "lsl")
      dst = a << (b & 63);
    else if (op == "lsr")
      dst = a >> (b & 63);
    else if (op == "asr")
      dst = S(a) >> (b & 63);
    else
      bad_asm();
  }
  if (!count) bad_asm();
  return h.typed_integer("i64", S(regs[0]));
}
}  // namespace sj
