#include "heap.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <type_traits>

#include "parse_number.hpp"

namespace sj {
namespace {

using Word = std::uint32_t;
using Text = std::string_view;
constexpr Word mark_bit = 1u << 31;
constexpr unsigned tag_shift = 27;
constexpr Word length_mask = (1u << tag_shift) - 1;
constexpr Word slots_tag = 10, buffer_tag = 11, record_tag = 12, raw_tag = 13,
               opaque_tag = 14, decimal_tag = 15;
// Low bits 01/11 are signed immediates, 10 extends the positive range.
// The two boolean handles are above the supported heap address space.
constexpr Word false_bits = 0x80000000u, true_bits = 0x80000004u;
constexpr Word record_fields(Word h) { return h & 31u; }
constexpr Word layout_index(Word h) { return (h & length_mask) >> 5; }
constexpr Word Byte = Word(Num::Invalid);
constexpr Text array_names[] = {"int_array", "u64_array", "i8_array",
                                "u8_array",  "i16_array", "u16_array",
                                "i32_array", "u32_array", "i64_array",
                                "f32_array", "f64_array", "byte_array"};
constexpr Word stride(Word element) {
  return element == Byte ? 1 : num_bits(Num(element)) / 8;
}
// One range of the otherwise unavailable upper heap addresses is reserved
// for typed integers. Their 24-bit payload carries a signed or unsigned value.
constexpr bool compact_num(Value v) {
  return !(v.bits & 3) && v.bits >= 0x84000000u && v.bits < 0xa4000000u;
}
// 16 immutable prefixes per heap share the upper 40 bits of clustered
// fixed-width integers and the high byte of adjacent float32 values. A miss
// when the table is full falls back to an ordinary numeric box.
constexpr Word prefix_base = 0xb0000000u;
constexpr bool prefixed(Value v) {
  return !(v.bits & 3) && v.bits >= prefix_base && v.bits < 0xf0000000u;
}
constexpr Word prefix_index(Value v) { return (v.bits - prefix_base) >> 26; }
constexpr Num inline_type(Value v) { return Num((v.bits >> 26) & 31u); }
constexpr bool compact_box(Word type) {
  return type && type <= Word(Num::F32) && num_bits(Num(type)) <= 32;
}
constexpr unsigned max_depth = 256;
constexpr Word tag(Word header) { return (header & ~mark_bit) >> tag_shift; }
constexpr Word length(Word header) { return header & length_mask; }
constexpr Word header(Kind k, Word n = 0) { return (Word(k) << tag_shift) | n; }
constexpr Word byte_words(Word n) { return (n + 3) / 4; }
constexpr bool reference(Value v) {
  return v.bits && !(v.bits & 3) && v.bits != false_bits &&
         v.bits != true_bits && !compact_num(v) && !prefixed(v);
}
constexpr Word index_of(Value v) { return (v.bits >> 2) - 1; }
constexpr Value ref(Word i) { return {(i + 1) << 2}; }

[[noreturn]] void limit() {
  throw ValueError("E_HEAP_LIMIT", "heap limit exceeded");
}
[[noreturn]] void range() {
  throw ValueError("E_RANGE", "number out of range or not integral");
}
[[noreturn]] void bounds() {
  throw ValueError("E_BOUNDS", "index out of bounds");
}
[[noreturn]] void invalid() {
  throw ValueError("E_VALUE", "invalid heap reference");
}
[[noreturn]] void type() {
  throw ValueError("E_TYPE", "unexpected value type");
}
[[noreturn]] void depth_error() {
  throw ValueError("E_JSON_DEPTH", "JSON exceeds 256 levels");
}
[[noreturn]] void json_error(Text reason, std::size_t offset) {
  throw ValueError("E_JSON",
                   std::string(reason) + " at byte " + std::to_string(offset));
}

bool digit(char c) { return c >= '0' && c <= '9'; }

// Validate one JSON number without converting it through a floating point type.
std::size_t number_end(Text s, std::size_t pos) {
  auto take = [&](char c) {
    if (pos == s.size() || s[pos] != c) return false;
    ++pos;
    return true;
  };
  auto digits = [&] {
    if (pos == s.size() || !digit(s[pos])) json_error("expected digit", pos);
    do ++pos;
    while (pos < s.size() && digit(s[pos]));
  };
  take('-');
  if (!take('0')) digits();
  if (take('.')) digits();
  if (take('e') || take('E')) {
    if (!take('-')) take('+');
    digits();
  }
  return pos;
}

// Exact integer conversion of a validated decimal token. In particular, a
// rounded double cannot turn 9007199254740992.1 into an integer by accident.
std::uint64_t magnitude(Text token) {
  if (token.front() == '-') token.remove_prefix(1);
  auto e = token.find_first_of("eE");
  auto mantissa = token.substr(0, e);
  auto dot = mantissa.find('.');
  std::int64_t shift =
      dot == Text::npos ? 0 : -std::int64_t(mantissa.size() - dot - 1);
  if (e != Text::npos) {
    auto exp = token.substr(e + 1);
    bool negative = exp.front() == '-';
    if (negative || exp.front() == '+') exp.remove_prefix(1);
    std::int64_t power = 0;
    for (char c : exp) {
      power = power * 10 + (c - '0');
      if (power > std::int64_t(length_mask) + 20) break;
    }
    shift += negative ? -power : power;
  }
  std::uint64_t result = 0;
  auto add = [&](unsigned n) {
    if (result > (UINT64_MAX - n) / 10) range();
    result = result * 10 + n;
  };
  std::int64_t digits = std::int64_t(mantissa.size()) - (dot != Text::npos);
  for (char c : mantissa) {
    if (c == '.') continue;
    if (--digits + shift >= 0)
      add(c - '0');
    else if (c != '0')
      range();
  }
  if (result) {
    if (shift > 19) range();
    while (shift-- > 0) add(0);
  }
  return result;
}

}  // namespace

// Non-moving arena. Plain new[] without value initialization reserves address
// space but only writes the pages reached by allocations. Each header uses
// 1 mark bit, 4 kind bits, and 27 bits of byte count, element count or
// capacity. Free blocks contain their own size and next link. No per-value host
// malloc.
struct Heap::Storage {
  std::unique_ptr<Word[]> words;
  Word cap, end = 0;
  std::size_t live = 0, peak = 0, allocations = 0;
  Word bins = 0;
  struct FieldCache {
    const std::string* symbol = nullptr;
    Word shape = 0;
    Word offset = 0;
  };
  // Keyed only by interned symbols in immutable linked modules. Layout
  // offsets can be reused after collection, so invalidate on every sweep.
  std::array<FieldCache, 16> fields{};

  std::array<std::uint64_t, 16> prefixes{};
  Word prefix_count = 0;
  Value prefix(Num type, std::uint64_t bits) {
    auto key = (bits & ~0xffffffull) | std::uint64_t(type);
    Word slot = 0;
    while (slot < prefix_count && prefixes[slot] != key) ++slot;
    if (slot == prefix_count) {
      if (prefix_count == prefixes.size()) return {};
      prefixes[prefix_count++] = key;
    }
    return {prefix_base + (slot << 26) + ((Word(bits) & 0xffffffu) << 2)};
  }
  Num prefix_type(Value v) const {
    auto slot = prefix_index(v);
    if (slot >= prefix_count) invalid();
    return Num(prefixes[slot] & 255);
  }

  // Address tokens contain a region id and byte offset, never host pointers.
  struct Region {
    std::unique_ptr<std::byte[]> data;
    const Word count, element;
    std::mutex lock;
    Region(Word count, Word type)
        : data(std::make_unique<std::byte[]>(count * stride(type))),
          count(count),
          element(type) {}
  };
  struct Access {
    std::shared_ptr<Region> region;
    bool owner;
  };
  std::map<Word, Access> regions;
  Word reserved = 0;
  Value pinned{};
  Word pinned_region = 0;
  Word room() const { return cap - reserved; }
  void check_unpinned(Word id) const {
    if (id && id == pinned_region)
      throw ValueError("E_RAW", "region already borrowed by this heap");
  }
  Region& region(Word id) const {
    check_unpinned(id);
    auto it = regions.find(id);
    if (it == regions.end())
      throw ValueError("E_RAW", "null, unknown or released region");
    return *it->second.region;
  }
  template <class F>
  auto with_raw(Word i, std::size_t index, F use) const {
    auto& r = region(words[i + 1]);
    std::lock_guard guard(r.lock);
    if (!r.data) throw ValueError("E_RAW", "released region");
    auto offset = std::int32_t(words[i + 2]);
    bool ptr = words[i] & 256;
    if (!ptr && index >= words[i + 3]) bounds();
    std::int64_t pos;
    if (__builtin_add_overflow(std::int64_t(index), std::int64_t(offset),
                               &pos) ||
        pos < 0 || pos >= r.count)
      bounds();
    return use(r.element, r.data.get() + pos * stride(r.element));
  }
  Value raw_desc(Word id, Word element, std::int32_t start, Word count,
                 bool ptr) {
    Word i = claim(4);
    words[i] = (raw_tag << tag_shift) | element | (ptr ? 256u : 0u);
    words[i + 1] = id;
    words[i + 2] = Word(start);
    words[i + 3] = count;
    return ref(i);
  }

