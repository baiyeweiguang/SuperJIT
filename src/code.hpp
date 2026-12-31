#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
namespace sj {
struct Loc {
  uint32_t line = 1, column = 1;
};
struct Error : std::runtime_error {
  std::string code, path;
  Loc loc;
  Error(std::string code, std::string message, Loc loc = {},
        std::string path = {})
      : std::runtime_error(message), code(code), path(path), loc(loc) {}
};
enum class Op : uint8_t {
  Null,
  True,
  False,
  Int,
  Float,
  String,  // a: module string index of clean numeric token (signed/unsigned
           // decimal, hex OK, no suffix, b=1 unsigned) or unquoted string
  Load,
  Store,
  Global,
  SetGlobal,  // a: slot, stores preserve value on stack
  Pop,
  Dup,
  Dup2,
  Swap,
  Array,
  Object,  // a count, Object consumes [key,val,...] * a
  Get,
  Set,  // obj key [value] -> value
  Field,
  SetField,  // a key string index, obj [value] -> value
  Len,
  Neg,
  Not,
  BitNot,
  Add,
  Sub,
  Mul,
  Div,
  Mod,
  Eq,
  Ne,
  Lt,
  Le,
  Gt,
  Ge,
  BitAnd,
  BitOr,
  BitXor,
  Shl,
  Shr,
  Jump,  // b: first expired local, flags: number of slots to clear (0 = none)
  JumpFalse,
  JumpTrue,  // a: absolute instruction index, conditional consumes
  Call,
  Method,  // a: dotted function name or method string index; b argc, Method
           // consumes receiver first flags=2 means b=1 and the arguments are
           // packed in an array
  Try,
  EndTry,
  Throw,   // a catch pc; catch receives error on stack
  Return,  // pops result
  Check,   // a type name string index, preserves value
  Extend,  // target source -> target (shallow, both arrays or both objects)
  Rest,  // source skip -> array suffix (integer skip) or object copy excluding
         // keys in skip
  GetOpt,    // source key -> value or nil for a missing field or element
  Function,  // b=0 linked function by name a, b=1 local lambda by function
             // index a
  Invoke,    // pop callable and b arguments
  Capture,
  SetCapture,  // access snapshot slot a of the active closure
  Construct,   // wrap a field object with module-local type a
  Provided,    // original call supplied argument a
  Native       // call module-local C signature a
};
struct Ins {
  Op op;
  uint8_t flags = 0;
  uint16_t b = 0;
  uint32_t a = 0;
};
static_assert(sizeof(Ins) == 8);
enum class Flavor : uint8_t { Plain, Async, Coroutine, Thread, Pthread };

struct Capture {
  uint32_t index;
  bool enclosing;  // true: enclosing closure, false: parent stack slot
  bool global;
};
struct Class {
  std::string name;
  std::vector<std::pair<std::string, std::string>> fields;
  std::vector<std::pair<std::string, uint32_t>> methods;
};
struct Function {
  std::string name;
  uint32_t arity = 0, locals = 0;
  bool exported = false;
  std::vector<Ins> code;
  std::vector<Loc> locs;
  // Builders and the cache codec use wide operands. Linked functions use
  // fixed-stride words and a lossless tail for uncommon large operands.
  std::vector<uint32_t> packed;
  std::vector<uint8_t> positions;
  uint32_t size = 0;
  size_t count() const { return packed.empty() ? code.size() : size; }
  Ins op(size_t pc) const {
    if (packed.empty()) return code[pc];
    uint32_t x = packed[pc];
    if ((x & 255) == 255) {
      auto off = x >> 8;
      auto h = packed[off];
      return {Op(h & 255), uint8_t(h >> 8), uint16_t(h >> 16), packed[off + 1]};
    }
    return {Op(x & 255), uint8_t((x >> 8) & 3), uint16_t((x >> 10) & 63),
            x >> 16};
  }
  void freeze();
  Loc location(size_t pc) const;
  uint32_t min_arity = 0;
  Flavor flavor = Flavor::Plain;
  std::vector<Capture> captures;
  bool variadic = false;  // arity includes the final rest slot
};
struct Import {
  std::string path, name, alias;
  Loc loc;
};  // empty name imports a namespace, empty alias also brings its exports into
    // scope
enum class CType : uint8_t {
  Void,
  I8,
  U8,
  I16,
  U16,
  I32,
  U32,
  I64,
  U64,
  F32,
  F64,
  Bool,
  CStr,
  Ptr,
  Struct
};
inline constexpr std::string_view c_names[] = {
    "void", "i8",  "u8",  "i16", "u16",  "i32",  "u32",
    "i64",  "u64", "f32", "f64", "bool", "cstr", "ptr"};
struct Foreign {
  std::string library, symbol;
  std::vector<CType> params;
  std::vector<std::string>
      records;  // Declared class for each struct-pointer parameter
  CType result = CType::Void;
};
struct Module {
  std::string path;
  std::vector<std::string> strings;
  std::vector<Function> functions;  // [0] top-level
  std::vector<Import> imports;
  std::vector<Class> classes;
  std::vector<Foreign> foreign;
  std::vector<std::string> globals;        // names in index order
  std::vector<uint32_t> exported_globals;  // indices of public module bindings
};
Module compile(std::string_view source, const std::string& path);
}  // namespace sj
