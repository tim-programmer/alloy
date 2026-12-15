#include "Frontend.h"
#include <algorithm>
#include <charconv>

namespace alloy {
static bool digit(char c) { return c >= '0' && c <= '9'; }
static bool letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool hex(char c) {
  return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static bool word(char c) { return letter(c) || digit(c); }

static constexpr Text keywords[] = {"match",  "union", "defer", "enum",  "mut",
                                    "return", "if",    "else",  "while", "true",
                                    "false",  "null",  "struct"};
bool isIdentifier(Text text) {
  return !text.empty() && letter(text.front()) &&
         std::ranges::all_of(text, word) &&
         std::ranges::find(keywords, text) == std::end(keywords);
}
bool isCName(Text text) {
  return !text.empty() && letter(text.front()) &&
         std::ranges::all_of(text, word);
}

// Only called for string tokens whose escapes the lexer has checked.
std::string decodeString(Text text) {
  std::string bytes;
  for (size_t i = 1; i + 1 < text.size(); ++i) {
    char ch = text[i];
    if (ch == '\\') {
      ch = text[++i];
      switch (ch) {
      case '0':
        ch = 0;
        break;
      case 'n':
        ch = '\n';
        break;
      case 'r':
        ch = '\r';
        break;
      case 't':
        ch = '\t';
        break;
      case 'x': {
        unsigned value = 0;
        std::from_chars(&text[i + 1], &text[i + 1] + 2, value, 16);
        ch = char(value);
        i += 2;
        break;
      }
      }
    }
    bytes += ch;
  }
  return bytes;
}

std::vector<Token> lex(Text input, Diagnostics &diag, bool comments) {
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
      if (comments)
        emit(Kind::Comment);
      continue;
    }
    if (c == '/' && peek() == '*') {
      size_t end = input.find("*/", i + 1);
      if (end == Text::npos) {
        diag.error(input.substr(start, 2), "unterminated block comment");
        break;
      }
      i = end + 2;
      if (comments)
        emit(Kind::Comment);
      continue;
    }
    if (letter(c) || c == '#') {
      if (c == '#' && !letter(peek())) {
        diag.error(span(), "expected directive name");
        continue;
      }
      while (word(peek()))
        ++i;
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
        while (hex(peek()))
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
          if (peek() == 'x') {
            if (hex(peek(1)) && hex(peek(2)))
              i += 2;
            else
              diag.error(input.substr(i - 1, 2),
                         "\\x needs two hexadecimal digits");
          } else if (!Text("nrt0\\\"").contains(peek()))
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
    static constexpr Text pairs[] = {"=>", "<<", ">>", "|=", "&=", "^=", "%=",
                                     "..", "::", ":=", "->", "==", "!=", "<=",
                                     ">=", "+=", "-=", "*=", "/=", "&&", "||",
                                     "+%", "-%", "*%", "+|", "-|", "*|"};
    auto three = input.substr(start, 3), four = input.substr(start, 4);
    if (four == "<<<=" || four == ">>>=")
      i += 3;
    else if (three == "<<<" || three == ">>>" || three == "<<=" ||
             three == ">>=" || three == "+%=" || three == "-%=" ||
             three == "*%=" || three == "+|=" || three == "-|=" ||
             three == "*|=")
      i += 2;
    else if (std::ranges::find(pairs, input.substr(start, 2)) !=
             std::end(pairs))
      ++i;
    else if (!Text("(){}[];:,.?+-*/%=!<>&|^~").contains(c)) {
      diag.error(span(), "unexpected character");
      continue;
    }
    emit(Kind::Symbol);
  }
  tokens.push_back({Kind::End, input.substr(input.size())});
  return tokens;
}
} // namespace alloy