  // Weak handles, cleared on every sweep. Collisions only cost a cache miss.
  std::array<Word, 32> layouts{};
  const void* last_descriptor = nullptr;
  Word last_shape = 0;
  std::array<Word, 27> free_heads{};  // word index + 1, zero means empty

  explicit Storage(std::size_t bytes)
      : cap(Word(std::min<std::size_t>(bytes / 4, INT32_MAX >> 2))) {
    words.reset(new (std::nothrow) Word[cap]);
    if (!words) limit();
  }

  Word checked(Value v) const {
    Word i = index_of(v);
    if (!reference(v) || i >= end) invalid();
    Word t = tag(words[i]);
    if (t != decimal_tag && t != opaque_tag && t != raw_tag &&
        t != buffer_tag && t != record_tag &&
        (t < Word(Kind::I64) || t > Word(Kind::Object)))
      invalid();
    return i;
  }

  Word require(Value v, Kind k) const {
    if (!reference(v)) type();
    Word i = checked(v);
    if (tag(words[i]) != Word(k) &&
        !(k == Kind::Object && tag(words[i]) == record_tag))
      type();
    return i;
  }

  Word array_index(Value v) const {
    if (!reference(v)) type();
    Word i = checked(v);
    if (tag(words[i]) != Word(Kind::Array) && tag(words[i]) != buffer_tag &&
        tag(words[i]) != raw_tag)
      type();
    return i;
  }

  Word width(Word i) const {
    Word h = words[i];
    switch (tag(h)) {
      case 0:
        return length(h);
      case Word(Kind::Array):
      case Word(Kind::Object):
        return 2;
      case Word(Kind::String):
      case Word(Kind::Number):
        return 1 + byte_words(length(h));
      case decimal_tag:
      case opaque_tag:
        return 2;
      case raw_tag:
        return 4;
      case Word(Kind::I64):
      case Word(Kind::U64):
      case Word(Kind::F64):
        return compact_box(length(h)) ? 2 : 3;
      case record_tag:
        return 1 + record_fields(h);
      case slots_tag:
        return 1 + length(h);
      case buffer_tag:
        return 2 + byte_words(length(h) * stride(words[i + 1]));
      default:
        return 3;
    }
  }

  void free_range(Word i, Word n) {
    if (i + n == end) {
      end = i;
      return;
    }
    while (n) {
      Word block = std::min(n, length_mask);
      words[i] = block;
      if (block >= 2) {
        auto bin = std::bit_width(block) - 1;
        bins |= 1u << bin;
        auto& head = free_heads[bin];
        words[i + 1] = head;
        head = i + 1;
      }
      i += block;
      n -= block;
    }
  }

  void release(Word i) {
    Word n = width(i);
    live -= n;
    free_range(i, n);
  }

  void charge(Word n) {
    live += n;
    peak = std::max(peak, live + reserved);
  }

  // One-word gaps cannot hold a free-list link. They coalesce on sweep
  // or serve empty strings when no larger range is available.
  Word claim_up_to(Word& n, Word minimum) {
    Word addr = end;
    if (!n) limit();
    Word candidates = bins & (~Word(0) << (std::bit_width(n) - 1));
    for (; candidates; candidates &= candidates - 1) {
      auto bin = std::countr_zero(candidates);
      auto link = &free_heads[bin];
      while (*link && words[*link - 1] < n) link = &words[*link];
      if (*link) {
        addr = *link - 1;
        *link = words[addr + 1];
        if (!free_heads[bin]) bins &= ~(1u << bin);
        free_range(addr + n, words[addr] - n);
        break;
      }
    }
    if (addr == end && n > room() - end) {
      if (minimum < n) {
        n = minimum;
        return claim_up_to(n, minimum);
      }
      if (n == 1) {
        for (Word i = 0; i < end; i += width(i)) {
          if (words[i] == 1) {
            addr = i;
            break;
          }
        }
      }
      if (addr == end) limit();
    }
    if (addr == end) end += n;
    ++allocations;
    charge(n);
    return addr;
  }

  Word claim(Word n) { return claim_up_to(n, n); }

  template <class T>
  Value box(Kind kind, T data) {
    static_assert(sizeof(T) == 8);
    Word i = claim(3);
    words[i] = header(kind);
    std::memcpy(&words[i + 1], &data, 8);
    return ref(i);
  }

  Value fixed(Num t, std::uint64_t bits) {
    auto signed_x = std::int64_t(bits);
    if (t == Num::Int) return integer(signed_x);
    bool u = is_unsigned(t);
    auto width = num_bits(t);
    if (width == 64) {
      if (t != Num::I64 && t != Num::U64) type();
      if (!u && signed_x >= (1 << 30) && signed_x <= INT32_MAX)
        return integer(signed_x);
    } else if (t >= Num::F32)
      type();
    else if (u ? bits >= (1ull << width)
               : signed_x < -(1ll << (width - 1)) ||
                     signed_x >= (1ll << (width - 1)))
      range();
    if (u ? bits < (1u << 24) : signed_x >= -(1 << 23) && signed_x < (1 << 23))
      return {0x80000000u | (Word(t) << 26) | ((Word(bits) & 0xffffffu) << 2)};
    if (auto v = prefix(t, bits); v.bits) return v;
    if (width == 64) return u ? box(Kind::U64, bits) : box(Kind::I64, signed_x);
    Word i = claim(2);
    words[i] = header(u ? Kind::U64 : Kind::I64, Word(t));
    words[i + 1] = Word(bits);
    return ref(i);
  }
  Value float32(float x) {
    if (auto v = prefix(Num::F32, std::bit_cast<Word>(x)); v.bits) return v;
    Word i = claim(2);
    words[i] = header(Kind::F64, Word(Num::F32));
    words[i + 1] = std::bit_cast<Word>(x);
    return ref(i);
  }
  template <class T>
  T load(Value v) const {
    static_assert(sizeof(T) == 8);
    if (prefixed(v)) {
      auto bits = (prefixes[prefix_index(v)] & ~0xffffffull) |
                  ((v.bits >> 2) & 0xffffffu);
      if constexpr (std::is_floating_point_v<T>)
        return T(std::bit_cast<float>(Word(bits)));
      else
        return T(bits);
    }
    if (compact_num(v)) {
      if constexpr (std::is_signed_v<T>)
        return T(std::int32_t(v.bits << 6) >> 8);
      else
        return T((v.bits >> 2) & 0xffffffu);
    }
    auto i = index_of(v);
    if (compact_box(length(words[i]))) {
      if constexpr (std::is_floating_point_v<T>)
        return T(std::bit_cast<float>(words[i + 1]));
      else if constexpr (std::is_signed_v<T>)
        return T(std::int32_t(words[i + 1]));
      else
        return T(words[i + 1]);
    }
    T data;
    std::memcpy(&data, &words[index_of(v) + 1], 8);
    return data;
  }

  Value text(Kind kind, Text s) {
    if (s.size() > length_mask) limit();
    auto n = Word(s.size());
    Word i = claim(1 + byte_words(n));
    words[i] = header(kind, n);
    if (n) std::memcpy(&words[i + 1], s.data(), n);
    return ref(i);
  }

  // Stable two-word descriptors allow an array to grow through any alias.
  // JSON parsing builds a complete sequence in one allocation, with no slack.
  Value sequence(Kind k, std::span<const Value> values = {}) {
    if (values.size() > length_mask) limit();
    Word n = Word(values.size());
    Word i = claim(2 + (n ? n + 1 : 0));
    words[i] = header(k, k == Kind::Object ? n / 2 : n);
    words[i + 1] = n ? i + 3 : 0;
    if (n) {
      words[i + 2] = (slots_tag << tag_shift) | n;
      for (Word j = 0; j < n; ++j) words[i + 3 + j] = values[j].bits;
    }
    return ref(i);
  }

  Word slot_count(Word i) const {
    return length(words[i]) * (tag(words[i]) == Word(Kind::Object) ? 2 : 1);
  }

  Word* grow(Word i, Word extra) {
    Word used = slot_count(i), old = words[i + 1];
    Word capacity = old ? length(words[old - 1]) : 0;
    if (used + extra > capacity) {
      Word next = std::max(used + extra, std::max(2u, capacity + capacity / 2));
      next = std::min(length_mask, next);
      if (next < used + extra) limit();
      if (old && old + capacity == end &&
          used + extra - capacity <= room() - end) {
        if (next - capacity > room() - end) next = used + extra;
        end += next - capacity;
        charge(next - capacity);
      } else {
        Word size = next + 1;
        Word block = claim_up_to(size, used + extra + 1);
        next = size - 1;
        if (old) {
          std::memcpy(&words[block + 1], &words[old], used * sizeof(Word));
          release(old - 1);
        }
        words[i + 1] = old = block + 1;
      }
      words[old - 1] = (slots_tag << tag_shift) | next;
    }
    ++words[i];
    return &words[old + used];
  }

