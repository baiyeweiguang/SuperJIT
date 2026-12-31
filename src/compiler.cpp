#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "numtype.hpp"
#include "parse_number.hpp"
#include "parser.hpp"

namespace sj::front {

// A pending reference leaves its receiver (and index) on the operand stack.
// It becomes a read or a write only after the next operator is known.
enum class Ref { Value, Local, Global, Capture, Field, Index };
struct Expr {
  Loc loc;
  Text type{};
  Ref ref = Ref::Value;
  uint32_t slot = 0;
  bool readonly = false;
  // Hints reject provable conflicts without inserting checks into hot code.
  Text inferred{};
  uint32_t shape = 0;
  bool fractional_literal = false;
};

struct Binding {
  Text name;
  Expr expr;
};

struct Loop {
  uint32_t next;
  unsigned handlers;
  std::vector<uint32_t> breaks;
  uint32_t first_local;
};

struct Infix {
  int precedence;
  Op op;
};

static Infix infix(Text op) {
  // Precedences 1 and 2 are reserved for assignment and the conditional.
  if (op == "||") return {3, Op::JumpTrue};
  if (op == "&&") return {4, Op::JumpFalse};
  if (op == "|") return {5, Op::BitOr};
  if (op == "^") return {6, Op::BitXor};
  if (op == "&") return {7, Op::BitAnd};
  if (op == "==" || op == "===") return {8, Op::Eq};
  if (op == "!=" || op == "!==") return {8, Op::Ne};
  if (op == "<") return {9, Op::Lt};
  if (op == "<=") return {9, Op::Le};
  if (op == ">") return {9, Op::Gt};
  if (op == ">=") return {9, Op::Ge};
  if (op == "<<") return {10, Op::Shl};
  if (op == ">>") return {10, Op::Shr};
  if (op == "+") return {11, Op::Add};
  if (op == "-") return {11, Op::Sub};
  if (op == "*") return {12, Op::Mul};
  if (op == "/") return {12, Op::Div};
  if (op == "%") return {12, Op::Mod};
  return {0, Op::Null};
}

static bool assignment(Text op) {
  return op == "=" || (op.size() == 2 && op[1] == '=' &&
                       Text("+-*/%&|^").find(op[0]) != Text::npos);
}

static bool numeric(Text t) {
  return num_type(t) != Num::Invalid || t == "number";
}

static Flavor flavor_of(Text name) {
  if (name == "async") return Flavor::Async;
  if (name == "coroutine") return Flavor::Coroutine;
  if (name == "thread") return Flavor::Thread;
  if (name == "pthread") return Flavor::Pthread;
  return Flavor::Plain;
}

class Parser {
  Lexer lexer;
  Token tok;
  uint32_t last_line = 1;
  Module module;
  uint32_t fid = 0;
  // The module owns the bytes. IDs survive vector growth, including moves
  // of short strings whose data lives inside the string object.
  std::vector<uint32_t> pool;
  std::unordered_set<std::string> names;
  std::unordered_map<std::string, Expr> globals;
  std::vector<Binding> locals;
  std::vector<size_t> scopes;
  std::vector<Loop> loops;
  unsigned nesting = 0, handlers = 0;
  Text return_type{};
  std::string prefix;
  bool allow_uint_literal = false;
  bool exporting_globals = false;
  // Type names are views into source or this pool, never into a resizable
  // vector.
  std::unordered_set<std::string> types;
  std::unordered_set<std::string> records;
  using Shape = std::vector<std::pair<uint32_t, Text>>;
  std::vector<Shape> shapes;
  std::unordered_map<std::string, Text> aliases;
  // Only use signatures already in scope. Indirect, imported and spread
  // calls retain the ordinary argument checks in the callee.
  struct Signature {
    std::vector<Text> parameters;
    Text result{};
  };
  std::unordered_map<std::string, Signature> signatures;
  struct Enclosing {
    uint32_t fid;
    std::vector<Binding> locals;
    std::vector<size_t> scopes;
    std::vector<Loop> loops;
    unsigned handlers;
    Text return_type;
    bool allow_uint;
  };
  std::vector<Enclosing> outer;
  std::unordered_map<uint32_t, std::string> function_scope;
  Text stable(std::string name) { return *types.insert(std::move(name)).first; }

  struct Depth {
    Parser& p;
    explicit Depth(Parser& parser) : p(parser) {
      if (++p.nesting > 192)
        error(p.tok.loc, "source nesting limit exceeded", "E_LIMIT");
    }
    ~Depth() { --p.nesting; }
  };

  Function& fn() { return module.functions[fid]; }
  uint32_t pc() { return static_cast<uint32_t>(fn().code.size()); }
  uint32_t emit(Op op, Loc pos, uint32_t a = 0, uint16_t b = 0) {
    uint32_t i = pc();
    fn().code.push_back(Ins{op, 0, b, a});
    fn().locs.push_back(pos);
    return i;
  }
  void patch(uint32_t at) { fn().code[at].a = pc(); }
  uint32_t intern(Text s) {
    auto& strings = module.strings;
    const auto id = uint32_t(strings.size());
    if (id < 8) {
      for (uint32_t i = 0; i < id; ++i)
        if (strings[i] == s) return i;
    } else {
      // Powers of two, triangular probing and at least 25% empty slots.
      auto slot = [&](Text text) -> uint32_t& {
        auto mask = pool.size() - 1;
        auto n = std::hash<Text>{}(text)&mask;
        for (size_t step = 1; pool[n] && strings[pool[n] - 1] != text; ++step)
          n = (n + step) & mask;
        return pool[n];
      };
      if (id >= pool.size() * 3 / 4) {
        pool.assign(pool.empty() ? 16 : pool.size() * 2, 0);
        for (uint32_t i = 0; i < id; ++i) slot(strings[i]) = i + 1;
      }
      auto& index = slot(s);
      if (index) return index - 1;
      index = id + 1;
    }
    strings.emplace_back(s);
    return id;
  }
  Token take() {
    Token prior = tok;
    last_line = tok.loc.line;
    tok = lexer.next();
    return prior;
  }
  bool accept(Text text) {
    if (tok.text != text) return false;
    take();
    return true;
  }
  void need(Text text) {
    if (!accept(text)) error(tok.loc, "expected '" + std::string(text) + "'");
  }
  Token name() {
    if (tok.kind != Kind::Name) error(tok.loc, "expected identifier");
    return take();
  }
  Token binding_name() {
    Token n = name();
    static constexpr Text reserved[] = {
        "fn",    "function", "let",    "const", "return",   "for",  "foreach",
        "if",    "else",     "while",  "break", "continue", "try",  "catch",
        "throw", "import",   "export", "null",  "nil",      "true", "false"};
    for (auto word : reserved)
      if (n.text == word)
        error(n.loc, "reserved identifier '" + std::string(n.text) + "'");
    return n;
  }
  void terminator() {
    if (!accept(";") && tok.kind != Kind::End && tok.text != "}" &&
        last_line == tok.loc.line)
      error(tok.loc, "expected ';' or a line break");
  }

