// The lexer borrows unescaped token text from the source for one compilation.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "code.hpp"

namespace sj::front {

using Text = std::string_view;

[[noreturn]] static void error(Loc pos, std::string message,
                               std::string code = "E_SYNTAX") {
  throw Error(std::move(code), std::move(message), pos);
}

enum class Kind { End, Name, Number, Quoted, Symbol };
struct Token {
  Text text;
  Loc loc;
  Kind kind;
};

static bool decimal(char c) { return c >= '0' && c <= '9'; }
static int digit(char c) {
  if (decimal(c)) return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool name_start(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         c == '$' || static_cast<unsigned char>(c) >= 128;
}

class Lexer {
  Text src;
  size_t offset = 0;
  Loc here{1, 1};

  char peek(size_t n = 0) const {
    return n < src.size() - offset ? src[offset + n] : '\0';
  }

  void step() {
    char c = src[offset++];
    if (c == '\n' || c == '\r') {
      if (c == '\r' && peek() == '\n') ++offset;
      ++here.line;
      here.column = 1;
    } else {
      ++here.column;
    }
  }

  void trivia() {
    while (offset < src.size()) {
      char c = peek();
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' ||
          c == '\f') {
        step();
      } else if ((c == '/' && peek(1) == '/') ||
                 (offset == 0 && c == '#' && peek(1) == '!')) {
        while (offset < src.size() && peek() != '\r' && peek() != '\n') step();
      } else if (c == '/' && peek(1) == '*') {
        Loc begin = here;
        step();
        step();
        while (!(peek() == '*' && peek(1) == '/')) {
          if (offset == src.size()) error(begin, "unterminated block comment");
          step();
        }
        step();
        step();
      } else
        break;
    }
  }

 public:
  explicit Lexer(Text source) : src(source) {
    if (source.starts_with("\xef\xbb\xbf")) offset = 3;
  }

  // Called only when a slash starts a primary expression. Division is
  // still an ordinary infix operator in every other context.
  std::pair<Text, Text> regex(Loc start) {
    size_t begin = offset;
    bool bracket = false;
    while (offset < src.size()) {
      char c = peek();
      if (c == '\n' || c == '\r') break;
      step();
      if (c == '\\') {
        if (offset == src.size() || peek() == '\r' || peek() == '\n') break;
        step();
      } else if (c == '[')
        bracket = true;
      else if (c == ']')
        bracket = false;
      else if (c == '/' && !bracket) {
        auto pattern = src.substr(begin, offset - begin - 1);
        auto flags = offset;
        while (name_start(peek())) step();
        return {pattern, src.substr(flags, offset - flags)};
      }
    }
    error(start, "unterminated regular expression");
  }

  Token next() {
    trivia();
    if (offset == src.size()) return {{}, here, Kind::End};
    size_t first = offset;
    Loc begin = here;
    auto result = [&](Kind k) {
      return Token{src.substr(first, offset - first), begin, k};
    };
    char c = peek();
    if (name_start(c)) {
      do step();
      while (name_start(peek()) || decimal(peek()));
      return result(Kind::Name);
    }
    if (decimal(c) || (c == '.' && decimal(peek(1)))) {
      if (c == '0' && (peek(1) == 'x' || peek(1) == 'X' || peek(1) == 'b' ||
                       peek(1) == 'B')) {
        step();
        step();
        while (digit(peek()) >= 0) step();
      } else {
        while (decimal(peek())) step();
        if (peek() == '.' && !name_start(peek(1))) {
          step();
          while (decimal(peek())) step();
        }
        if (peek() == 'e' || peek() == 'E') {
          step();
          if (peek() == '+' || peek() == '-') step();
          if (!decimal(peek())) error(begin, "exponent needs digits");
          while (decimal(peek())) step();
        }
      }
      while (name_start(peek()) || decimal(peek())) step();
      return result(Kind::Number);
    }
    if (c == '"' || c == '\'') {
      step();
      while (peek() != c) {
        if (peek() == '\\') step();
        if (peek() == '\n' || peek() == '\r' || peek() == '\0')
          error(begin, "unterminated string");
        step();
      }
      step();
      return result(Kind::Quoted);
    }
    static constexpr Text ops[] = {
        "...", "===", "!==", "++", "--", "+=", "-=", "*=",
        "/=",  "%=",  "==",  "!=", "<=", ">=", "&&", "||",
        "=>",  "->",  "<<",  ">>", "&=", "|=", "^="};
    for (Text op : ops) {
      if (src.substr(offset).starts_with(op)) {
        for (size_t i = 0; i < op.size(); ++i) step();
        return result(Kind::Symbol);
      }
    }
    if (Text("(){}[],:;.+-*/%<>=!?&|^~").find(c) == Text::npos)
      error(begin, "unexpected character");
    step();
    return result(Kind::Symbol);
  }
};

static void utf8(std::string& out, unsigned cp) {
  if (cp <= 0x7f)
    out += static_cast<char>(cp);
  else {
    if (cp <= 0x7ff)
      out += static_cast<char>(0xc0 | (cp >> 6));
    else {
      if (cp <= 0xffff)
        out += static_cast<char>(0xe0 | (cp >> 12));
      else {
        out += static_cast<char>(0xf0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 63));
      }
      out += static_cast<char>(0x80 | ((cp >> 6) & 63));
    }
    out += static_cast<char>(0x80 | (cp & 63));
  }
}

static std::string unquote(Token s) {
  Text t = s.text.substr(1, s.text.size() - 2);
  std::string out;
  out.reserve(t.size());
  size_t i = 0;
  auto hex = [&](unsigned n) {
    unsigned v = 0;
    while (n--) {
      if (i == t.size() || digit(t[i]) < 0)
        error(s.loc, "invalid hexadecimal escape");
      v = 16 * v + digit(t[i++]);
    }
    return v;
  };
  while (i < t.size()) {
    char c = t[i++];
    if (c != '\\') {
      out += c;
      continue;
    }
    if (i == t.size()) error(s.loc, "incomplete escape");
    switch (c = t[i++]) {
      case '"':
      case '\'':
      case '\\':
      case '/':
        out += c;
        break;
      case '0':
        out += '\0';
        break;
      case 'n':
        out += '\n';
        break;
      case 'r':
        out += '\r';
        break;
      case 't':
        out += '\t';
        break;
      case 'b':
        out += '\b';
        break;
      case 'f':
        out += '\f';
        break;
      case 'x':
        utf8(out, hex(2));
        break;
      case 'u': {
        unsigned v = hex(4);
        if (v >= 0xd800 && v <= 0xdbff) {
          if (!t.substr(i).starts_with("\\u"))
            error(s.loc, "missing low surrogate");
          i += 2;
          unsigned w = hex(4);
          if (w < 0xdc00 || w > 0xdfff) error(s.loc, "invalid low surrogate");
          v = 0x10000 + ((v - 0xd800) << 10) + (w - 0xdc00);
        } else if (v >= 0xdc00 && v <= 0xdfff)
          error(s.loc, "unexpected low surrogate");
        utf8(out, v);
        break;
      }
      default:
        error(s.loc, "invalid string escape");
    }
  }
  return out;
}

}  // namespace sj::front