  std::byte* buffer(Word i, std::size_t pos) const {
    if (pos >= length(words[i])) bounds();
    return reinterpret_cast<std::byte*>(words.get() + i + 2) +
           pos * stride(words[i + 1]);
  }

  // No heap pointers are stored in typed payloads. memcpy handles unaligned
  // 64-bit accesses when a buffer begins on an odd four-byte word.
  template <class F>
  auto read_element(Word element, const std::byte* p, F convert) const {
    auto read = [&]<class T>(T x) {
      std::memcpy(&x, p, sizeof(T));
      return convert(x);
    };
    switch (Num(element)) {
      case Num::I8:
        return read(std::int8_t{});
      case Num::U8:
      case Num::Invalid:
        return read(std::uint8_t{});
      case Num::I16:
        return read(std::int16_t{});
      case Num::U16:
        return read(std::uint16_t{});
      case Num::I32:
      case Num::Int:
        return read(std::int32_t{});
      case Num::U32:
        return read(std::uint32_t{});
      case Num::I64:
        return read(std::int64_t{});
      case Num::U64:
        return read(std::uint64_t{});
      case Num::F32:
        return read(float{});
      case Num::F64:
        return read(double{});
    }
    invalid();
  }
  template <class F>
  auto read_buffer(Word i, std::size_t pos, F convert) const {
    return read_element(words[i + 1], buffer(i, pos), convert);
  }
  Value element_value(Word element, const std::byte* p) {
    return read_element(element, p, [&](auto x) -> Value {
      if constexpr (std::is_same_v<decltype(x), double>)
        return box(Kind::F64, x);
      else if constexpr (std::is_same_v<decltype(x), float>)
        return float32(x);
      else
        return fixed(element == Byte ? Num::U8 : Num(element),
                     std::uint64_t(x));
    });
  }

  // A literal with distinct keys can keep values inline. A layout is a
  // GC-managed block of string handles shared by matching objects.
  Value compact(std::span<const Value> pairs) {
    Word n = Word(pairs.size() / 2);
    if (!n || n > 31) return {};
    Word hash = n;
    for (Word j = 0; j < n; ++j) {
      auto key = pairs[2 * j];
      hash = (hash * 16777619u) ^ (key.bits >> 2);
    }
    auto& cached = layouts[hash % layouts.size()];
    Word layout = cached;
    if (layout && length(words[layout - 1]) != n) layout = 0;
    for (Word j = 0; layout && j < n; ++j)
      if (words[layout + j] != pairs[2 * j].bits) layout = 0;
    if (!layout) {
      if (end >= (length_mask >> 5)) return {};
      // Duplicate literal keys have last-write semantics, including
      // equal strings with different handles. Let normal set handle those.
      for (Word j = 0; j < n; ++j) {
        require(pairs[2 * j], Kind::String);
        Word k = index_of(pairs[2 * j]);
        for (Word t = 0; t < j; ++t) {
          Word other = index_of(pairs[2 * t]);
          if (length(words[k]) == length(words[other]) &&
              !std::memcmp(&words[k + 1], &words[other + 1], length(words[k])))
            return {};
        }
      }
      layout = claim(n + 1) + 1;
      words[layout - 1] = (slots_tag << tag_shift) | n;
      for (Word j = 0; j < n; ++j) words[layout + j] = pairs[2 * j].bits;
      cached = layout;
    }
    Word i = claim(n + 1);
    words[i] = (record_tag << tag_shift) | (layout << 5) | n;
    for (Word j = 0; j < n; ++j) words[i + 1 + j] = pairs[2 * j + 1].bits;
    return ref(i);
  }

  // Add/remove a field by changing the representation in place. The
  // original handle, including any aliases or self-references, stays valid.
  void expand(Word i) {
    if (tag(words[i]) != record_tag) return;
    Word n = record_fields(words[i]), layout = layout_index(words[i]);
    Word slots = claim(2 * n + 1);
    words[slots] = (slots_tag << tag_shift) | (2 * n);
    for (Word j = 0; j < n; ++j) {
      words[slots + 1 + 2 * j] = words[layout + j];
      words[slots + 2 + 2 * j] = words[i + 1 + j];
    }
    words[i] = header(Kind::Object, n);
    words[i + 1] = slots + 1;
    live -= n - 1;
    free_range(i + 2, n - 1);
  }

  Value integer(std::int64_t x) {
    if (x >= -(1 << 30) && x < (1 << 30))
      return Value::immediate(std::int32_t(x));
    if (x >= (1 << 30) && x <= INT32_MAX) return {(Word(x) << 2) | 2u};
    return box(Kind::I64, x);
  }

  Word* find(Word i, Text key) const {
    if (tag(words[i]) == record_tag) {
      Word layout = layout_index(words[i]);
      for (Word j = 0; j < record_fields(words[i]); ++j) {
        Word k = index_of({words[layout + j]});
        if (length(words[k]) == key.size() &&
            (key.empty() ||
             !std::memcmp(&words[k + 1], key.data(), key.size())))
          return &words[i + 1 + j];
      }
      return nullptr;
    }
    Word begin = words[i + 1];
    for (Word pos = begin + slot_count(i); pos > begin; pos -= 2) {
      Word key_index = index_of({words[pos - 2]});
      if (length(words[key_index]) == key.size() &&
          (key.empty() ||
           !std::memcmp(&words[key_index + 1], key.data(), key.size())))
        return &words[pos - 1];
    }
    return nullptr;
  }

  // The parser owns a forest of fresh, acyclic, unshared values until it
  // returns. On a syntax or allocation error destroy just that forest.
  void drop_tree(Value v) noexcept {
    if (!reference(v)) return;
    Word i = index_of(v), t = tag(words[i]);
    if (t == Word(Kind::Array) || t == Word(Kind::Object)) {
      Word start = words[i + 1];
      for (Word p = slot_count(i); p; --p) drop_tree({words[start + p - 1]});
      if (start) release(start - 1);
    }
    release(i);
  }

  void sweep(bool reclaim_unmarked) {
    bins = 0;
    free_heads.fill(0);
    // Layouts are weak. A marked layout also keeps all its keys alive,
    // so its slot and key comparisons remain valid after a full sweep.
    for (auto& layout : layouts)
      if (layout && (!reclaim_unmarked || !(words[layout - 1] & mark_bit)))
        layout = 0;
    fields.fill({});
    last_descriptor = nullptr;
    Word previous_end = 0;
    live = 0;
    for (Word i = 0; i < end;) {
      Word h = words[i], n = width(i);
      if (tag(h) && (!reclaim_unmarked || (h & mark_bit))) {
        free_range(previous_end, i - previous_end);
        live += n;
        words[i] = h & ~mark_bit;
        previous_end = i + n;
      }
      i += n;
    }
    end = previous_end;
  }