  void close_generic() {
    if (tok.text == ">>" || tok.text == ">=") {
      tok.text.remove_prefix(1);
      ++tok.loc.column;
    } else
      need(">");
  }
  Text wrap_type(char wrapper, Text type) {
    if (type.find_first_not_of("[?") >= 192)
      error(tok.loc, "type nesting limit exceeded", "E_LIMIT");
    return stable(wrapper + std::string(type));
  }
  Text array_of(Text type) {
    if (type.empty()) return "array";
    return wrap_type('[', type);
  }
  Text type_ref() {
    Depth guard(*this);
    bool optional = accept("?");
    Text type;
    if (accept("[")) {
      type = array_of(type_ref());
      need("]");
    } else {
      if (tok.text == "struct" || tok.text == "class") take();
      auto start = name();
      std::string id(start.text);
      while (accept(".")) {
        id += ".";
        id += name().text;
      }
      Text t = id;
      if (t == "any" || t == "unknown")
        type = {};
      else if (t == "boolean")
        type = "bool";
      else if (t == "void" || t == "null")
        type = "nil";
      else if (t == "float" || t == "double")
        type = "f64";
      else if (t == "str")
        type = "string";
      else if (t == "map")
        type = "object";
      else if (t == "optional") {
        need("<");
        type = type_ref();
        close_generic();
        if (!type.empty() && !type.starts_with("?"))
          type = wrap_type('?', type);
      } else if (t == "Array" || t == "array" || t == "task" ||
                 t == "coroutine" || t == "raw_ptr" || t == "raw_slice" ||
                 t == "raw_memory_ptr" || t == "raw_memory_slice") {
        bool task = t == "task" || t == "coroutine";
        type = task ? stable(id) : "array";
        bool raw = t.starts_with("raw_");
        if (raw) type = t.ends_with("_slice") ? "raw_slice" : "raw_ptr";
        if (accept("<")) {
          auto arg = type_ref();
          if (t == "Array" || t == "array") type = array_of(arg);
          if (raw) {
            if (!numeric(arg) || arg == "number")
              error(start.loc, "expected raw element type", "E_TYPE");
            type = stable(std::string(type) + "<" + std::string(arg) + ">");
          }
          close_generic();
        }
      } else if (t.ends_with("_array"))
        type = stable(id);
      else if (t == "bool" || numeric(t) || t == "string" || t == "object" ||
               t == "nil" || t == "function" || t == "regex")
        type = stable(id);
      else {
        auto alias = aliases.find(prefix + id);
        if (alias == aliases.end()) alias = aliases.find(id);
        if (alias == aliases.end())
          error(start.loc, "unknown type '" + id + "'", "E_TYPE");
        type = alias->second;
      }
    }
    while (accept("[")) {
      need("]");
      type = array_of(type);
    }
    if (optional && !type.empty() && !type.starts_with("?"))
      type = wrap_type('?', type);
    return type;
  }
  Text annotation() {
    if (!accept(":") && !accept("->")) return {};
    return type_ref();
  }
  void check(Text expected, Text actual, Loc pos, bool runtime = true) {
    if (expected.empty()) return;
    Text base = expected;
    if (base.starts_with('?')) {
      if (actual == "nil") return;
      base.remove_prefix(1);
    }
    // Preserve known element widths until the comparison has been made.
    // A generic array or a dynamically produced value still needs a VM check.
    if (!handlers && !actual.starts_with('?')) {
      bool arrays = base.ends_with("_array") && actual.ends_with("_array") &&
                    element_type(base) != element_type(actual);
      bool regions =
          base.starts_with("raw_") && actual.starts_with("raw_") &&
          base.find('<') != Text::npos && actual.find('<') != Text::npos &&
          base.substr(base.find('<')) != actual.substr(actual.find('<'));
      if (arrays || regions)
        error(pos,
              "expected " + std::string(expected) + ", got " +
                  std::string(actual),
              "E_TYPE");
    }
    auto container = [](Text s) {
      return s.starts_with('[') || s.ends_with("_array") ||
             s.starts_with("raw_");
    };
    if (container(base)) base = "array";
    if (actual.starts_with('?')) actual.remove_prefix(1);
    if (container(actual)) actual = "array";
    if (!actual.empty() && base != actual &&
        !(numeric(base) && numeric(actual)))
      error(
          pos,
          "expected " + std::string(expected) + ", got " + std::string(actual),
          "E_TYPE");
    if (runtime) emit(Op::Check, pos, intern(expected));
  }
  void unique(const std::string& id, Loc pos) {
    if (!names.insert(id).second)
      error(pos, "duplicate name '" + id + "'", "E_NAME");
  }
  uint32_t slot() {
    if (fn().locals >= 65535) error(tok.loc, "too many local slots", "E_LIMIT");
    return fn().locals++;
  }
  void enter() { scopes.push_back(locals.size()); }
  void leave() {
    locals.resize(scopes.back());
    scopes.pop_back();
  }
  Expr define(Token id, Text type, bool readonly, uint32_t param = UINT32_MAX) {
    if (scopes.empty() && fid == 0) {
      auto full = prefix + std::string(id.text);
      unique(full, id.loc);
      Expr v{id.loc, type, Ref::Global,
             static_cast<uint32_t>(module.globals.size()), readonly};
      module.globals.emplace_back(full);
      if (exporting_globals) module.exported_globals.push_back(v.slot);
      globals.emplace(full, v);
      return v;
    }
    for (size_t i = scopes.back(); i < locals.size(); ++i)
      if (locals[i].name == id.text)
        error(id.loc, "duplicate local '" + std::string(id.text) + "'",
              "E_NAME");
    Expr v{id.loc, type, Ref::Local, param == UINT32_MAX ? slot() : param,
           readonly};
    locals.push_back({id.text, v});
    return v;
  }
  Expr capture(Expr binding, size_t level, Loc at) {
    // Thread an outer reference through every intervening closure.
    // Each intervening capture is added once even for deep nesting.
    for (size_t i = level + 1; i <= outer.size(); ++i) {
      auto& captures =
          module.functions[i == outer.size() ? fid : outer[i].fid].captures;
      bool enclosing = binding.ref == Ref::Capture;
      bool global = binding.ref == Ref::Global;
      auto it = std::find_if(captures.begin(), captures.end(), [&](auto& c) {
        return c.index == binding.slot && c.enclosing == enclosing &&
               c.global == global;
      });
      auto slot = uint32_t(it - captures.begin());
      if (it == captures.end())
        captures.push_back({binding.slot, enclosing, global});
      binding.ref = Ref::Capture;
      binding.slot = slot;
    }
    binding.loc = at;
    return binding;
  }
  Expr resolve(Token n) {
    for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
      if (it->name == n.text) {
        Expr v = it->expr;
        v.loc = n.loc;
        return v;
      }
    }
    for (size_t level = outer.size(); level-- > 0;) {
      auto& bindings = outer[level].locals;
      for (auto it = bindings.rbegin(); it != bindings.rend(); ++it)
        if (it->name == n.text) return capture(it->expr, level, n.loc);
    }
    std::string id(n.text);
    auto it = globals.find(prefix + id);
    if (!prefix.empty() && it == globals.end()) it = globals.find(id);
    if (it != globals.end()) {
      Expr v = it->second;
      if (!outer.empty() && fn().name.starts_with("<lambda") &&
          it->first == id && id != "input") {
        size_t first = outer.size() - 1;
        while (first > 0 &&
               module.functions[outer[first].fid].name.starts_with("<lambda"))
          --first;
        return capture(v, first, n.loc);
      }
      v.loc = n.loc;
      return v;
    }
    if (n.text == "input") {
      Expr v{n.loc,
             {},
             Ref::Global,
             static_cast<uint32_t>(module.globals.size()),
             true};
      unique(id, n.loc);
      module.globals.emplace_back(id);
      globals.emplace(id, v);
      return v;
    }
    return {n.loc};
  }

  Expr read(Expr e, bool retain = false) {
    switch (e.ref) {
      case Ref::Local:
        emit(Op::Load, e.loc, e.slot);
        break;
      case Ref::Capture:
        emit(Op::Capture, e.loc, e.slot);
        break;
      case Ref::Global:
        emit(Op::Global, e.loc, e.slot);
        break;
      case Ref::Index:
        if (retain) emit(Op::Dup2, e.loc);
        emit(Op::Get, e.loc);
        break;
      case Ref::Field:
        if (retain) emit(Op::Dup, e.loc);
        emit(Op::Field, e.loc, e.slot);
        break;
      case Ref::Value:
        break;
    }
    Expr out{e.loc, e.type.empty() ? e.inferred : e.type};
    out.shape = e.shape;
    out.fractional_literal = e.fractional_literal;
    return out;
  }
  void store(Expr v, Text type, bool initializing = false) {
    if (v.readonly && !initializing)
      error(v.loc, "cannot assign to const binding", "E_TYPE");
    if (!v.type.empty())
      check(v.type, type, v.loc);
    else if (!initializing && !v.inferred.empty() && type != "nil")
      check(v.inferred, type, v.loc, false);
    switch (v.ref) {
      case Ref::Local:
        emit(Op::Store, v.loc, v.slot);
        break;
      case Ref::Capture:
        emit(Op::SetCapture, v.loc, v.slot);
        break;
      case Ref::Global:
        emit(Op::SetGlobal, v.loc, v.slot);
        break;
      case Ref::Index:
        emit(Op::Set, v.loc);
        break;
      case Ref::Field:
        emit(Op::SetField, v.loc, v.slot);
        break;
      case Ref::Value:
        error(v.loc, "invalid assignment target");
    }
  }
  void init(Expr e, Text type = {}) {
    store(e, type, true);
    emit(Op::Pop, e.loc);
  }

