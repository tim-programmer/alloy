#include "Frontend.h"
#include <algorithm>

namespace alloy {
static bool digit(char c) { return c >= '0' && c <= '9'; }
static bool letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool word(char c) { return letter(c) || digit(c); }

std::vector<Token> lex(Text input, Diagnostics &diag) {
  std::vector<Token> tokens;
  size_t i = 0;
  auto peek = [&](size_t n = 0) {
    return i + n < input.size() ? input[i + n] : '\0';
  };
  while (i < input.size() && diag.errors < 20) {
    size_t start = i;
    auto span = [&] { return input.substr(start, i - start); };
    auto emit = [&](Kind kind) { tokens.push_back({kind, span()}); };
    char c = input[i++];
    if (Text(" \t\r\n").contains(c))
      continue;
    if (c == '/' && peek() == '/') {
      while (i < input.size() && peek() != '\n')
        ++i;
      continue;
    }
    if (c == '/' && peek() == '*') {
      size_t end = input.find("*/", i + 1);
      if (end == Text::npos) {
        diag.error(input.substr(start, 2), "unterminated block comment");
        break;
      }
      i = end + 2;
      continue;
    }
    if (letter(c) || c == '#') {
      if (c == '#' && !letter(peek())) {
        diag.error(span(), "expected directive name");
        continue;
      }
      while (word(peek()))
        ++i;
      static constexpr Text keywords[] = {"defer", "enum", "mut",   "return",
                                          "if",    "else", "while", "true",
                                          "false", "null", "struct"};
      emit(c == '#' ? Kind::Directive
           : std::ranges::find(keywords, span()) != std::end(keywords)
               ? Kind::Keyword
               : Kind::Name);
      continue;
    }
    if (digit(c)) {
      bool floating = false, valid = true;
      if (c == '0' && peek() == 'x') {
        ++i;
        size_t first = i;
        while (digit(peek()) || Text("abcdefABCDEF").contains(peek()))
          ++i;
        valid = i != first;
      } else {
        while (digit(peek()))
          ++i;
        if (peek() == '.' && digit(peek(1))) {
          ++i;
          floating = true;
          while (digit(peek()))
            ++i;
        }
        if (peek() == 'e' || peek() == 'E') {
          ++i;
          floating = true;
          if (peek() == '+' || peek() == '-')
            ++i;
          valid = digit(peek());
          while (digit(peek()))
            ++i;
        }
        if (peek() == 'f') {
          ++i;
          floating = true;
        }
      }
      if (word(peek()) || !valid) {
        while (word(peek()))
          ++i;
        diag.error(span(), "invalid numeric literal");
      } else
        emit(floating ? Kind::Float : Kind::Integer);
      continue;
    }
    if (c == '"') {
      while (i < input.size() && peek() != '"' && peek() != '\n' &&
             peek() != '\r') {
        if (peek() == '\\') {
          ++i;
          if (i == input.size() || peek() == '\n' || peek() == '\r')
            break;
          if (!Text("nrt0\\\"").contains(peek()))
            diag.error(input.substr(i - 1, 2), "invalid escape");
        }
        ++i;
      }
      if (peek() != '"')
        diag.error(span(), "unterminated string");
      else {
        ++i;
        emit(Kind::String);
      }
      continue;
    }
    static constexpr Text pairs[] = {
        "<<", ">>", "|=", "&=", "^=", "%=", "..", "::", ":=", "->",
        "==", "!=", "<=", ">=", "+=", "-=", "*=", "/=", "&&", "||"};
    if (input.substr(start, 3) == "<<=" || input.substr(start, 3) == ">>=")
      i += 2;
    else if (std::ranges::find(pairs, input.substr(start, 2)) !=
             std::end(pairs))
      ++i;
    else if (!Text("(){}[];:,.+-*/%=!<>&|^~").contains(c)) {
      diag.error(span(), "unexpected character");
      continue;
    }
    emit(Kind::Symbol);
  }
  tokens.push_back({Kind::End, input.substr(input.size())});
  return tokens;
}
} // namespace alloy