  void collect(std::span<const Value> roots) {
    // Traverse one child at a time. Scratch space scales with nesting
    // depth instead of the number of siblings in a row set.
    struct Span {
      Word next, end;
    };
    std::vector<Span> work;
    auto visit = [&](Value v) {
      if (!reference(v)) return;
      Word i = checked(v);
      Word& h = words[i];
      if (h & mark_bit) return;
      h |= mark_bit;
      if ((tag(h) == Word(Kind::Array) || tag(h) == Word(Kind::Object)) &&
          words[i + 1]) {
        words[words[i + 1] - 1] |= mark_bit;
        Word start = words[i + 1];
        work.push_back({start, start + slot_count(i)});
      } else if (tag(h) == decimal_tag) {
        // The owner is a plain string without outgoing references.
        words[words[i + 1] & length_mask] |= mark_bit;
      } else if (tag(h) == opaque_tag) {
        work.push_back({i + 1, i + 2});
      } else if (tag(h) == record_tag) {
        auto layout = layout_index(h), n = record_fields(h);
        if (!(words[layout - 1] & mark_bit)) {
          words[layout - 1] |= mark_bit;
          for (Word j = 0; j < n; ++j)
            words[index_of({words[layout + j]})] |= mark_bit;
        }
        work.push_back({i + 1, i + 1 + n});
      }
    };
    try {
      visit(pinned);
      for (auto v : roots) visit(v);
      while (!work.empty()) {
        auto& span = work.back();
        if (span.next == span.end)
          work.pop_back();
        else
          visit({words[span.next++]});
      }
    } catch (...) {
      sweep(false);
      throw;
    }
    sweep(true);
  }
};

Heap::Heap(std::size_t bytes) : impl(std::make_unique<Storage>(bytes)) {}
Heap::~Heap() = default;
Heap::Heap(Heap&&) noexcept = default;
Heap& Heap::operator=(Heap&&) noexcept = default;
std::size_t Heap::used() const { return (impl->live + impl->reserved) * 4; }
std::size_t Heap::peak() const { return impl->peak * 4; }
std::size_t Heap::allocations() const { return impl->allocations; }
void Heap::collect(std::span<const Value> roots) { impl->collect(roots); }

Kind Heap::kind(Value v) const {
  if (v.small()) return Kind::Int;
  if (!v.bits) return Kind::Null;
  if (v.bits == false_bits || v.bits == true_bits) return Kind::Bool;
  if (v.bits & 2u) return Kind::I64;
  if (compact_num(v))
    return is_unsigned(inline_type(v)) ? Kind::U64 : Kind::I64;
  if (prefixed(v)) {
    auto t = impl->prefix_type(v);
    return t == Num::F32 ? Kind::F64 : is_unsigned(t) ? Kind::U64 : Kind::I64;
  }
  Word t = tag(impl->words[impl->checked(v)]);
  if (t == decimal_tag) return Kind::Number;
  if (t == record_tag) return Kind::Object;
  if (t == raw_tag) return Kind::Array;
  if (t == opaque_tag) return Kind::Opaque;
  return t == buffer_tag ? Kind::Array : Kind(t);
}

std::size_t Heap::capacity() const { return size_t(impl->cap) * 4; }
std::unique_ptr<Heap> Heap::snapshot(std::size_t limit_bytes) const {
  auto copy = std::make_unique<Heap>(limit_bytes);
  auto& s = *impl;
  auto& d = *copy->impl;
  if (d.cap < s.end + s.reserved) limit();
  d.end = s.end;
  d.reserved = s.reserved;
  d.live = s.live;
  d.peak = d.live + d.reserved;
  d.prefixes = s.prefixes;
  d.prefix_count = s.prefix_count;
  d.bins = s.bins;
  d.layouts = s.layouts;
  d.free_heads = s.free_heads;
  std::memcpy(d.words.get(), s.words.get(), size_t(s.end) * 4);
  for (auto& [id, a] : s.regions)
    d.regions.emplace(id, Storage::Access{a.region, false});
  return copy;
}
Value Heap::opaque(Word id, Value payload) {
  if (!id || id > length_mask) range();
  Word i = impl->claim(2);
  impl->words[i] = (opaque_tag << tag_shift) | id;
  impl->words[i + 1] = payload.bits;
  return ref(i);
}
Word Heap::opaque_kind(Value v) const {
  if (!reference(v)) return 0;
  Word h = impl->words[impl->checked(v)];
  return tag(h) == opaque_tag ? length(h) : 0;
}
Value Heap::payload(Value v) const {
  if (!opaque_kind(v)) type();
  return {impl->words[index_of(v) + 1]};
}
Value Heap::typed_integer(Text name, std::int64_t x) {
  return fixed(num_type(name), std::uint64_t(x));
}
Value Heap::fixed(Num t, std::uint64_t bits) { return impl->fixed(t, bits); }
Value Heap::real32(float x) { return impl->float32(x); }
Num Heap::numtype(Value v) const {
  if (compact_num(v)) return inline_type(v);
  if (prefixed(v)) return impl->prefix_type(v);
  auto k = kind(v);
  if (k == Kind::Int) return Num::Int;
  if (k == Kind::Number) return Num::F64;
  if (k != Kind::F64 && k != Kind::I64 && k != Kind::U64) return Num::Invalid;
  if (v.bits & 2u) return Num::I64;
  auto t = length(impl->words[index_of(v)]);
  return t                ? Num(t)
         : k == Kind::I64 ? Num::I64
         : k == Kind::U64 ? Num::U64
                          : Num::F64;
}
Value Heap::integer(std::int64_t x) { return impl->integer(x); }
Value Heap::uinteger(std::uint64_t x) { return impl->box(Kind::U64, x); }
bool Heap::read_real(Value v, double& number) const {
  auto i = index_of(v);
  if ((v.bits & 3) || i >= impl->end || impl->words[i] != header(Kind::F64))
    return false;
  std::memcpy(&number, impl->words.get() + i + 1, sizeof(number));
  return true;
}
Value Heap::real(double x) { return impl->box(Kind::F64, x); }
Value Heap::boolean(bool x) const { return {x ? true_bits : false_bits}; }
std::pair<Value, std::span<char>> Heap::new_string(size_t bytes) {
  if (bytes > length_mask) limit();
  auto n = Word(bytes);
  Word i = impl->claim(1 + byte_words(n));
  impl->words[i] = header(Kind::String, n);
  return {ref(i),
          std::span<char>(reinterpret_cast<char*>(impl->words.get() + i + 1),
                          bytes)};
}
Value Heap::string(Text s) { return impl->text(Kind::String, s); }
Value Heap::number(Text s) {
  auto end = number_end(s, 0);
  if (end != s.size()) json_error("invalid number", end);
  return impl->text(Kind::Number, s);
}
Value Heap::array() { return impl->sequence(Kind::Array); }
// The descriptor belongs to an immutable linked module. Its cached
// heap layout is weak and expires on every sweep.
Value Heap::fixed_record(const void* descriptor,
                         std::span<const Value> values) {
  auto& s = *impl;
  if (descriptor != s.last_descriptor) return {};
  Word i = s.claim(1 + Word(values.size()));
  s.words[i] = s.last_shape;
  for (Word j = 0; j < values.size(); j++) s.words[i + 1 + j] = values[j].bits;
  return ref(i);
}
Value Heap::record(std::span<const Value> pairs, const void* descriptor) {
  if (pairs.size() % 2) invalid();
  if (auto r = impl->compact(pairs); r.bits) {
    if (descriptor) {
      impl->last_descriptor = descriptor;
      impl->last_shape = impl->words[index_of(r)];
    }
    return r;
  }
  auto r = object();
  for (size_t i = 0; i < pairs.size(); i += 2)
    set(r, as_string(pairs[i]), pairs[i + 1]);
  return r;
}

Value Heap::filled_array(std::size_t size, Value fill) {
  if (!size) return array();
  if (size > length_mask) limit();
  Word n = Word(size);
  Word i = impl->claim(3 + n);
  impl->words[i] = header(Kind::Array, n);
  impl->words[i + 1] = i + 3;
  impl->words[i + 2] = (slots_tag << tag_shift) | n;
  std::fill_n(&impl->words[i + 3], n, fill.bits);
  return ref(i);
}

Value Heap::object() { return impl->sequence(Kind::Object); }

static void encode_element(const Heap& h, Word element, Value v, std::byte* p) {
  auto write = [&](auto x) { std::memcpy(p, &x, sizeof(x)); };
  auto t = element == Byte ? Num::U8 : Num(element);
  if (t == Num::F64 || t == Num::F32) {
    double x = h.as_double(v);
    if (!std::isfinite(x)) range();
    if (t == Num::F32) {
      if (std::abs(x) > std::numeric_limits<float>::max()) range();
      write(float(x));
    } else
      write(x);
    return;
  }
  unsigned bits = num_bits(t);
  if (is_unsigned(t)) {
    auto x = h.as_uint(v);
    if (bits < 64 && x >> bits) range();
    if (bits == 8)
      write(std::uint8_t(x));
    else if (bits == 16)
      write(std::uint16_t(x));
    else if (bits == 32)
      write(std::uint32_t(x));
    else
      write(x);
  } else {
    auto x = h.as_int(v);
    if (bits < 64 && (x < -(1ll << (bits - 1)) || x >= (1ll << (bits - 1))))
      range();
    if (bits == 8)
      write(std::int8_t(x));
    else if (bits == 16)
      write(std::int16_t(x));
    else if (bits == 32)
      write(std::int32_t(x));
    else
      write(x);
  }
}

Value Heap::typed_array(Text name, std::size_t count, Value fill) {
  auto it = std::find(std::begin(array_names), std::end(array_names), name);
  if (it == std::end(array_names)) type();
  if (count > length_mask) limit();
  auto element = Word(it - std::begin(array_names));
  std::byte pattern[8]{};
  if (fill.bits) encode_element(*this, element, fill, pattern);
  Word step = stride(element), bytes = Word(count) * step;
  Word i = impl->claim(2 + byte_words(bytes));
  impl->words[i] = (buffer_tag << tag_shift) | Word(count);
  impl->words[i + 1] = element;
  if (bytes) {
    auto out = reinterpret_cast<std::byte*>(impl->words.get() + i + 2);
    if (std::all_of(pattern, pattern + step,
                    [&](auto b) { return b == pattern[0]; })) {
      std::memset(out, int(pattern[0]), bytes);
    } else {
      std::memcpy(out, pattern, step);
      for (Word n = step; n < bytes; n *= 2)
        std::memcpy(out + n, out, std::min(n, bytes - n));
    }
  }
  return ref(i);
}

Num Heap::raw_element(Value v) const {
  if (!raw(v)) type();
  return Num(impl->words[index_of(v)] & 255);
}
bool Heap::raw(Value v) const {
  return reference(v) && tag(impl->words[impl->checked(v)]) == raw_tag;
}
std::size_t Heap::index(Value obj, Value key) const {
  if (key.small() && key.small_int() >= 0) return std::size_t(key.small_int());
  if (raw(obj) && (impl->words[index_of(obj)] & 256))
    return std::size_t(as_int(key));
  return as_uint(key);
}
Value Heap::raw_alloc(Num type, std::size_t count) {
  if (type >= Num::Invalid || count > length_mask) range();
  Word bytes = Word(count) * stride(Word(type));
  // Include bookkeeping to bound even zero-length allocations.
  Word cost = byte_words(bytes) + 32;
  if (cost + 4 > impl->room() - impl->end) limit();
  static std::atomic<std::uint64_t> next_id = 1;
  auto id = next_id.fetch_add(1, std::memory_order_relaxed);
  if (id > UINT32_MAX) limit();
  auto region = std::make_shared<Storage::Region>(Word(count), Word(type));
  auto v = impl->raw_desc(Word(id), Word(type), 0, Word(count), false);
  impl->regions.emplace(Word(id), Storage::Access{std::move(region), true});
  impl->reserved += cost;
  impl->charge(0);
  return v;
}
Value Heap::raw_view(Value source, std::int64_t delta, std::int64_t count) {
  if (!raw(source)) type();
  auto i = index_of(source);
  auto header = impl->words[i], id = impl->words[i + 1];
  auto off = std::int32_t(impl->words[i + 2]);
  if (delta < INT32_MIN - std::int64_t(off) ||
      delta > INT32_MAX - std::int64_t(off) || count < -1)
    bounds();
  auto start = std::int32_t(off + delta);
  if (!id) {
    if (start || count > 0) bounds();
    return impl->raw_desc(0, header & 255, 0, 0, count < 0);
  }
  auto& r = impl->region(id);
  std::lock_guard guard(r.lock);
  if (!r.data) throw ValueError("E_RAW", "released region");
  // Signed intermediate pointer offsets are legal; every dereference and
  // every slice must still fall wholly inside the owning region.
  if (count >= 0 && (start < 0 || count > std::int64_t(r.count) - start))
    bounds();
  return impl->raw_desc(id, r.element, start, count < 0 ? 0 : Word(count),
                        count < 0);
}
Value Heap::raw_from(Num t, std::uint64_t address, std::int64_t count) {
  Word id = Word(address >> 32), bytes = Word(address);
  if (!id) {
    if (bytes || count > 0) bounds();
    return impl->raw_desc(0, Word(t), 0, 0, count < 0);
  }
  auto& r = impl->region(id);
  std::lock_guard guard(r.lock);
  if (!r.data || Word(t) != r.element)
    throw ValueError("E_RAW", "released region or element mismatch");
  Word unit = stride(r.element);
  Word start = bytes / unit;
  if (bytes % unit || start > r.count || count < -1 ||
      count > std::int64_t(r.count - start))
    bounds();
  return impl->raw_desc(id, r.element, std::int32_t(start),
                        count < 0 ? 0 : Word(count), count < 0);
}
std::uint64_t Heap::raw_address(Value v) const {
  if (!raw(v)) type();
  Word i = index_of(v), id = impl->words[i + 1], start = impl->words[i + 2];
  if (!id) return 0;
  auto& r = impl->region(id);
  std::lock_guard guard(r.lock);
  if (!r.data || start > r.count) bounds();
  return (std::uint64_t(id) << 32) | (start * stride(r.element));
}
void Heap::raw_free(Value v) {
  if (!raw(v)) type();
  Word i = index_of(v), id = impl->words[i + 1];
  if (!id) return;
  impl->check_unpinned(id);
  auto it = impl->regions.find(id);
  if (it == impl->regions.end() || !it->second.owner)
    throw ValueError("E_RAW", "region not owned by this task");
  auto& r = *it->second.region;
  {
    std::lock_guard guard(r.lock);
    impl->reserved -= byte_words(r.count * stride(r.element)) + 32;
    r.data.reset();
  }
  impl->regions.erase(it);
}

void Heap::ByteLease::Release::operator()(Storage* s) const noexcept {
  if (s->pinned_region) {
    // raw_free cannot erase this entry while the borrow is active.
    s->regions.find(s->pinned_region)->second.region->lock.unlock();
    s->pinned_region = 0;
  }
  s->pinned = {};
}

Heap::ByteLease Heap::borrow_bytes(Value v) {
  auto& s = *impl;
  if (s.pinned.bits)
    throw ValueError("E_RAW",
                     "only one native byte borrow per heap is supported");
  ByteLease lease;
  auto k = kind(v);
  Word id, start;
  Word count = UINT32_MAX;
  if (k == Kind::U64) {
    auto token = as_uint(v);
    id = Word(token >> 32);
    start = Word(token);
  } else if (k == Kind::Array) {
    Word i = index_of(v), h = s.words[i];
    if (tag(h) == buffer_tag &&
        (s.words[i + 1] == Byte || s.words[i + 1] == Word(Num::U8))) {
      // Typed buffers live in the non-moving arena. Keep this one marked
      // even if a collection runs without the caller's argument roots.
      lease.bytes = {reinterpret_cast<std::byte*>(s.words.get() + i + 2),
                     length(h)};
      s.pinned = v;
      lease.pin.reset(&s);
      return lease;
    }
    if (tag(h) != raw_tag)
      throw ValueError("E_TYPE",
                       "foreign buffer must be a byte array or u8 region");
    id = s.words[i + 1];
    start = s.words[i + 2];
    if (!(h & 256)) count = s.words[i + 3];
  } else {
    throw ValueError("E_TYPE", "expected a byte buffer or a managed u64 token");
  }
  // Lock one region through the native call. Worker heaps share its
  // lock and storage but have separate non-moving arenas.
  auto& r = s.region(id);
  std::unique_lock guard(r.lock);
  if (!r.data || r.element != Word(Num::U8))
    throw ValueError("E_RAW", "expected a live u8 region");
  // Negative raw pointer offsets are represented as large unsigned words.
  if (start > r.count) bounds();
  if (count == UINT32_MAX) count = r.count - start;
  if (count > r.count - start) bounds();
  lease.bytes = {r.data.get() + start, count};
  s.pinned = v;
  s.pinned_region = id;
  lease.pin.reset(&s);
  guard.release();  // ByteLease::Release unlocks after the native call.
  return lease;
}

Text Heap::array_type(Value v) const {
  auto i = impl->array_index(v);
  if (tag(impl->words[i]) == raw_tag)
    return impl->words[i] & 256 ? "raw_ptr" : "raw_slice";
  if (tag(impl->words[i]) != buffer_tag) return "array";
  return array_names[impl->words[i + 1]];
}

std::size_t Heap::size(Value v) const {
  switch (kind(v)) {
    case Kind::Array:
    case Kind::Object: {
      Word h = impl->words[index_of(v)];
      if (tag(h) == raw_tag) {
        auto i = index_of(v);
        impl->check_unpinned(impl->words[i + 1]);
        auto it = impl->regions.find(impl->words[i + 1]);
        if (it == impl->regions.end()) return 0;
        auto& r = *it->second.region;
        std::lock_guard guard(r.lock);
        if (!r.data) return 0;
        if (!(h & 256)) return impl->words[i + 3];
        return std::max<std::int64_t>(
            0, std::int64_t(r.count) - std::int32_t(impl->words[i + 2]));
      }
      return tag(h) == record_tag ? record_fields(h) : length(h);
    }
    case Kind::String:
      return length(impl->words[index_of(v)]);
    default:
      type();
  }
}

bool Heap::record_slot(Value obj, const std::string& name, Value& value,
                       bool store) {
  Word i = index_of(obj);
  if ((obj.bits & 3) || i >= impl->end) return false;
  auto* words = impl->words.get();
  const Word shape = words[i];
  if (tag(shape) != record_tag) return false;
  auto& entry =
      impl->fields[(reinterpret_cast<uintptr_t>(&name) / sizeof(name)) %
                   impl->fields.size()];
  if (entry.shape != shape || entry.symbol != &name) {
    auto p = impl->find(i, name);
    if (!p) return false;
    entry = {&name, shape, Word(p - (words + i))};
  }
  auto& bits = words[i + entry.offset];
  if (store)
    bits = value.bits;
  else
    value.bits = bits;
  return true;
}
Value Heap::get(Value obj, Text key) const {
  auto p = impl->find(impl->require(obj, Kind::Object), key);
  return {p ? *p : 0};
}
Value Heap::member(Value obj, Text key) const {
  if (auto p = impl->find(impl->require(obj, Kind::Object), key)) return {*p};
  throw ValueError("E_FIELD", "missing field " + std::string(key));
}
bool Heap::has(Value obj, Text key) const {
  return impl->find(impl->require(obj, Kind::Object), key) != nullptr;
}
bool Heap::erase(Value obj, Text key) {
  auto i = impl->require(obj, Kind::Object);
  if (!impl->find(i, key)) return false;
  impl->expand(i);
  auto start = impl->words[i + 1], end = start + impl->slot_count(i);
  Word out = start;
  for (Word pos = start; pos < end; pos += 2) {
    if (as_string({impl->words[pos]}) == key) continue;
    if (out != pos) {
      impl->words[out] = impl->words[pos];
      impl->words[out + 1] = impl->words[pos + 1];
    }
    out += 2;
  }
  impl->words[i] = header(Kind::Object, (out - start) / 2);
  return out != end;
}

void Heap::set(Value obj, Text key, Value v) {
  Word i = impl->require(obj, Kind::Object);
  if (auto p = impl->find(i, key)) {
    *p = v.bits;
    return;
  }
  auto name = string(key);
  try {
    append_member(obj, name, v);
  } catch (...) {
    impl->release(index_of(name));
    throw;
  }
}
void Heap::append_member(Value obj, Value key, Value v) {
  impl->require(key, Kind::String);
  auto i = impl->require(obj, Kind::Object);
  impl->expand(i);
  auto p = impl->grow(i, 2);
  p[0] = key.bits;
  p[1] = v.bits;
}
std::vector<std::string> Heap::keys(Value obj) const {
  impl->require(obj, Kind::Object);
  Word n = Word(size(obj));
  std::vector<std::string> result;
  result.reserve(n);
  for (Word j = 0; j < n; ++j) result.emplace_back(as_string(key_at(obj, j)));
  return result;
}
Value Heap::key_at(Value obj, std::size_t pos) const {
  Word i = impl->require(obj, Kind::Object);
  if (tag(impl->words[i]) == record_tag) {
    if (pos >= record_fields(impl->words[i])) bounds();
    return {impl->words[layout_index(impl->words[i]) + pos]};
  }
  if (pos >= length(impl->words[i])) bounds();
  return {impl->words[impl->words[i + 1] + pos * 2]};
}
Value Heap::value_at(Value obj, std::size_t pos) const {
  Word i = impl->require(obj, Kind::Object);
  if (tag(impl->words[i]) == record_tag) {
    if (pos >= record_fields(impl->words[i])) bounds();
    return {impl->words[i + 1 + pos]};
  }
  if (pos >= length(impl->words[i])) bounds();
  return {impl->words[impl->words[i + 1] + pos * 2 + 1]};
}
// Borrow a bounded run of whole records. No GC or callbacks until commit.
// The ordinary allocator chooses a free block or the uncommitted tail.
Heap::RecordSpace Heap::reserve_records(const void* descriptor,
                                        size_t until_gc) {
  auto& s = *impl;
  if (descriptor != s.last_descriptor || until_gc <= used()) return {};
  Word stride = record_fields(s.last_shape) + 1;
  Word room = s.room() - s.end;
  if (s.bins) {
    auto largest = std::bit_width(s.bins) - 1;
    auto block = s.words[s.free_heads[largest] - 1];
    if (block >= stride) room = block;
  }
  auto count = std::min<size_t>(
      {512, room / stride, (until_gc - used()) / (4 * stride)});
  if (!count) return {};
  Word n = Word(count) * stride;
  auto peak = s.peak;
  Word first = s.claim(n);
  --s.allocations;
  s.live -= n;
  s.peak = peak;
  return {s.words.get(), first * 4, (first + n) * 4, first * 4, s.last_shape};
}
size_t Heap::commit_records(const RecordSpace& space) {
  auto& s = *impl;
  Word n = (space.cursor - space.start) / 4;
  Word count = n / (record_fields(space.shape) + 1);
  s.allocations += count;
  s.charge(n);
  if (space.cursor != space.bound)
    s.free_range(space.cursor / 4, (space.bound - space.cursor) / 4);
  return count;
}

Heap::RecordView Heap::record_view(Value obj) const {
  auto i = index_of(obj);
  if ((obj.bits & 3) || i >= impl->end || tag(impl->words[i]) != record_tag)
    return {};
  return {impl->words.get(), impl->words[i]};
}
uint32_t Heap::field_offset(Value obj, const std::string& key) const {
  if (!record_view(obj).words) return 0;
  auto i = index_of(obj);
  auto slot = impl->find(i, key);
  return slot ? Word(slot - (impl->words.get() + i)) : 0;
}
Heap::RealArena Heap::real_arena() const {
  // A handle minus four is the byte offset of its header. Reserve two
  // payload words beyond the last admissible header.
  static_assert(ref(0).bits == 4 && ref(1).bits == 8);
  return {impl->words.get(), impl->end > 2 ? (impl->end - 2) * 4 : 0,
          header(Kind::F64)};
}

// Integer subscripts are common in both typed and general arrays. Decode
// the header once and keep all accesses bounds checked. Shared regions,
// strings, missing optional indices and conversions still go through their own
// paths.
Heap::LoopView Heap::loop_view(Value v) const {
  Word i = index_of(v);
  if ((v.bits & 3) || i >= impl->end) return {};
  auto* words = impl->words.get();
  Word head = words[i], count = length(head);
  // Only borrow private integer storage. A shared region needs the ordinary
  // per-access lock. No allocation, scheduling or free occurs in native code.
  if (tag(head) == raw_tag && (head & 255) == Word(Num::Int)) {
    Word id = words[i + 1], start = words[i + 2];
    auto it = impl->regions.find(id);
    if (id == impl->pinned_region || it == impl->regions.end() ||
        !it->second.owner || it->second.region.use_count() != 1)
      return {};
    auto& r = *it->second.region;
    if (!r.data || start >= r.count || r.element != Word(Num::Int)) return {};
    count = head & 256 ? r.count - start : words[i + 3];
    if (!count || count > r.count - start) return {};
    return {LoopView::Integers, count,
            r.data.get() + size_t(start) * sizeof(Word)};
  }
  if (!count) return {};
  if (tag(head) == Word(Kind::Array))
    return {LoopView::Tagged, count, words + words[i + 1]};
  if (tag(head) != buffer_tag) return {};
  Word t = words[i + 1];
  auto layout = t == Byte || t == Word(Num::U8) ? LoopView::Bytes
                : t == Word(Num::F64)           ? LoopView::Doubles
                : t == Word(Num::Int)           ? LoopView::Integers
                                                : LoopView::Unsupported;
  return {layout, count, words + i + 2};
}

bool Heap::indexed(Value array, Value key, Value& value, bool store) {
  if (!key.small()) return false;
  Word i = index_of(array), pos = Word(key.small_int());
  if ((array.bits & 3) || i >= impl->end) return false;
  auto* words = impl->words.get();
  Word head = words[i];
  if (pos >= length(head)) return false;
  if (tag(head) == Word(Kind::Array)) {
    auto& item = words[words[i + 1] + pos];
    if (store)
      item = value.bits;
    else
      value.bits = item;
    return true;
  }
  if (tag(head) != buffer_tag) return false;
  Word t = words[i + 1];
  if (t == Byte || t == Word(Num::U8)) {
    auto& item = reinterpret_cast<unsigned char*>(words + i + 2)[pos];
    if (!store)
      value = {0x80000000u | (Word(Num::U8) << 26) | (Word(item) << 2)};
    else if (value.small() && Word(value.small_int()) <= 255)
      item = static_cast<unsigned char>(value.small_int());
    else
      return false;
    return true;
  }
  auto* data = reinterpret_cast<std::byte*>(words + i + 2) + pos * stride(t);
  if (store)
    encode_element(*this, t, value, data);
  else
    value = impl->element_value(t, data);
  return true;
}
Value Heap::at(Value array, std::size_t pos) const {
  Word i = impl->array_index(array);
  if (tag(impl->words[i]) == raw_tag)
    return impl->with_raw(i, pos, [&](Word elem, std::byte* p) {
      return impl->element_value(elem, p);
    });
  if (tag(impl->words[i]) == buffer_tag)
    return impl->element_value(impl->words[i + 1], impl->buffer(i, pos));
  if (pos >= length(impl->words[i])) bounds();
  return {impl->words[impl->words[i + 1] + pos]};
}
void Heap::put(Value array, std::size_t pos, Value v) {
  Word i = impl->array_index(array);
  if (tag(impl->words[i]) == buffer_tag) {
    encode_element(*this, impl->words[i + 1], v, impl->buffer(i, pos));
    return;
  } else if (tag(impl->words[i]) == raw_tag) {
    impl->with_raw(i, pos, [&](Word elem, std::byte* p) {
      encode_element(*this, elem, v, p);
    });
    return;
  }
  if (pos >= length(impl->words[i])) bounds();
  impl->words[impl->words[i + 1] + pos] = v.bits;
}
void Heap::push(Value array, Value v) {
  auto i = impl->array_index(array);
  if (tag(impl->words[i]) != Word(Kind::Array))
    throw ValueError("E_FIXED_SIZE", "fixed-size array");
  *impl->grow(i, 1) = v.bits;
}

std::int64_t Heap::as_int(Value v) const {
  if (v.small()) return v.small_int();
  switch (kind(v)) {
    case Kind::I64:
      if (v.bits & 2u) return (v.bits >> 2) | (1u << 30);
      return impl->load<std::int64_t>(v);
    case Kind::U64: {
      auto n = impl->load<std::uint64_t>(v);
      if (n > INT64_MAX) range();
      return std::int64_t(n);
    }
    case Kind::F64: {
      double x = impl->load<double>(v);
      if (!(x >= -0x1p63 && x < 0x1p63 && std::trunc(x) == x)) range();
      return std::int64_t(x);
    }
    case Kind::Number: {
      auto token = as_string(v);
      auto n = magnitude(token);
      bool neg = token[0] == '-';
      if (n > std::uint64_t(INT64_MAX) + neg) range();
      if (n == (1ull << 63)) return INT64_MIN;
      return neg ? -std::int64_t(n) : std::int64_t(n);
    }
    default:
      type();
  }
}
std::uint64_t Heap::as_uint(Value v) const {
  switch (kind(v)) {
    case Kind::Int:
    case Kind::I64: {
      auto n = as_int(v);
      if (n < 0) range();
      return std::uint64_t(n);
    }
    case Kind::U64:
      return impl->load<std::uint64_t>(v);
    case Kind::F64: {
      double x = impl->load<double>(v);
      if (!(x >= 0 && x < 0x1p64 && std::trunc(x) == x)) range();
      return std::uint64_t(x);
    }
    case Kind::Number: {
      auto token = as_string(v);
      auto n = magnitude(token);
      if (token[0] == '-' && n) range();
      return n;
    }
    default:
      type();
  }
}
double Heap::as_double(Value v) const {
  switch (kind(v)) {
    case Kind::Int:
    case Kind::I64:
      return double(as_int(v));
    case Kind::U64:
      return double(as_uint(v));
    case Kind::F64:
      return impl->load<double>(v);
    case Kind::Number: {
      auto s = as_string(v);
      double d;
      auto result = number_io::from_chars(s.data(), s.data() + s.size(), d);
      if (result.ec != std::errc{} || result.ptr != s.data() + s.size())
        range();
      return d;
    }
    default:
      type();
  }
}
bool Heap::as_bool(Value v) const {
  if (kind(v) != Kind::Bool) type();
  return v.bits == true_bits;
}
Text Heap::as_string(Value v) const {
  if (!reference(v)) type();
  Word i = impl->checked(v);
  if (tag(impl->words[i]) == decimal_tag) {
    Word owner = impl->words[i + 1] & length_mask;
    Word count = impl->words[i + 1] >> tag_shift;
    Word start = length(impl->words[i]);
    return {
        reinterpret_cast<const char*>(impl->words.get() + owner + 1) + start,
        count};
  }
  auto k = Kind(tag(impl->words[i]));
  if (k != Kind::String && k != Kind::Number) type();
  return {reinterpret_cast<const char*>(impl->words.get() + i + 1),
          length(impl->words[i])};
}

namespace {
// Verify exactly one UTF-8 scalar, including the shortest encoding requirement.
std::size_t utf8_end(Text s, std::size_t i) {
  unsigned first = static_cast<unsigned char>(s[i]);
  if (first < 0x80) return i + 1;
  if (first < 0xc2 || first > 0xf4) json_error("invalid UTF-8", i);
  unsigned n = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
  if (s.size() - i < n) json_error("truncated UTF-8", i);
  for (unsigned j = 1; j < n; ++j) {
    unsigned c = static_cast<unsigned char>(s[i + j]);
    if ((c & 0xc0) != 0x80) json_error("invalid UTF-8 continuation", i + j);
  }
  unsigned next = static_cast<unsigned char>(s[i + 1]);
  if ((first == 0xe0 && next < 0xa0) || (first == 0xed && next >= 0xa0) ||
      (first == 0xf0 && next < 0x90) || (first == 0xf4 && next >= 0x90))
    json_error("invalid Unicode scalar", i);
  return i + n;
}

void encode_scalar(std::string& s, unsigned cp) {
  if (cp < 128) {
    s += char(cp);
    return;
  }
  if (cp < 0x800)
    s += char(0xc0 | (cp >> 6));
  else {
    if (cp < 0x10000)
      s += char(0xe0 | (cp >> 12));
    else {
      s += char(0xf0 | (cp >> 18));
      s += char(0x80 | ((cp >> 12) & 63));
    }
    s += char(0x80 | ((cp >> 6) & 63));
  }
  s += char(0x80 | (cp & 63));
}
}  // namespace

void validate_utf8(Text s) {
  for (std::size_t i = 0; i < s.size();)
    i = static_cast<unsigned char>(s[i]) < 128 ? i + 1 : utf8_end(s, i);
}

bool valid_utf8(Text s) noexcept {
  try {
    validate_utf8(s);
    return true;
  } catch (...) {
    return false;
  }
}

class JsonParser {
  Value source{};
  Heap& heap;
  Text src;
  std::size_t at = 0;
  // Only the direct children of open containers are pending; completed
  // nested sequences immediately move into compact, exact-sized heap blocks.
  std::vector<Value> pending;