  Expr number(Token t, bool negative = false) {
    Text s = t.text;
    int base = 10;
    if (s.starts_with("0x") || s.starts_with("0X"))
      base = 16;
    else if (s.starts_with("0b") || s.starts_with("0B"))
      base = 2;
    if (base != 10) s.remove_prefix(2);
    Num type = Num::Int;
    for (unsigned k = 1; k < unsigned(Num::Invalid); ++k) {
      if (base != 10 && Num(k) >= Num::F32) continue;
      if (s.ends_with(number_names[k])) {
        s.remove_suffix(number_names[k].size());
        type = Num(k);
        break;
      }
    }
    if (s.empty()) error(t.loc, "missing number");
    if (type >= Num::F32 ||
        (base == 10 && s.find_first_of(".eE") != Text::npos)) {
      if (type != Num::Int && type < Num::F32)
        error(t.loc, "integer suffix on a floating-point literal", "E_TYPE");
      double value;
      auto r = number_io::from_chars(s.data(), s.data() + s.size(), value);
      if (r.ec != std::errc{} || r.ptr != s.data() + s.size() ||
          !std::isfinite(value) ||
          (type == Num::F32 && value > std::numeric_limits<float>::max()))
        error(t.loc, "invalid or out-of-range floating-point literal",
              "E_RANGE");
      std::string token = negative ? "-" : "";
      token += s;
      emit(Op::Float, t.loc, intern(token), uint16_t(type));
      Expr result{t.loc, type == Num::F32 ? "f32" : "f64"};
      if (type == Num::F32) value = static_cast<float>(value);
      // Every finite double outside this interval is already integral.
      result.fractional_literal =
          value > -0x1p52 && value < 0x1p52 &&
          value != static_cast<double>(static_cast<int64_t>(value));
      return result;
    }
    uint64_t val = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), val, base);
    bool uns = is_unsigned(type);
    unsigned bits = type == Num::Int ? 64 : num_bits(type);
    uint64_t limit = uns ? UINT64_MAX >> (64 - bits)
                         : (UINT64_MAX >> (65 - bits)) + unsigned(negative);
    if (allow_uint_literal && type == Num::Int && !negative &&
        val > INT64_MAX) {
      type = Num::U64;
      limit = UINT64_MAX;
    }
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || val > limit)
      error(t.loc, "invalid or out-of-range integer literal", "E_RANGE");
    auto token = std::to_string(val);
    if (negative && !uns && val) token.insert(0, 1, '-');
    emit(Op::Int, t.loc, intern(token), uint16_t(type));
    if (negative && uns) emit(Op::Neg, t.loc);
    return {t.loc, number_names[unsigned(type)]};
  }

  // Plain literals and calls stay flat. The first spread materializes a
  // fresh container, then each subsequent run is appended in source order.
  struct Items {
    uint32_t count = 0;
    bool spread = false;
    Text element{};
    uint32_t shape = 0;
  };
  Items items(Text close, Op make, Loc p, bool literal = false,
              const Signature* signature = nullptr, Text direct = {}) {
    Items group;
    Shape fields;
    bool dynamic_keys = false;
    std::vector<uint32_t> keys;
    auto pack = [&] {
      if (group.count || !group.spread) {
        emit(make, p, group.count);
        if (group.spread) emit(Op::Extend, p);
      }
      group.count = 0;
    };
    while (tok.text != close) {
      Loc at = tok.loc;
      if (accept("...")) {
        pack();
        group.spread = true;
        value();
        emit(Op::Extend, at);
      } else {
        if (make == Op::Array) {
          auto arg = value();
          auto type = arg.type;
          if (!handlers && !group.spread) {
            if (signature && group.count < signature->parameters.size())
              check(signature->parameters[group.count], type, arg.loc, false);
            if ((direct == "gcd" || direct == "lcm" || direct == "isqrt") &&
                arg.fractional_literal)
              error(arg.loc,
                    "expected an integer argument to " + std::string(direct),
                    "E_RANGE");
            if (direct == "len" && type.starts_with("raw_ptr<"))
              error(arg.loc, "raw_ptr has no length", "E_TYPE");
            if (direct == "json_stringify" && type.starts_with("raw_"))
              error(arg.loc, "raw handle cannot be serialized", "E_JSON");
          }
          if (literal) {
            if (!group.count)
              group.element = type;
            else if (group.element != type)
              group.element = {};
          }
        } else if (accept("[")) {
          dynamic_keys = true;
          value();
          need("]");
          need(":");
          value();
        } else {
          Token key = take();
          if (key.kind != Kind::Name && key.kind != Kind::Quoted &&
              key.kind != Kind::Number)
            error(key.loc, "expected object key");
          auto field = intern(key.kind == Kind::Quoted ? unquote(key)
                                                       : std::string(key.text));
          keys.push_back(emit(Op::String, key.loc, field));
          Text type;
          if (accept(":"))
            type = value().type;
          else if (key.kind == Kind::Name)
            type = read(variable(key)).type;
          else
            error(tok.loc, "expected ':' after key");
          if (!group.spread && !dynamic_keys) fields.emplace_back(field, type);
        }
        ++group.count;
      }
      if (!accept(",")) break;
    }
    need(close);
    if (group.spread) pack();
    if (!fields.empty() && !group.spread && !dynamic_keys) {
      std::sort(fields.begin(), fields.end());
      for (size_t i = 1; i < fields.size(); ++i)
        if (fields[i - 1].first == fields[i].first)
          error(p, "duplicate object key " + module.strings[fields[i].first],
                "E_NAME");
      if (keys.size() <= 31)
        for (auto at : keys) fn().code[at].flags = 4;
      shapes.push_back(std::move(fields));
      group.shape = uint32_t(shapes.size());
    }
    return group;
  }
  Expr call(const std::string& id, Loc p, bool method = false) {
    need("(");
    bool previous = allow_uint_literal;
    allow_uint_literal = id == "u64";
    const Signature* sig = nullptr;
    if (!method && !id.empty()) {
      auto it = signatures.find(id);
      if (it != signatures.end()) sig = &it->second;
    }
    Text direct = method || sig ? Text{} : Text(id);
    auto args = items(")", Op::Array, p, false, sig, direct);
    allow_uint_literal = previous;
    if (args.count > UINT16_MAX) error(p, "too many arguments", "E_LIMIT");
    uint16_t n = args.spread ? 1 : static_cast<uint16_t>(args.count);
    auto at = emit(id.empty() ? Op::Invoke
                   : method   ? Op::Method
                              : Op::Call,
                   p, id.empty() ? 0 : intern(id), n);
    if (args.spread) fn().code[at].flags = 2;
    if (handlers) return {p};
    if (sig) return {p, sig->result};
    if (direct.ends_with("_array") && element_type(direct) != Num::Invalid)
      return {p, stable(id)};
    if (direct.starts_with("raw_") && direct.ends_with('>')) {
      auto open = direct.find('<');
      if (open != Text::npos) {
        bool slice = direct.starts_with("raw_alloc<") ||
                     direct.starts_with("raw_slice_from_address<");
        return {p, stable(std::string(slice ? "raw_slice" : "raw_ptr") +
                          id.substr(open))};
      }
    }
    return {p};
  }

  std::string qualified(Token id) {
    std::string path(id.text);
    while (accept(".")) {
      path += '.';
      path += name().text;
    }
    if ((path == "raw_alloc" || path == "raw_null" ||
         path == "raw_ptr_from_address" || path == "raw_slice_from_address") &&
        accept("<")) {
      Text type;
      try {
        type = type_ref();
      } catch (const Error& e) {
        if (e.code != "E_TYPE") throw;
      }
      if (!numeric(type) || type == "number")
        error(id.loc, path + " element type must be a concrete numeric type",
              "E_TYPE");
      close_generic();
      path += "<" + std::string(type) + ">";
    }
    return path;
  }
  Expr variable(Token id) {
    auto e = resolve(id);
    if (e.ref != Ref::Value) return e;
    auto path = qualified(id);
    if (tok.text == "(") return call(path, id.loc);
    if (auto it = globals.find(path); it != globals.end()) {
      auto v = it->second;
      v.loc = id.loc;
      return v;
    }
    // Before linking this could be either a function or an imported
    // binding. Leave the type unknown until the VM has the module value.
    emit(Op::Function, id.loc, intern(path));
    return {id.loc};
  }

  Expr spawn(Token first) {
    auto id = name();
    auto e = resolve(id);
    if (e.ref == Ref::Value)
      emit(Op::Function, id.loc, intern(qualified(id)));
    else
      read(e);
    need("(");
    auto args = items(")", Op::Array, id.loc);
    if (!args.spread) emit(Op::Array, id.loc, args.count);
    auto builtin = first.text == "pthread" ? "pthread_spawn" : "__spawn";
    emit(Op::Call, first.loc, intern(builtin), 2);
    return {first.loc};
  }

  Expr primary() {
    Token first = tok;
    if (tok.text == "/") {
      auto [pattern, flags] = lexer.regex(first.loc);
      take();
      emit(Op::String, first.loc, intern(pattern));
      emit(Op::String, first.loc, intern(flags));
      emit(Op::Call, first.loc, intern("__regex"), 2);
      return {first.loc, "regex"};
    }
    Flavor flavor = flavor_of(tok.text);
    if (flavor != Flavor::Plain) take();
    if (accept("fn") || accept("function")) return lambda(first.loc, flavor);
    if (flavor == Flavor::Thread || flavor == Flavor::Pthread ||
        accept("spawn"))
      return spawn(first);
    if (flavor != Flavor::Plain)
      error(first.loc, "expected fn after task modifier");
    if (accept("new")) {
      auto id = name();
      auto path = qualified(id);
      if (tok.text == "(") return call(path, id.loc);
      emit(Op::Call, id.loc, intern(path));
      return {id.loc};
    }
    if (accept("(")) {
      Expr e = expression();
      need(")");
      return e;
    }
    if (accept("[") || accept("{")) {
      bool array = first.text == "[";
      Op make = array ? Op::Array : Op::Object;
      auto list = items(array ? "]" : "}", make, first.loc, true);
      if (!list.spread) {
        auto at = emit(make, first.loc, list.count);
        if (!array && list.shape && list.count <= 31) fn().code[at].flags = 4;
      }
      Expr result{first.loc,
                  array ? (list.spread ? Text("array") : array_of(list.element))
                        : Text("object")};
      result.shape = list.shape;
      return result;
    }
    if (accept("true") || accept("false")) {
      emit(first.text == "true" ? Op::True : Op::False, first.loc);
      return {first.loc, "bool"};
    }
    if (accept("nil") || accept("null")) {
      emit(Op::Null, first.loc);
      return {first.loc, "nil"};
    }
    if (tok.kind == Kind::Number) return number(take());
    if (tok.kind == Kind::Quoted) {
      emit(Op::String, first.loc, intern(unquote(take())));
      return {first.loc, "string"};
    }
    if (tok.kind == Kind::Name) return variable(take());
    error(tok.loc, "expected expression");
  }

  Expr increment(Expr e, Token op, bool postfix) {
    read(e, true);
    // The scratch slot keeps the old value above any pending index operands.
    uint32_t old = postfix ? slot() : 0;
    if (postfix) emit(Op::Store, op.loc, old);
    emit(Op::Int, op.loc, intern("1"));
    emit(op.text == "++" ? Op::Add : Op::Sub, op.loc);
    store(e, {});
    if (postfix) {
      emit(Op::Pop, op.loc);
      emit(Op::Load, op.loc, old);
    }
    return {op.loc, e.type};
  }

  Expr unary() {
    Token t = tok;
    if (accept("yield") || accept("await")) {
      Depth guard(*this);
      if (t.text == "yield") {
        if (fn().flavor == Flavor::Pthread)
          error(t.loc, "pthread function cannot use 'yield'");
        if (fid == 0) error(t.loc, "yield outside coroutine");
      }
      if (t.text == "await")
        read(unary());
      else if (tok.text == ";" || tok.text == "}")
        emit(Op::Null, t.loc);
      else
        value();
      emit(Op::Call, t.loc, intern(t.text == "yield" ? "__yield" : "__await"),
           1);
      return {t.loc};
    }
    if (accept("-") && tok.kind == Kind::Number) return number(take(), true);
    if (t.text == "-" || accept("!") || accept("~") || accept("+") ||
        accept("++") || accept("--")) {
      Depth guard(*this);
      Expr e = unary();
      if (t.text == "++" || t.text == "--") return increment(e, t, false);
      read(e);
      if (t.text != "+")
        emit(t.text == "!"   ? Op::Not
             : t.text == "~" ? Op::BitNot
                             : Op::Neg,
             t.loc);
      return {t.loc, t.text == "!" ? "bool" : e.type};
    }
    Expr e = primary();
    for (;;) {
      if (tok.text == "(") {
        read(e);
        e = call({}, tok.loc);
      } else if (tok.text == "[") {
        Loc p = take().loc;
        auto source = read(e);
        auto index = value();
        if (!handlers && index.fractional_literal &&
            (source.type == "array" || source.type == "string" ||
             source.type.starts_with('[') || source.type.ends_with("_array") ||
             source.type.starts_with("raw_")))
          error(index.loc, "expected an integer index", "E_RANGE");
        need("]");
        e = {p, {}, Ref::Index};
        if (source.type.starts_with('[')) {
          if (source.type.size() > 1 && source.type.substr(1) != "nil")
            e.inferred = source.type.substr(1);
        } else if (!handlers && source.type.ends_with("_array")) {
          auto element = element_type(source.type);
          if (element != Num::Invalid)
            e.inferred = number_names[unsigned(element)];
        } else if (!handlers && source.type.starts_with("raw_") &&
                   source.type.ends_with('>')) {
          auto pos = source.type.find('<');
          if (pos != Text::npos)
            e.inferred =
                source.type.substr(pos + 1, source.type.size() - pos - 2);
        }
      } else if (accept(".")) {
        Token prop = name();
        read(e);
        if (tok.text == "(")
          e = call(std::string(prop.text), prop.loc, true);
        else {
          auto shape = e.shape;
          e = {prop.loc, {}, Ref::Field, intern(prop.text)};
          if (shape)
            for (auto [key, type] : shapes[shape - 1])
              if (key == e.slot && type != "nil") {
                e.inferred = type;
                break;
              }
        }
      } else if (tok.text == "++" || tok.text == "--") {
        if (last_line != tok.loc.line) break;
        return increment(e, take(), true);
      } else
        break;
    }
    return e;
  }

  Expr value() { return read(expression()); }

  Expr expression(int min = 1) {
    Depth guard(*this);
    Expr left = unary();
    for (;;) {
      Token op = tok;
      if (min <= 1 && assignment(op.text)) {
        take();
        bool compound = op.text != "=";
        if (compound) read(left, true);
        auto rhs = value();
        if (compound) emit(infix(op.text.substr(0, 1)).op, op.loc);
        store(left, compound ? Text{} : rhs.type);
        return {op.loc, compound ? left.type : rhs.type};
      }
      if (min <= 2 && accept("?")) {
        read(left);
        auto no = emit(Op::JumpFalse, op.loc);
        auto yes = value();
        need(":");
        auto done = emit(Op::Jump, op.loc);
        patch(no);
        auto alt = value();
        patch(done);
        return {op.loc, yes.type == alt.type ? yes.type : Text{}};
      }
      auto [level, instruction] = infix(op.text);
      if (level < min) break;
      take();
      left = read(left);
      if (instruction == Op::JumpTrue || instruction == Op::JumpFalse) {
        emit(Op::Dup, op.loc);
        auto end = emit(instruction, op.loc);
        emit(Op::Pop, op.loc);
        Expr rhs = read(expression(level + 1));
        patch(end);
        left = {op.loc, left.type == rhs.type ? left.type : Text{}};
      } else {
        auto rhs = read(expression(level + 1));
        if (instruction >= Op::Add && instruction <= Op::Mod &&
            mixed_u64(num_type(left.type), num_type(rhs.type)))
          error(op.loc, mixed_message, "E_TYPE");
        if (!handlers && instruction >= Op::Add && instruction <= Op::Mod &&
            ((numeric(left.type) && rhs.type == "string") ||
             (numeric(rhs.type) && left.type == "string")))
          error(op.loc,
                "cannot apply " + std::string(op.text) + " to " +
                    std::string(left.type) + " and " + std::string(rhs.type),
                "E_TYPE");
        emit(instruction, op.loc);
        Text result;
        if (level == 8 || level == 9)
          result = "bool";
        else if (instruction == Op::Add && left.type == "string" &&
                 rhs.type == "string")
          result = "string";
        else if (numeric(left.type) && numeric(rhs.type))
          result = "number";
        left = {op.loc, result};
      }
    }
    return left;
  }

  // A binding pattern comes before its initializer in the source, but must
  // run afterwards. Save two lexer cursors instead of building an AST.
  struct Cursor {
    Lexer lexer;
    Token tok;
    uint32_t line;
  };
  Cursor cursor() const { return {lexer, tok, last_line}; }
  void restore(const Cursor& cur) {
    lexer = cur.lexer;
    tok = cur.tok;
    last_line = cur.line;
  }
  bool pattern() const { return tok.text == "[" || tok.text == "{"; }
  void skip_group() {
    Depth guard(*this);
    Token open = take();
    Text close = open.text == "(" ? ")" : open.text == "[" ? "]" : "}";
    while (!accept(close)) {
      if (pattern() || tok.text == "(")
        skip_group();
      else if (tok.kind == Kind::End || tok.text == "]" || tok.text == "}" ||
               tok.text == ")")
        error(tok.loc, "expected '" + std::string(close) + "'");
      else
        take();
    }
  }
  void fallback() {
    Loc p = tok.loc;
    need("=");
    emit(Op::Dup, p);
    emit(Op::Null, p);
    emit(Op::Eq, p);
    auto present = emit(Op::JumpFalse, p);
    emit(Op::Pop, p);
    value();
    patch(present);
  }
  void unpack_at(const Cursor& start, bool readonly) {
    auto after = cursor();
    restore(start);
    unpack(readonly);
    restore(after);
  }
  void bind_one(bool readonly) {
    if (pattern()) {
      auto start = cursor();
      skip_group();
      if (tok.text == "=") fallback();
      unpack_at(start, readonly);
    } else {
      auto id = binding_name();
      if (tok.text == "=") fallback();
      init(define(id, {}, readonly));
    }
  }
  void unpack(bool readonly) {
    Depth guard(*this);
    Token first = take();
    bool array = first.text == "[";
    Text end = array ? "]" : "}";
    check(array ? "array" : "object", {}, first.loc);
    std::vector<uint32_t> omitted;
    uint32_t index = 0;
    while (tok.text != end) {
      if (array && accept(",")) {
        ++index;
        continue;
      }
      Loc p = tok.loc;
      emit(Op::Dup, p);
      if (accept("...")) {
        auto id = binding_name();
        if (array)
          emit(Op::Int, p, intern(std::to_string(index)));
        else {
          for (auto key : omitted) emit(Op::String, p, key);
          emit(Op::Array, p, static_cast<uint32_t>(omitted.size()));
        }
        emit(Op::Rest, p);
        init(define(id, {}, readonly));
        if (tok.text != end) error(tok.loc, "rest binding must be last");
        break;
      }
      if (array) {
        emit(Op::Int, p, intern(std::to_string(index++)));
        emit(Op::GetOpt, p);
        bind_one(readonly);
      } else {
        Token key = tok;
        if (key.kind != Kind::Quoted && key.kind != Kind::Name)
          error(key.loc, "expected object binding");
        auto index = intern(key.kind == Kind::Quoted ? unquote(key)
                                                     : std::string(key.text));
        omitted.push_back(index);
        emit(Op::String, p, index);
        emit(Op::GetOpt, p);
        auto start = cursor();
        take();
        if (!accept(":")) restore(start);
        bind_one(readonly);
      }
      if (!accept(",")) break;
    }
    need(end);
    emit(Op::Pop, first.loc);
  }

  void declaration(Token id, Text type, bool readonly) {
    if (accept("=")) {
      if (accept("import")) {
        if (fid || !prefix.empty() || !scopes.empty() || exporting_globals ||
            !type.empty())
          error(id.loc,
                "namespace imports require an untyped top-level binding",
                "E_IMPORT");
        unique(std::string(id.text), id.loc);
        need("(");
        auto file = path();
        need(")");
        module.imports.push_back(
            {std::move(file), {}, std::string(id.text), id.loc});
        return;
      }
      auto rhs = value();
      // Keep integer width explicit when the source is a known,
      // unsuffixed int. Dynamic calls still use VM range checks.
      auto narrow = num_type(type.starts_with('?') ? type.substr(1) : type);
      if (rhs.type == "int" && narrow >= Num::I8 && narrow <= Num::U32)
        error(id.loc,
              "expected " + std::string(type) +
                  ", got int; use a width suffix or conversion",
              "E_TYPE");
      auto dest = define(id, type, readonly);
      init(dest, rhs.type);
      if (type.empty()) {
        auto& binding = dest.ref == Ref::Global
                            ? globals.at(module.globals[dest.slot])
                            : locals.back().expr;
        if (rhs.type != "nil") binding.inferred = rhs.type;
        binding.shape = rhs.shape;
      }
    } else {
      if (readonly || !type.empty()) error(id.loc, "initializer required");
      emit(Op::Null, id.loc);
      init(define(id, {}, false));
    }
  }
  void declarations(bool readonly) {
    do {
      if (pattern()) {
        auto start = cursor();
        skip_group();
        Text type = annotation();
        need("=");
        auto rhs = value();
        if (!handlers && (numeric(rhs.type) || rhs.type == "bool"))
          error(start.tok.loc,
                std::string("expected ") +
                    (start.tok.text == "{" ? "object" : "array") + ", got " +
                    std::string(rhs.type),
                "E_TYPE");
        check(type, rhs.type, start.tok.loc);
        unpack_at(start, readonly);
      } else {
        Token id = binding_name();
        declaration(id, annotation(), readonly);
      }
    } while (accept(","));
  }

  void block() {
    need("{");
    enter();
    while (tok.text != "}") statement();
    take();
    leave();
  }
  void body() {
    enter();
    statement();
    leave();
  }
  uint32_t loop_jump(Loc p, uint32_t target = 0) {
    // Slots are allocated monotonically within a function. Every slot
    // introduced in this body is out of scope at break/continue/backedge.
    // Closures capture their own values. No escaping slot is reused.
    auto first = loops.back().first_local;
    auto count = fn().locals - first;
    auto at = emit(Op::Jump, p, target);
    if (count) {
      fn().code[at].b = uint16_t(first);
      fn().code[at].flags = uint8_t(std::min(count, uint32_t(UINT8_MAX)));
    }
    return at;
  }
  void loop_body(uint32_t target, uint32_t exit, Loc p) {
    loops.push_back({target, handlers, {}, fn().locals});
    body();
    loop_jump(p, target);
    patch(exit);
    for (uint32_t jump : loops.back().breaks) patch(jump);
    loops.pop_back();
  }
  void for_each(Cursor start, Text type, bool readonly, bool parens = true) {
    auto id = start.tok;
    // Retain the iterable once. Increment before the body so that a
    // continue can target the same loop test as a normal back edge.
    Loc p = id.loc;
    Expr list{p, {}, Ref::Local, slot()};
    Expr index{p, {}, Ref::Local, slot()};
    value();
    if (parens) need(")");
    init(list);
    emit(Op::Int, p, intern("0"));
    init(index);
    auto test = pc();
    read(index);
    read(list);
    emit(Op::Len, p);
    emit(Op::Lt, p);
    auto exit = emit(Op::JumpFalse, p);
    read(list);
    read(index);
    emit(Op::Get, p);
    if (id.kind == Kind::Name)
      init(define(id, type, readonly));
    else {
      check(type, {}, p);
      unpack_at(start, readonly);
    }
    read(index);
    emit(Op::Int, p, intern("1"));
    emit(Op::Add, p);
    init(index);
    loop_body(test, exit, p);
    emit(Op::Null, p);
    init(list);
  }
  void effects() {
    do {
      auto e = value();
      emit(Op::Pop, e.loc);
    } while (accept(","));
  }
  void for_loop(Token keyword) {
    Loc p = keyword.loc;
    bool each = keyword.text == "foreach";
    bool parens = accept("(");
    enter();
    auto probe = lexer;
    if (!each && tok.kind == Kind::Name) {
      auto next = probe.next();
      each = next.text == "in" || next.text == "of";
    }
    if (each || tok.text == "let" || tok.text == "const") {
      bool readonly = accept("const");
      if (!readonly) accept("let");
      auto start = cursor();
      if (pattern())
        skip_group();
      else
        binding_name();
      Text type = annotation();
      if (accept("of") || accept("in")) {
        for_each(start, type, readonly, parens);
        leave();
        return;
      }
      if (each || !parens) error(tok.loc, "expected 'in' or 'of'");
      restore(start);
      declarations(readonly);
    } else if (!parens)
      error(tok.loc, "expected for loop header");
    else if (tok.text != ";")
      effects();
    need(";");
    auto test = pc();
    if (tok.text == ";")
      emit(Op::True, p);
    else
      value();
    need(";");
    auto exit = emit(Op::JumpFalse, p);
    auto enter_body = emit(Op::Jump, p);
    auto update = pc();
    if (tok.text != ")") effects();
    need(")");
    emit(Op::Jump, p, test);
    patch(enter_body);
    loop_body(update, exit, p);
    leave();
  }

  void try_stmt(Loc p) {
    auto trap = emit(Op::Try, p);
    ++handlers;
    block();
    --handlers;
    emit(Op::EndTry, p);
    auto done = emit(Op::Jump, p);
    patch(trap);
    need("catch");
    enter();
    if (accept("(")) {
      auto id = binding_name();
      need(")");
      init(define(id, {}, false));
    } else
      emit(Op::Pop, p);
    block();
    leave();
    patch(done);
  }

  void statement() {
    Depth guard(*this);
    Token first = tok;
    Loc p = first.loc;
    if (tok.kind == Kind::End)
      error(p, "unexpected end of input, expected a statement or '}'");
    if (accept(";")) return;
    if (tok.text == "{") return block();
    if (accept("let") || accept("const")) {
      declarations(first.text == "const");
      terminator();
      return;
    }
    if (accept("if")) {
      need("(");
      value();
      need(")");
      auto no = emit(Op::JumpFalse, p);
      body();
      if (accept("else")) {
        auto done = emit(Op::Jump, p);
        patch(no);
        body();
        patch(done);
      } else
        patch(no);
      return;
    }
    if (accept("while")) {
      need("(");
      auto test = pc();
      value();
      need(")");
      auto exit = emit(Op::JumpFalse, p);
      loop_body(test, exit, p);
      return;
    }
    if (accept("parallel")) {
      if (tok.text != "for" && tok.text != "foreach")
        error(tok.loc, "expected parallel for or foreach");
      auto keyword = take();
      if (!parallel_loop()) for_loop(keyword);
      return;
    }
    if (accept("for") || accept("foreach")) return for_loop(first);
    if (accept("try")) return try_stmt(p);
    if (accept("break") || accept("continue")) {
      if (loops.empty()) error(p, std::string(first.text) + " outside loop");
      auto& loop = loops.back();
      for (unsigned i = handlers; i > loop.handlers; --i) emit(Op::EndTry, p);
      if (first.text == "continue")
        loop_jump(p, loop.next);
      else
        loop.breaks.push_back(loop_jump(p));
    } else if (accept("return")) {
      Text type;
      if (tok.kind == Kind::End || tok.text == ";" || tok.text == "}" ||
          tok.loc.line != p.line) {
        emit(Op::Null, p);
        type = "nil";
      } else
        type = value().type;
      check(return_type, type, p);
      emit(Op::Return, p);
    } else if (accept("throw")) {
      value();
      emit(Op::Throw, p);
    } else {
      value();
      emit(Op::Pop, p);
    }
    terminator();
  }

  void finish() {
    emit(Op::Null, tok.loc);
    check(return_type, {}, tok.loc);
    emit(Op::Return, tok.loc);
  }
  // Reserve the incoming argument slots before defaults or patterns can
  // allocate locals. Commas in nested expressions do not separate parameters.
  uint32_t parameter_count() {
    auto start = cursor();
    uint32_t count = 0;
    while (tok.text != ")") {
      if (++count > UINT16_MAX)
        error(tok.loc, "too many parameters", "E_LIMIT");
      while (tok.text != "," && tok.text != ")") {
        if (tok.kind == Kind::End)
          error(tok.loc, "unterminated parameter list");
        if (pattern() || tok.text == "(")
          skip_group();
        else
          take();
      }
      accept(",");
    }
    restore(start);
    return count;
  }
  void parameters(bool receiver = false) {
    fn().locals = parameter_count() + unsigned(receiver);
    if (receiver) {
      fn().arity = fn().min_arity = 1;
      define(Token{"this", tok.loc, Kind::Name}, {}, true, 0);
    }
    while (tok.text != ")") {
      bool rest = accept("...");
      auto start = cursor();
      Token arg = tok;
      bool destructure = pattern();
      if (destructure) {
        if (rest) error(tok.loc, "expected a rest parameter name");
        skip_group();
      } else
        binding_name();
      Text type = annotation();
      auto index = fn().arity++;
      if (!rest && !type.empty() && !fn().name.starts_with('<')) {
        auto& params = signatures[fn().name].parameters;
        params.resize(index + 1);
        params[index] = type;
      }
      if (rest) {
        if (tok.text != ")") error(tok.loc, "rest parameter must be last");
        fn().variadic = true;
      }
      bool optional = tok.text == "=";
      if (!optional && !rest) fn().min_arity = index + 1;
      if (destructure || optional || !type.empty()) {
        emit(Op::Load, arg.loc, index);
        if (optional) {
          need("=");
          emit(Op::Provided, arg.loc, index);
          auto supplied = emit(Op::JumpTrue, arg.loc);
          emit(Op::Pop, arg.loc);
          value();
          patch(supplied);
        }
        check(type, {}, arg.loc);
        if (destructure)
          unpack_at(start, false);
        else {
          if (optional) emit(Op::Store, arg.loc, index);
          emit(Op::Pop, arg.loc);
        }
      }
      if (!destructure) define(arg, type, false, index);
      if (!accept(",")) break;
    }
    need(")");
  }
  void begin_function(std::string fullname, Flavor flavor,
                      bool exported = false) {
    outer.push_back({fid, std::move(locals), std::move(scopes),
                     std::move(loops), handlers, return_type,
                     allow_uint_literal});
    locals.clear();
    scopes.clear();
    loops.clear();
    handlers = 0;
    allow_uint_literal = false;
    return_type = {};
    fid = uint32_t(module.functions.size());
    module.functions.emplace_back();
    fn().name = std::move(fullname);
    fn().exported = exported;
    fn().flavor = flavor;
    if (!prefix.empty()) function_scope.emplace(fid, prefix);
    enter();
  }

  uint32_t end_function() {
    if (fn().flavor == Flavor::Thread) {
      bool yields = false;
      for (auto& ins : fn().code)
        if (ins.op == Op::Call && module.strings[ins.a] == "__yield")
          yields = true;
      if (!yields) fn().flavor = Flavor::Pthread;
    }
    auto index = fid;
    auto& previous = outer.back();
    fid = previous.fid;
    locals = std::move(previous.locals);
    scopes = std::move(previous.scopes);
    loops = std::move(previous.loops);
    handlers = previous.handlers;
    return_type = previous.return_type;
    allow_uint_literal = previous.allow_uint;
    outer.pop_back();
    return index;
  }

  uint32_t function_body(bool receiver = false) {
    need("(");
    parameters(receiver);
    return_type = annotation();
    need("{");
    while (tok.text != "}") statement();
    finish();
    take();
    return end_function();
  }

  Expr lambda(Loc p, Flavor flavor) {
    begin_function("<lambda#" + std::to_string(module.functions.size()) + ">",
                   flavor);
    auto index = function_body();
    emit(Op::Function, p, index, 1);
    return {p, "function"};
  }

  void function(bool exported, Flavor flavor) {
    auto id = binding_name();
    auto full = prefix + std::string(id.text);
    unique(full, id.loc);
    auto& sig = signatures[full];
    if (flavor == Flavor::Async) sig.result = "task";
    if (flavor == Flavor::Coroutine) sig.result = "coroutine";
    begin_function(full, flavor, exported);
    function_body();
  }

  // Only lower loops whose bodies have no observable cross-iteration
  // ordering. All other forms retain the normal loop and its control flow.
  bool parallel_loop() {
    auto start = cursor();
    auto fallback = [&]() {
      restore(start);
      return false;
    };
    if (!accept("(")) return fallback();
    if (!accept("let")) accept("const");
    if (tok.kind != Kind::Name) return fallback();
    auto var = take();
    bool each = accept("in") || accept("of");
    bool simple = [&] {
      if (each) {
        if (tok.text == "[")
          skip_group();
        else if (tok.kind == Kind::Name)
          take();
        else
          return false;
        return accept(")");
      }
      if (!accept("=")) return false;
      auto bound = [&]() {
        if (tok.kind != Kind::Name && tok.kind != Kind::Number) return false;
        take();
        return true;
      };
      if (!bound() || !accept(";") || !accept(var.text) || !accept("<") ||
          !bound() || !accept(";") || !accept(var.text))
        return false;
      if (accept("++")) return accept(")");
      if (!accept("+=") && !(accept("=") && accept(var.text) && accept("+")))
        return false;
      return accept("1") && accept(")");
    }();
    if (!simple || !accept("{")) return fallback();
    bool effects = false;
    while (tok.text != "}") {
      if (tok.kind == Kind::End) return fallback();
      if (accept(";")) continue;
      if (tok.kind != Kind::Name) return fallback();
      auto id = take();
      bool atomic = id.text == "atomic_add" || id.text == "atomic_sub";
      if (atomic) {
        if (!accept("(") || tok.kind != Kind::Name || tok.text == var.text)
          return fallback();
        take();
        if (!accept(",")) return fallback();
      } else if (!each && tok.text == "[") {
        if (!resolve(id).type.starts_with("raw_slice") || !accept("[") ||
            !accept(var.text) || !accept("]") || !accept("="))
          return fallback();
      } else
        return fallback();
      // Avoid both hidden side effects and reading an aliased raw
      // slice. Foreach values may repeat and cannot index raw writes.
      while (tok.text != (atomic ? ")" : ";")) {
        if (tok.kind != Kind::Number && tok.text != var.text &&
            !infix(tok.text).precedence)
          return fallback();
        take();
      }
      if (atomic) take();
      if (!accept(";")) return fallback();
      effects = true;
    }
    if (!effects) return fallback();
    restore(start);
    need("(");
    if (!accept("let")) accept("const");
    binding_name();
    auto p = var.loc;
    auto at = emit(Op::Function, p, 0, 1);
    if (each) {
      take();
      value();
    } else {
      need("=");
      value();
      need(";");
      need(var.text);
      need("<");
      value();
      need(";");
      while (tok.text != ")") take();
      emit(Op::Int, p, intern("1"));
    }
    need(")");
    begin_function("<lambda#" + std::to_string(module.functions.size()) + ">",
                   Flavor::Plain);
    fn().locals = fn().arity = fn().min_arity = 1;
    define(var, {}, false, 0);
    block();
    finish();
    auto index = end_function();
    fn().code[at].a = index;
    emit(Op::Call, p, intern(each ? "__parallel_each" : "__parallel"),
         each ? 2 : 4);
    emit(Op::Pop, p);
    return true;
  }

  void alias() {
    auto id = binding_name();
    auto full = prefix + std::string(id.text);
    if (aliases.contains(full))
      error(id.loc, "duplicate type " + full, "E_TYPE");
    need("=");
    aliases.emplace(full, type_ref());
    terminator();
  }
  void class_declaration(bool structure, bool exported) {
    auto id = binding_name();
    auto fullname = prefix + std::string(id.text);
    unique(fullname, id.loc);
    if (!aliases.emplace(fullname, stable(fullname)).second)
      error(id.loc, "duplicate type " + fullname, "E_TYPE");
    uint32_t cid = uint32_t(module.classes.size());
    module.classes.push_back({fullname, {}, {}});
    auto& desc = module.classes.back();
    std::unordered_set<std::string> members;
    struct Field {
      Token id;
      Text type;
      Cursor initializer;
    };
    std::vector<Field> fields;
    std::string initializer;
    need("{");
    while (!accept("}")) {
      if (accept(";")) continue;
      auto flavor = flavor_of(tok.text);
      if (flavor != Flavor::Plain) take();
      bool declared = accept("fn") || accept("function");
      auto member = binding_name();
      std::string key(member.text);
      if (!members.insert(key).second)
        error(member.loc, "duplicate class member " + key, "E_NAME");
      if (declared || tok.text == "(" || flavor != Flavor::Plain) {
        if (key == "init" || key == "constructor" || key == id.text) {
          if (!initializer.empty())
            error(member.loc, "duplicate constructor", "E_NAME");
          if (flavor != Flavor::Plain)
            error(member.loc, "constructors must be synchronous", "E_TYPE");
          initializer = key;
        }
        std::string method = "<";
        method.append(fullname).append(".").append(key).append(">");
        begin_function(std::move(method), flavor);
        auto index = function_body(true);
        desc.methods.emplace_back(key, index);
        continue;
      }
      auto type = annotation();
      fields.push_back({member, type, cursor()});
      desc.fields.emplace_back(key, std::string(type));
      if (accept("=")) {
        auto at = tok.loc;
        while (tok.kind != Kind::End && tok.text != ";" && tok.text != "}") {
          if (pattern() || tok.text == "(")
            skip_group();
          else
            take();
          if (last_line != tok.loc.line) break;
        }
        if (tok.kind == Kind::End) error(at, "unterminated field initializer");
      }
      terminator();
    }
    auto after = cursor();
    begin_function(fullname, Flavor::Plain, exported);
    bool positional = structure && initializer.empty();
    if (fields.size() > UINT16_MAX) error(id.loc, "too many fields", "E_LIMIT");
    if (positional) fn().arity = fn().locals = uint32_t(fields.size());
    if (!initializer.empty()) {
      fn().variadic = true;
      fn().locals = fn().arity = 1;
    }
    for (uint32_t j = 0; j < fields.size(); ++j) {
      auto& f = fields[j];
      auto loc = f.id.loc;
      emit(Op::String, loc, intern(f.id.text));
      restore(f.initializer);
      bool has_default = accept("=");
      if (positional) {
        if (has_default) {
          emit(Op::Provided, loc, j);
          auto missing = emit(Op::JumpFalse, loc);
          emit(Op::Load, loc, j);
          auto done = emit(Op::Jump, loc);
          patch(missing);
          value();
          patch(done);
        } else {
          fn().min_arity = j + 1;
          emit(Op::Load, loc, j);
        }
      } else if (has_default)
        value();
      else
        emit(Op::Null, loc);
      if (has_default) terminator();
      if (positional || has_default) check(f.type, {}, loc);
    }
    restore(after);
    emit(Op::Object, id.loc, uint32_t(fields.size()));
    emit(Op::Construct, id.loc, cid);
    if (!initializer.empty()) {
      emit(Op::Dup, id.loc);
      emit(Op::Load, id.loc, 0);
      auto at = emit(Op::Method, id.loc, intern(initializer), 1);
      fn().code[at].flags = 2;
      emit(Op::Pop, id.loc);
    }
    emit(Op::Return, id.loc);
    end_function();
  }

  std::string path() {
    if (tok.kind != Kind::Quoted) error(tok.loc, "expected module path string");
    auto s = take();
    auto name = unquote(s);
    if (name.empty() || name.find('\0') != std::string::npos)
      error(s.loc, "invalid module path");
    return name;
  }
  void imports() {
    if (accept("{")) {
      size_t first = module.imports.size();
      if (tok.text == "}") error(tok.loc, "empty import list");
      while (tok.text != "}") {
        auto key = binding_name();
        auto alias = accept("as") ? binding_name() : key;
        unique(std::string(alias.text), alias.loc);
        module.imports.push_back(
            {{}, std::string(key.text), std::string(alias.text), key.loc});
        if (!accept(",")) break;
      }
      need("}");
      need("from");
      auto file = path();
      for (size_t i = first; i < module.imports.size(); ++i)
        module.imports[i].path = file;
    } else {
      bool path_first = tok.kind == Kind::Quoted;
      std::string file;
      if (path_first) {
        auto loc = tok.loc;
        file = path();
        if (!accept("as")) {
          module.imports.push_back({std::move(file), {}, {}, loc});
          return terminator();
        }
      } else if (accept("*"))
        need("as");
      auto alias = binding_name();
      unique(std::string(alias.text), alias.loc);
      if (!path_first) {
        need("from");
        file = path();
      }
      module.imports.push_back({file, {}, std::string(alias.text), alias.loc});
    }
    terminator();
  }
  CType ctype(bool result, std::string* record = nullptr) {
    auto token = name();
    std::string full(token.text);
    while (accept(".")) full += "." + std::string(name().text);
    if (records.contains(prefix + full)) full = prefix + full;
    if (records.contains(full)) {
      if (result) error(token.loc, "cannot return a struct", "E_FFI_TYPE");
      *record = full;
      return CType::Struct;
    }
    Text id = full;
    if (id == "int") id = "i32";
    if (id == "uint") id = "u32";
    if (id == "char") id = "i8";
    if (id == "double") id = "f64";
    if (id == "float") id = "f32";
    for (uint32_t i = 0; i < std::size(c_names); ++i)
      if (c_names[i] == id && (i || result)) return CType(i);
    error(token.loc, "unsupported C ABI type '" + std::string(id) + "'",
          "E_FFI_TYPE");
  }
  void external(bool exported) {
    if (accept("struct")) {
      auto loc = tok.loc;
      class_declaration(true, exported);
      const auto& cls = module.classes.back();
      if (cls.fields.empty() || !cls.methods.empty())
        error(loc, "extern struct requires fields and no methods",
              "E_FFI_TYPE");
      for (auto& [_, type] : cls.fields) {
        if (records.contains(type)) continue;
        if (type == "int" ||
            std::find(c_names + 1, c_names + unsigned(CType::CStr), type) ==
                c_names + unsigned(CType::CStr))
          error(loc,
                "expected a fixed-width numeric field, bool or prior extern "
                "struct",
                "E_FFI_TYPE");
      }
      records.insert(cls.name);
      return;
    }
    Foreign desc;
    bool prefix_lib = tok.kind == Kind::Quoted;
    if (prefix_lib) desc.library = unquote(take());
    need("fn");
    auto id = binding_name();
    desc.symbol = id.text;
    auto fullname = prefix + desc.symbol;
    unique(fullname, id.loc);
    need("(");
    std::unordered_set<Text> args;
    while (tok.text != ")") {
      if (desc.params.size() >= 8)
        error(tok.loc, "C calls support up to eight arguments", "E_LIMIT");
      auto arg = binding_name();
      if (!args.insert(arg.text).second)
        error(arg.loc, "duplicate parameter", "E_NAME");
      need(":");
      desc.records.emplace_back();
      desc.params.push_back(ctype(false, &desc.records.back()));
      if (!accept(",")) break;
    }
    need(")");
    if (accept(":") || accept("->")) desc.result = ctype(true);
    if (!prefix_lib && accept("from")) {
      if (tok.kind != Kind::Quoted)
        error(tok.loc, "expected a library name string");
      desc.library = unquote(take());
    }
    if (desc.library.find('\0') != std::string::npos)
      error(id.loc, "invalid library path");
    bool libc = desc.library == "c" || desc.library.empty();
    if (desc.result == CType::Ptr || desc.symbol == "malloc" ||
        desc.symbol == "free") {
      bool alloc = desc.symbol == "malloc" && desc.result == CType::Ptr &&
                   desc.params == std::vector<CType>{CType::U64};
      bool release = desc.symbol == "free" && desc.result == CType::Void &&
                     desc.params == std::vector<CType>{CType::Ptr};
      if (!libc || (!alloc && !release))
        error(id.loc, "expected managed libc malloc(u64):ptr or free(ptr)",
              "E_FFI_TYPE");
    }
    if (std::count(desc.params.begin(), desc.params.end(), CType::Ptr) > 1)
      error(id.loc, "only one borrowed buffer per invocation is supported",
            "E_FFI_TYPE");
    terminator();
    begin_function(fullname, Flavor::Plain, exported);
    fn().arity = fn().min_arity = fn().locals = uint32_t(desc.params.size());
    emit(Op::Native, id.loc, uint32_t(module.foreign.size()));
    emit(Op::Return, id.loc);
    end_function();
    module.foreign.push_back(std::move(desc));
  }

  void item() {
    Depth guard(*this);
    if (prefix.empty() && accept("import")) return imports();
    bool exported = accept("export");
    if (accept("extern")) return external(exported);
    if (accept("type")) return alias();
    if (accept("class")) return class_declaration(false, exported);
    if (accept("struct")) return class_declaration(true, exported);
    auto flavor = flavor_of(tok.text);
    auto peek = lexer;
    if (flavor != Flavor::Plain && peek.next().text == "fn") {
      take();
      take();
      return function(exported, flavor);
    }
    if (accept("fn") || accept("function"))
      return function(exported, Flavor::Plain);
    if (accept("module") || accept("namespace")) {
      size_t old = prefix.size();
      prefix += binding_name().text;
      prefix += '.';
      need("{");
      while (tok.text != "}") item();
      take();
      prefix.resize(old);
      return;
    }
    if ((exported || !prefix.empty()) && tok.text != "let" &&
        tok.text != "const")
      error(tok.loc, "expected a module declaration");
    exporting_globals = exported;
    statement();
    exporting_globals = false;
  }

 public:
  Parser(Text source, const std::string& path)
      : lexer(source), tok(lexer.next()) {
    module.path = path;
    module.functions.emplace_back();
    fn().name = "<main>";
  }

  Module run() {
    while (tok.kind != Kind::End) item();
    finish();
    // Resolve sibling calls after collecting all functions, including
    // recursion.
    for (auto& [index, scope] : function_scope) {
      auto& f = module.functions[index];
      for (auto& ins : f.code) {
        if (ins.op != Op::Call && !(ins.op == Op::Function && !ins.b)) continue;
        auto id = scope + module.strings[ins.a];
        if (names.contains(id)) ins.a = intern(id);
      }
    }
    return std::move(module);
  }
};

}  // namespace sj::front

namespace sj {
Module compile(std::string_view source, const std::string& path) {
  try {
    return front::Parser(source, path).run();
  } catch (Error& e) {
    e.path = path;
    throw;
  }
}
}  // namespace sj
