#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "numtype.hpp"

namespace sj {

// A value belongs to one heap. Null, bool, and integers in [-2^30, 2^31) are
// inline. The JIT uses the signed 31-bit subset.
struct Value {
  std::uint32_t bits = 0;
  constexpr bool small() const { return (bits & 1u) != 0; }
  constexpr std::int32_t small_int() const { return std::int32_t(bits) >> 1; }
  // Precondition: -(1 << 30) <= x < (1 << 30).
  static constexpr Value immediate(std::int32_t x) {
    return {(std::uint32_t(x) << 1) | 1u};
  }
  friend bool operator==(Value,
                         Value) = default;  // identity, not numeric equality
};
static_assert(sizeof(Value) == 4);

enum class Kind {
  Null,
  Bool,
  Int,
  I64,
  U64,
  F64,
  Number,
  String,
  Array,
  Object,
  Opaque
};

struct ValueError : std::runtime_error {
  std::string code;
  ValueError(std::string id, std::string message)
      : std::runtime_error(std::move(message)), code(std::move(id)) {}
};

class Heap {
  friend class JsonParser;
  friend class JsonWriter;
  struct Storage;
  std::unique_ptr<Storage> impl;

 public:
  explicit Heap(std::size_t max_bytes = 64 * 1024 * 1024);
  ~Heap();
  Heap(const Heap&) = delete;
  Heap& operator=(const Heap&) = delete;
  Heap(Heap&&) noexcept;
  Heap& operator=(Heap&&) noexcept;

  Kind kind(Value v) const;
  std::size_t capacity() const;
  std::unique_ptr<Heap> snapshot(std::size_t max_bytes) const;
  Value opaque(std::uint32_t id, Value payload);
  std::uint32_t opaque_kind(Value) const;
  Value payload(Value) const;
  Value integer(std::int64_t x);
  Value typed_integer(std::string_view name, std::int64_t x);
  Value fixed(Num type, std::uint64_t bits);
  Num numtype(Value v) const;
  Value real32(float x);
  bool raw(Value v) const;
  Num raw_element(Value v) const;
  Value raw_alloc(Num type, std::size_t count);
  Value raw_view(Value source, std::int64_t delta, std::int64_t count = -1);
  Value raw_from(Num type, std::uint64_t address, std::int64_t count = -1);
  std::uint64_t raw_address(Value v) const;
  void raw_free(Value v);
  // One synchronous native byte borrow per heap. The heap must outlive it.
  // The caller checks the foreign byte count against size() before entering C.
  class ByteLease {
    friend class Heap;
    struct Release {
      void operator()(Storage*) const noexcept;
    };
    std::unique_ptr<Storage, Release> pin;
    std::span<std::byte> bytes;

   public:
    ByteLease() = default;
    std::byte* data() const { return pin ? bytes.data() : nullptr; }
    std::size_t size() const { return pin ? bytes.size() : 0; }
  };
  [[nodiscard]] ByteLease borrow_bytes(Value v);
  std::size_t index(Value object, Value key) const;
  Value uinteger(std::uint64_t x);
  Value real(double x);
  // Return false on an incompatible representation. Callers then use
  // the generic path, including its conversion and diagnostic rules.
  bool read_real(Value value, double& number) const;
  // Non-owning, synchronous view. No GC, allocation, resize, foreign call
  // or task switch is allowed while native code uses this pointer.
  struct LoopView {
    enum Layout { Unsupported, Tagged, Bytes, Doubles, Integers };
    Layout layout = Unsupported;
    uint32_t count = 0;
    void* data = nullptr;
  };
  LoopView loop_view(Value) const;
  struct RealArena {
    const uint32_t* words;
    uint32_t extent, header;
  };
  RealArena real_arena() const;
  // Non-owning, valid only until the next heap operation that can allocate.
  struct RecordView {
    uint32_t* words;
    uint32_t shape;
  };
  RecordView record_view(Value obj) const;
  struct RecordSpace {
    uint32_t* words;
    uint32_t cursor, bound, start, shape;
  };
  RecordSpace reserve_records(const void* descriptor, size_t until_gc);
  size_t commit_records(const RecordSpace& space);
  uint32_t field_offset(Value obj, const std::string& key) const;
  bool indexed(Value array, Value key, Value& value, bool store);
  // The symbol must belong to an immutable module outliving this heap.
  bool record_slot(Value object, const std::string& name, Value& value,
                   bool store);

  Value boolean(bool x) const;
  Value string(std::string_view text);
  // Initialize every byte before publishing the value. No safepoint or
  // script invocation may occur while the buffer is being initialized.
  [[nodiscard]] std::pair<Value, std::span<char>> new_string(std::size_t bytes);
  Value number(std::string_view json_number);
  Value array();
  Value typed_array(std::string_view name, std::size_t count, Value fill = {});
  std::string_view array_type(Value v) const;
  Value object();
  Value fixed_record(const void* descriptor, std::span<const Value> values);
  Value record(std::span<const Value> key_values,
               const void* descriptor = nullptr);
  Value filled_array(std::size_t size, Value fill);
  std::size_t size(
      Value v) const;  // bytes for strings, element or pair count otherwise
  Value get(Value obj, std::string_view key) const;  // null if missing
  Value member(Value obj,
               std::string_view key) const;  // throws for a missing key
  bool has(Value obj, std::string_view key) const;
  bool erase(Value obj, std::string_view key);
  void set(Value obj, std::string_view key, Value v);
  void append_member(Value obj, Value key,
                     Value v);  // preserve JSON duplicates
  std::vector<std::string> keys(Value obj) const;
  Value key_at(Value obj, std::size_t i) const;
  Value value_at(Value obj, std::size_t i) const;
  Value at(Value array, std::size_t i) const;
  void put(Value array, std::size_t i, Value v);
  void push(Value array, Value v);
  std::int64_t as_int(Value v) const;
  std::uint64_t as_uint(Value v) const;
  double as_double(Value v) const;
  bool as_bool(Value v) const;
  // Raw bytes for String, original token for Number. Stable until collected.
  std::string_view as_string(Value v) const;

  std::size_t used() const;
  std::size_t peak() const;
  std::size_t allocations() const;
  // Explicit, non-moving collection. All live handles must be reachable here.
  void collect(std::span<const Value> roots);
};

void validate_utf8(std::string_view text);
bool valid_utf8(std::string_view text) noexcept;
Value json_parse(Heap&, std::string_view source);
// Parsed numeric tokens can share storage with an immutable script string.
Value json_parse_string(Heap&, Value source);
Value json_encode(Heap&, Value value, bool canonical);
std::string json_stringify(const Heap&, Value);
std::string json_stringify(const Heap&, Value, std::size_t max_bytes);

}  // namespace sj