  char peek() const { return at < src.size() ? src[at] : '\0'; }
  bool take(char c) {
    if (peek() != c) return false;
    ++at;
    return true;
  }
  void space() {
    while (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')
      ++at;
  }
  void add(Value v) {
    try {
      if (pending.size() >= heap.impl->cap && !pending.empty()) limit();
      pending.push_back(v);
    } catch (...) {
      heap.impl->drop_tree(v);
      throw;
    }
  }
  unsigned hex4() {
    unsigned result = 0;
    for (int i = 0; i < 4; ++i) {
      char c = peek();
      unsigned digit;
      if (c >= '0' && c <= '9')
        digit = c - '0';
      else if (c >= 'a' && c <= 'f')
        digit = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F')
        digit = c - 'A' + 10;
      else
        json_error("invalid Unicode escape", at);
      result = result * 16 + digit;
      ++at;
    }
    return result;
  }
  void escape(std::string& out) {
    if (at == src.size()) json_error("incomplete escape", at);
    char c = src[at++];
    switch (c) {
      case '/':
      case '"':
      case '\\':
        out += c;
        return;
      case 'b':
        out += '\b';
        return;
      case 'f':
        out += '\f';
        return;
      case 'n':
        out += '\n';
        return;
      case 'r':
        out += '\r';
        return;
      case 't':
        out += '\t';
        return;
      case 'u': {
        auto cp = hex4();
        if (cp >= 0xd800 && cp <= 0xdbff) {
          if (!take('\\') || !take('u'))
            json_error("missing low surrogate", at);
          auto lo = hex4();
          if (lo < 0xdc00 || lo > 0xdfff)
            json_error("invalid low surrogate", at - 4);
          cp = 0x10000 + (cp - 0xd800) * 1024 + (lo - 0xdc00);
        } else if (cp >= 0xdc00 && cp <= 0xdfff) {
          json_error("unexpected low surrogate", at - 4);
        }
        encode_scalar(out, cp);
        return;
      }
      default:
        json_error("invalid escape", at - 1);
    }
  }
  Value string() {
    if (!take('"')) json_error("expected string", at);
    auto start = at;
    std::string decoded;
    while (at < src.size()) {
      unsigned c = static_cast<unsigned char>(src[at]);
      if (c < 32) json_error("unescaped control character", at);
      if (c == '"' || c == '\\') {
        auto part = src.substr(start, at - start);
        if (decoded.size() + part.size() > 4ull * heap.impl->cap) limit();
        ++at;
        if (c == '"' && decoded.empty()) return heap.string(part);
        decoded += part;
        if (c == '"') return heap.string(decoded);
        escape(decoded);
        start = at;
      } else
        at = c < 128 ? at + 1 : utf8_end(src, at);
    }
    json_error("unterminated string", at);
  }
  Value number() {
    auto start = at;
    at = number_end(src, at);
    auto s = src.substr(start, at - start);
    // Integer literals have a unique spelling except -0. For all other
    // numbers retain every decimal digit and the original exponent.
    if (s != "-0" && s.size() <= 20 && s.find_first_of("eE.") == Text::npos) {
      if (s.front() == '-') {
        std::int64_t n;
        if (std::from_chars(s.data(), s.data() + s.size(), n).ec == std::errc{})
          return heap.integer(n);
      } else {
        std::uint64_t n;
        if (std::from_chars(s.data(), s.data() + s.size(), n).ec == std::errc{})
          return n <= INT64_MAX ? heap.integer(std::int64_t(n))
                                : heap.uinteger(n);
      }
    }
    // Keep the exact lexical form (including -0, significant trailing
    // zeros and exponents). A two-word view saves space only past four
    // bytes. The owner index and source offset have 27 bits each. The
    // remaining five bits hold the token length. No host pointer escapes.
    if (source.bits && s.size() > 4 && s.size() <= 31 &&
        index_of(source) <= length_mask) {
      auto& arena = *heap.impl;
      Word i = arena.claim(2);
      arena.words[i] = (decimal_tag << tag_shift) | Word(at - s.size());
      arena.words[i + 1] = (Word(s.size()) << tag_shift) | index_of(source);
      return ref(i);
    }
    return heap.impl->text(Kind::Number, s);
  }
  void literal(Text s, Value v) {
    if (!src.substr(at).starts_with(s)) json_error("invalid literal", at);
    at += s.size();
    add(v);
  }
  void parse(unsigned depth) {
    space();
    switch (peek()) {
      case '"':
        add(string());
        return;
      case 't':
        literal("true", heap.boolean(true));
        return;
      case 'f':
        literal("false", heap.boolean(false));
        return;
      case 'n':
        literal("null", {});
        return;
      case '{':
      case '[':
        break;
      default:
        if (!digit(peek()) && peek() != '-')
          json_error("expected JSON value", at);
        add(number());
        return;
    }
    if (depth == max_depth) depth_error();
    bool object = src[at++] == '{';
    char close = object ? '}' : ']';
    auto base = pending.size();
    space();
    if (!take(close)) {
      do {
        if (object) {
          space();
          add(string());
          space();
          if (!take(':')) json_error("expected colon", at);
        }
        parse(depth + 1);
        space();
      } while (take(','));
      if (!take(close)) json_error("missing comma or closing delimiter", at);
    }
    auto v = heap.impl->sequence(object ? Kind::Object : Kind::Array,
                                 std::span<const Value>(pending).subspan(base));
    pending.resize(base);
    add(v);
  }

 public:
  JsonParser(Heap& h, Text input) : heap(h), src(input) {}
  JsonParser(Heap& h, Value input)
      : source(input), heap(h), src(h.as_string(input)) {
    // Numeric tokens can be viewed as text internally too. Never chain
    // views or assume a non-string owner has contiguous string storage.
    if (heap.kind(input) != Kind::String) source = {};
  }
  Value run() {
    try {
      parse(0);
      space();
      if (at != src.size()) json_error("trailing data", at);
      return pending.front();
    } catch (...) {
      for (auto v : pending) heap.impl->drop_tree(v);
      if (!pending.empty()) heap.impl->sweep(false);
      throw;
    }
  }
};

namespace {
using std::string;
// Use shortest round-tripping digits and ECMAScript's decimal/exponent cutoffs.
// The request protocol separately preserves numeric tokens byte-for-byte.
string decimal(Text token) {
  if (token.find_first_of(".eE") == Text::npos && token != "-0")
    return string(token);
  double v;
  auto parsed =
      number_io::from_chars(token.data(), token.data() + token.size(), v);
  if (parsed.ec != std::errc{} || parsed.ptr != token.end())
    return string(token);
  if (v == 0) return "0";
  char buf[48];
  auto last = std::to_chars(buf, buf + sizeof(buf), std::abs(v),
                            std::chars_format::scientific);
  if (last.ec != std::errc{}) return string(token);
  Text exp(buf, last.ptr - buf);
  size_t e = exp.find('e');
  int power = 0;
  auto num = exp.substr(e + 1);
  if (num.front() == '+') num.remove_prefix(1);
  std::from_chars(num.begin(), num.end(), power);
  string out = v < 0 ? "-" : "";
  if (power < -6 || power >= 21) {
    out += exp.substr(0, e);
    out += power < 0 ? "e" : "e+";
    return out + std::to_string(power);
  }
  string digits(exp.substr(0, e));
  if (digits.size() > 1) digits.erase(1, 1);
  if (power < 0) return out + "0." + string(-power - 1, '0') + digits;
  if (size_t(power) + 1 >= digits.size())
    digits.resize(power + 1, '0');
  else
    digits.insert(power + 1, 1, '.');
  return out + digits;
}
}  // namespace
class JsonWriter {
  bool canonical;
  const Heap& heap;
  std::size_t budget;
  std::string out;
  std::array<Value, max_depth> ancestors{};

