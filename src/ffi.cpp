#include "ffi.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

#include "functions.hpp"
#include "imports.hpp"

// Optional full ABI dispatcher. Library symbols are resolved on demand, so
// enabling the headers does not introduce a load-time dependency.
#if __has_include(<ffi.h>) && !defined(SJ_NO_LIBFFI)
#include <ffi.h>
#define SJ_HAS_LIBFFI
#elif __has_include(<ffi/ffi.h>) && !defined(SJ_NO_LIBFFI)
#include <ffi/ffi.h>
#define SJ_HAS_LIBFFI
#endif

namespace sj {
namespace {
using C = CType;
using std::string;
[[noreturn]] void fail(Text msg) { throw ValueError("E_FFI", string(msg)); }
struct alignas(16) Slot {
  std::byte data[16]{};
  template <class T>
  void set(T n) {
    std::memcpy(data, &n, sizeof(n));
  }
  template <class T>
  T get() const {
    T n;
    std::memcpy(&n, data, sizeof(n));
    return n;
  }
};

template <class T>
T checked(Heap& h, Value v) {
  auto n = [&] {
    if constexpr (std::is_unsigned_v<T>)
      return h.as_uint(v);
    else
      return h.as_int(v);
  }();
  if (n < std::numeric_limits<T>::min() || n > std::numeric_limits<T>::max())
    throw ValueError("E_RANGE",
                     "foreign argument is outside the declared integer range");
  return T(n);
}
void encode(Heap& h, C t, Value v, Slot& out, string& storage) {
  switch (t) {
    case C::I8:
      out.set(checked<int8_t>(h, v));
      break;
    case C::U8:
      out.set(checked<uint8_t>(h, v));
      break;
    case C::I16:
      out.set(checked<int16_t>(h, v));
      break;
    case C::U16:
      out.set(checked<uint16_t>(h, v));
      break;
    case C::I32:
      out.set(checked<int32_t>(h, v));
      break;
    case C::U32:
      out.set(checked<uint32_t>(h, v));
      break;
    case C::I64:
      out.set(h.as_int(v));
      break;
    case C::U64:
      out.set(h.as_uint(v));
      break;
    case C::F32: {
      auto d = h.as_double(v);
      if (std::abs(d) > std::numeric_limits<float>::max())
        throw ValueError("E_RANGE", "foreign f32 argument overflow");
      out.set(float(d));
      break;
    }
    case C::F64:
      out.set(h.as_double(v));
      break;
    case C::Bool:
      out.set(h.as_bool(v));
      break;
    case C::CStr: {
      if (h.kind(v) != Kind::String) fail("cstr argument must be a string");
      auto s = h.as_string(v);
      if (s.find('\0') != Text::npos) fail("embedded NUL in C string");
      storage = s;
      out.set(storage.c_str());
      break;
    }
    default:
      fail("invalid argument type");
  }
}
Value decode(Heap& h, C type, const Slot& out) {
  switch (type) {
    case C::Ptr:
    case C::Struct:
      fail("unsupported native return");
    case C::Void:
      return {};
    case C::I8:
      return h.typed_integer("i8", out.get<int8_t>());
    case C::U8:
      return h.typed_integer("u8", out.get<uint8_t>());
    case C::I16:
      return h.typed_integer("i16", out.get<int16_t>());
    case C::U16:
      return h.typed_integer("u16", out.get<uint16_t>());
    case C::I32:
      return h.typed_integer("i32", out.get<int32_t>());
    case C::U32:
      return h.typed_integer("u32", out.get<uint32_t>());
    case C::I64:
      return h.typed_integer("i64", out.get<int64_t>());
    case C::U64:
      return h.uinteger(out.get<uint64_t>());
    case C::F32:
      return h.real32(out.get<float>());
    case C::F64:
      return h.real(out.get<double>());
    case C::Bool:
      return h.boolean(out.get<bool>());
    case C::CStr: {
      auto p = out.get<const char*>();
      if (!p) return {};
      constexpr size_t max_bytes = 4 * 1024 * 1024;
      auto n = strnlen(p, max_bytes + 1);
      if (n > max_bytes) fail("C string result exceeds limit");
      Text s(p, n);
      validate_utf8(s);
      return h.string(s);
    }
  }
  fail("unknown return type");
}

struct Call {
  std::array<Slot, 8> args{};
  Slot result{};
  // No untyped varargs or integer-register approximation. Every fallback
  // below casts to the precise prototype selected from the declaration.
  template <class R, class... A, size_t... I>
  void run(void* symbol, std::index_sequence<I...>) {
    auto fn = reinterpret_cast<R (*)(A...)>(symbol);
    if constexpr (std::is_void_v<R>)
      fn(args[I].get<A>()...);
    else
      result.set(fn(args[I].get<A>()...));
  }
  template <class R, class... A>
  void typed(void* sym) {
    run<R, A...>(sym, std::index_sequence_for<A...>{});
  }
  template <class R>
  void uniform(void* sym, size_t n) {
    switch (n) {
      case 0:
        return typed<R>(sym);
      case 1:
        return typed<R, R>(sym);
      case 2:
        return typed<R, R, R>(sym);
      default:
        fail("signature needs libffi");
    }
  }
  void portable(void* sym, const Foreign& f) {
    auto& p = f.params;
    auto r = f.result;
    auto n = p.size();
    if (n == 1 && p[0] == C::CStr) {
      if (r == C::U64) return typed<uint64_t, const char*>(sym);
      if (r == C::I32) return typed<int32_t, const char*>(sym);
      if (r == C::F64) return typed<double, const char*>(sym);
      if (r == C::Void) return typed<void, const char*>(sym);
    }
    if (n == 2 && p[0] == C::CStr && p[1] == C::CStr && r == C::I32)
      return typed<int32_t, const char*, const char*>(sym);
    if (n == 1 && p[0] == C::I32) {
      if (r == C::I64) return typed<int64_t, int32_t>(sym);
      if (r == C::F64) return typed<double, int32_t>(sym);
      if (r == C::Void) return typed<void, int32_t>(sym);
    }
    for (auto arg : p)
      if (arg != r) fail("mixed C signature needs libffi");
    switch (r) {
      case C::Void:
        return typed<void>(sym);
      case C::I8:
        return uniform<int8_t>(sym, n);
      case C::U8:
        return uniform<uint8_t>(sym, n);
      case C::I16:
        return uniform<int16_t>(sym, n);
      case C::U16:
        return uniform<uint16_t>(sym, n);
      case C::I32:
        return uniform<int32_t>(sym, n);
      case C::U32:
        return uniform<uint32_t>(sym, n);
      case C::I64:
        return uniform<int64_t>(sym, n);
      case C::U64:
        return uniform<uint64_t>(sym, n);
      case C::F32:
        return uniform<float>(sym, n);
      case C::F64:
        return uniform<double>(sym, n);
      case C::Bool:
        return uniform<bool>(sym, n);
      case C::CStr:
        return uniform<const char*>(sym, n);
      case C::Ptr:
      case C::Struct:
        fail("pointer signatures need libffi");
    }
    fail("signature needs libffi");
  }
#ifdef SJ_HAS_LIBFFI
  void dynamic(void* library, void* sym, const Foreign& f) {
    auto prep = reinterpret_cast<decltype(&ffi_prep_cif)>(
        dlsym(library, "ffi_prep_cif"));
    auto call =
        reinterpret_cast<decltype(&ffi_call)>(dlsym(library, "ffi_call"));
    if (!prep || !call) fail("libffi dispatcher unavailable");
    auto resolve = [&](C type) {
      static constexpr const char* names[] = {
          "ffi_type_void",    "ffi_type_sint8",   "ffi_type_uint8",
          "ffi_type_sint16",  "ffi_type_uint16",  "ffi_type_sint32",
          "ffi_type_uint32",  "ffi_type_sint64",  "ffi_type_uint64",
          "ffi_type_float",   "ffi_type_double",  "ffi_type_uint8",
          "ffi_type_pointer", "ffi_type_pointer", "ffi_type_pointer"};
      auto t = static_cast<ffi_type*>(dlsym(library, names[unsigned(type)]));
      if (!t) fail("libffi argument type unavailable");
      return t;
    };
    std::array<ffi_type*, 8> types{};
    std::array<void*, 8> values{};
    for (size_t i = 0; i < f.params.size(); i++) {
      types[i] = resolve(f.params[i]);
      values[i] = args[i].data;
    }
    ffi_cif cif{};
    auto rt = resolve(f.result);
    if (prep(&cif, FFI_DEFAULT_ABI, f.params.size(), rt, types.data()) !=
        FFI_OK)
      fail("unsupported native signature");
    call(&cif, reinterpret_cast<void (*)()>(sym), result.data, values.data());
    // libffi widens a narrow integer return to ffi_arg. Normalize before
    // reading its declared representation on either endian.
    if ((f.result >= C::I8 && f.result <= C::U64) || f.result == C::Bool) {
      auto word = result.get<ffi_arg>();
      if (rt->size == 1)
        result.set(uint8_t(word));
      else if (rt->size == 2)
        result.set(uint16_t(word));
      else if (rt->size == 4)
        result.set(uint32_t(word));
    }
  }
#endif
};
}  // namespace

struct ForeignState {
  std::map<string, void*> handles;
  std::map<const Foreign*, void*> symbols;
#ifdef SJ_HAS_LIBFFI
#ifdef __APPLE__
  void* dispatcher = dlopen("/usr/lib/libffi.dylib", RTLD_NOW | RTLD_LOCAL);
#else
  void* dispatcher = dlopen("libffi.so.8", RTLD_NOW | RTLD_LOCAL);
#endif
#endif
  ~ForeignState() {
    for (auto& [_, lib] : handles)
      if (lib) dlclose(lib);
#ifdef SJ_HAS_LIBFFI
    if (dispatcher) dlclose(dispatcher);
#endif
  }
  void invoke(Runtime& rt, const Foreign& f, Call& call) {
    void*& sym = symbols[&f];
    if (!sym) {
      auto path = f.library;
      if (path == "c")
        path.clear();
      else if (path == "m") {
#ifdef __APPLE__
        path = "/usr/lib/libSystem.B.dylib";
#else
        path = "libm.so.6";
#endif
      } else if (!path.empty()) {
        path = rt.cfg.resolve(canonical(rt.cfg.resolve(path, rt.cfg.root)),
                              rt.cfg.root);
      }
      auto& handle = handles[path];
      if (!handle)
        handle = dlopen(path.empty() ? nullptr : path.c_str(),
                        RTLD_NOW | RTLD_LOCAL);
      if (!handle) fail("library unavailable");
      sym = dlsym(handle, f.symbol.c_str());
      if (!sym) fail("unknown C symbol " + f.symbol);
    }
#ifdef SJ_HAS_LIBFFI
    if (dispatcher) return call.dynamic(dispatcher, sym, f);
#endif
    call.portable(sym, f);
  }
};

namespace {
// C layout is computed from native sizeof/alignof. A record passed twice
// must alias in native code. Embedded records occupy their parent's memory.
struct Layout {
  size_t size, align;
};
template <class T>
constexpr Layout shape() {
  return {sizeof(T), alignof(T)};
}
constexpr Layout layouts[] = {{0, 1},
                              shape<int8_t>(),
                              shape<uint8_t>(),
                              shape<int16_t>(),
                              shape<uint16_t>(),
                              shape<int32_t>(),
                              shape<uint32_t>(),
                              shape<int64_t>(),
                              shape<uint64_t>(),
                              shape<float>(),
                              shape<double>(),
                              shape<bool>()};
size_t aligned(size_t n, size_t a) { return (n + a - 1) / a * a; }
struct Leaf {
  Value object;
  Text field;
  C type;
  size_t offset;
};
struct Record {
  Text name;
  std::vector<Leaf> leaves;
  std::vector<std::byte> bytes;
  void pack(Heap& h) {
    for (auto& l : leaves) {
      Slot slot{};
      string scratch;
      encode(h, l.type, h.member(l.object, l.field), slot, scratch);
      std::memcpy(bytes.data() + l.offset, slot.data,
                  layouts[unsigned(l.type)].size);
    }
  }
  void copy_back(Heap& h) {
    for (auto& l : leaves) {
      Slot slot{};
      auto size = layouts[unsigned(l.type)].size;
      std::memcpy(slot.data, bytes.data() + l.offset, size);
      if (l.type == C::Bool && slot.get<uint8_t>() > 1)
        fail("invalid native boolean");
      h.set(l.object, l.field, decode(h, l.type, slot));
    }
  }
};
}  // namespace
Value foreign_call(Runtime& rt, const Foreign& f, Args a,
                   const Module& module) {
  rt.authorize("ffi");
  if (a.size() != f.params.size() || a.size() > 8)
    throw ValueError("E_ARITY", "wrong foreign argument count");
  auto& h = rt.h;
  // Allocation is handled by the same checked table as raw_slice. The
  // script receives a region token, never a native address.
  if (f.symbol == "malloc" || f.symbol == "free") {
    auto n = h.as_uint(a[0]);
    rt.effect("ffi", f.symbol, "started");
    Value result{};
    try {
      if (f.symbol == "malloc") {
        if (n > SIZE_MAX) fail("allocation too large");
        result = h.uinteger(h.raw_address(h.raw_alloc(Num::U8, n)));
      } else if (n) {
        if (uint32_t(n) != 0)
          fail("free needs the base of a managed allocation");
        h.raw_free(h.raw_from(Num::U8, n));
      }
    } catch (...) {
      rt.effect("ffi", f.symbol, "unknown");
      throw;
    }
    rt.effect("ffi", f.symbol, "completed");
    return result;
  }
  Call call{};
  std::array<string, 8> strings;
  std::map<uint32_t, Record> records;
  Heap::ByteLease lease;
  for (size_t i = 0; i < a.size(); ++i) {
    if (f.params[i] == C::Ptr) {
      if (i + 1 == a.size() || f.params[i + 1] < C::I8 ||
          f.params[i + 1] > C::U64)
        fail("ptr needs a following integer byte count");
      lease = h.borrow_bytes(a[i]);
      if (h.as_uint(a[i + 1]) > lease.size())
        throw ValueError("E_BOUNDS", "C byte count exceeds borrowed buffer");
      call.args[i].set(lease.data());
    } else if (f.params[i] == C::Struct) {
      auto& rec = records[a[i].bits];
      auto name = Text(f.records.at(i));
      if (rec.bytes.empty()) {
        rec.name = name;
        auto visit = [&](auto&& self, Value v, Text type,
                         unsigned depth) -> Layout {
          if (depth >= 32 || rec.leaves.size() >= 16384)
            fail("C record layout limit exceeded");
          if (h.opaque_kind(v) != instance_kind)
            fail("expected extern struct " + string(type));
          auto payload = h.payload(v);
          auto& owner = rt.owner(payload).unit->module;
          auto& cls = owner.classes.at(h.as_uint(h.at(payload, 1)));
          if (&owner != &module || cls.name != type)
            fail("expected extern struct " + string(type));
          auto fields = rt.fields_of(v);
          Layout layout{0, 1};
          for (auto& [key, t] : cls.fields) {
            if (rec.leaves.size() >= 16384)
              fail("C record layout limit exceeded");
            auto first = rec.leaves.size();
            auto end = c_names + std::size(layouts);
            auto it = std::find(c_names + 1, end, t);
            Layout part;
            if (it == end)
              part = self(self, h.member(fields, key), t, depth + 1);
            else {
              part = layouts[it - c_names];
              rec.leaves.push_back({fields, key, C(it - c_names), 0});
            }
            auto base = aligned(layout.size, part.align);
            for (size_t j = first; j < rec.leaves.size(); ++j)
              rec.leaves[j].offset += base;
            layout = {base + part.size, std::max(layout.align, part.align)};
          }
          layout.size = aligned(layout.size, layout.align);
          return layout;
        };
        auto layout = visit(visit, a[i], name, 0);
        rec.bytes.resize(layout.size);
        rec.pack(h);
      } else if (rec.name != name)
        fail("wrong struct alias");
      call.args[i].set(rec.bytes.data());
    } else
      encode(h, f.params[i], a[i], call.args[i], strings[i]);
  }
  rt.effect("ffi", f.symbol, "started");
  try {
    if (!rt.foreign_state) rt.foreign_state = std::make_shared<ForeignState>();
    rt.foreign_state->invoke(rt, f, call);
    lease = {};
  } catch (...) {
    rt.effect("ffi", f.symbol, "unknown");
    throw;
  }
  rt.effect("ffi", f.symbol, "completed");
  for (auto& [_, rec] : records) rec.copy_back(h);
  return decode(h, f.result, call.result);
}
}  // namespace sj