  std::span<char> dst;
  size_t written = 0;
  bool to_heap = false;
  void append(Text s) {
    if (s.size() > budget - written)
      throw ValueError("E_OUTPUT_LIMIT", "JSON output limit exceeded");
    if (!to_heap)
      out += s;
    else if (!s.empty() && written + s.size() <= dst.size())
      std::memcpy(dst.data() + written, s.data(), s.size());
    written += s.size();
  }
  void quote(Text s) {
    constexpr char hex[] = "0123456789abcdef";
    append("\"");
    std::size_t start = 0;
    for (std::size_t i = 0; i < s.size();) {
      unsigned c = static_cast<unsigned char>(s[i]);
      if (c >= 32 && c != '"' && c != '\\') {
        i = c < 128 ? i + 1 : utf8_end(s, i);
        continue;
      }
      append(s.substr(start, i - start));
      switch (c) {
        case '"':
          append("\\\"");
          break;
        case '\\':
          append("\\\\");
          break;
        case '\b':
          append("\\b");
          break;
        case '\f':
          append("\\f");
          break;
        case '\n':
          append("\\n");
          break;
        case '\r':
          append("\\r");
          break;
        case '\t':
          append("\\t");
          break;
        default: {
          char code[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
          append({code, sizeof(code)});
        }
      }
      start = ++i;
    }
    append(s.substr(start));
    append("\"");
  }
  template <class T>
  void numeric(T number) {
    char buf[64];
    auto result = std::to_chars(buf, buf + sizeof(buf), number);
    if (result.ec != std::errc{}) range();
    Text token(buf, std::size_t(result.ptr - buf));
    if constexpr (std::is_floating_point_v<T>) {
      if (!std::isfinite(number))
        throw ValueError("E_JSON", "non-finite JSON number");
      if (canonical) {
        append(decimal(token));
        return;
      }
    }
    append(token);
  }
  void write(Value v, unsigned depth) {
    auto k = heap.kind(v);
    switch (k) {
      case Kind::Null:
        append("null");
        return;
      case Kind::Bool:
        append(heap.as_bool(v) ? "true" : "false");
        return;
      case Kind::Int:
      case Kind::I64:
        numeric(heap.as_int(v));
        return;
      case Kind::U64:
        numeric(heap.as_uint(v));
        return;
      case Kind::Number:
        if (canonical)
          append(decimal(heap.as_string(v)));
        else
          append(heap.as_string(v));
        return;
      case Kind::F64: {
        double x = heap.as_double(v);
        if (!std::isfinite(x))
          throw ValueError("E_JSON", "non-finite JSON number");
        if (heap.numtype(v) == Num::F32)
          numeric(float(x));
        else
          numeric(x);
        return;
      }
      case Kind::String:
        quote(heap.as_string(v));
        return;
      case Kind::Opaque:
        throw ValueError("E_JSON", "opaque handle cannot be serialized");
      case Kind::Array:
        if (heap.raw(v))
          throw ValueError("E_JSON", "raw handle cannot be serialized");
        break;
      case Kind::Object:
        break;
    }
    if (depth == max_depth) depth_error();
    for (unsigned i = 0; i < depth; ++i)
      if (ancestors[i] == v) throw ValueError("E_JSON", "cyclic JSON value");
    ancestors[depth] = v;
    bool object = k == Kind::Object;
    append(object ? "{" : "[");
    auto n = heap.size(v);
    bool typed = tag(heap.impl->words[index_of(v)]) == buffer_tag;
    for (std::size_t i = 0; i < n; ++i) {
      if (i) append(",");
      if (object) {
        quote(heap.as_string(heap.key_at(v, i)));
        append(":");
        write(heap.value_at(v, i), depth + 1);
      } else if (typed) {
        // Never box each element just to serialize it.
        heap.impl->read_buffer(index_of(v), i, [&](auto x) { numeric(x); });
      } else
        write(heap.at(v, i), depth + 1);
    }
    append(object ? "}" : "]");
  }

 public:
  JsonWriter(const Heap& h, std::size_t max_bytes, bool normalize = false)
      : canonical(normalize), heap(h), budget(max_bytes) {}
  std::string run(Value v) {
    write(v, 0);
    return std::move(out);
  }
  Value encode(Value v) {
    // Traversal is read-only, including typed elements. Stream into the
    // unused arena tail, keeping the header unpublished until validation
    // succeeds. A fragmented arena may only fit the result in a free block.
    // In that case copy the tail or replay the writer into the exact block.
    auto& arena = *heap.impl;
    const Word start = arena.end;
    to_heap = true;
    if (arena.room() > start) {
      dst = {reinterpret_cast<char*>(arena.words.get() + start + 1),
             size_t(arena.room() - start - 1) * sizeof(Word)};
    }
    write(v, 0);
    Word i = arena.claim(1 + byte_words(Word(written)));
    auto data = reinterpret_cast<char*>(arena.words.get() + i + 1);
    arena.words[i] = header(Kind::String, Word(written));
    if (written > dst.size()) {
      dst = {data, written};
      written = 0;
      write(v, 0);
    } else if (i != start) {
      std::memcpy(data, dst.data(), written);
    }
    return ref(i);
  }
};

Value json_parse(Heap& heap, Text input) {
  return JsonParser(heap, input).run();
}
Value json_parse_string(Heap& heap, Value input) {
  return JsonParser(heap, input).run();
}
Value json_encode(Heap& heap, Value v, bool canonical) {
  return JsonWriter(heap, 64u * 1024 * 1024, canonical).encode(v);
}
std::string canonical_json(const Heap& heap, Value v) {
  return JsonWriter(heap, 64u * 1024 * 1024, true).run(v);
}
std::string json_stringify(const Heap& heap, Value v, std::size_t max_bytes) {
  return JsonWriter(heap, max_bytes).run(v);
}
std::string json_stringify(const Heap& heap, Value v) {
  return json_stringify(heap, v, 64u * 1024 * 1024);
}
}  // namespace sj
