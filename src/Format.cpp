#include "Files.h"
#include <algorithm>
#include <llvm/Support/MemoryBuffer.h>

namespace alloy {
namespace {
constexpr int width = 4;

// Spacing follows the tokens, while line breaks stay as they were written.
class Spacing {
  enum class Open { Block, Literal, Index, List, Group };
  std::vector<Open> opens;
  // Whether a type was given in this statement or parameter, for each level.
  std::vector<bool> typed{false};
  Token last{Kind::End, {}};
  bool first = true;
  // Whether the last token ends a value, so that a minus would subtract.
  bool operand = false;
  // Whether the last token is a prefix operator.
  bool prefix = false;

  static bool in(Text text, std::initializer_list<Text> list) {
    return std::ranges::find(list, text) != list.end();
  }
  static bool binary(Text text) {
    return in(
        text,
        {"+",   "-",    "*",    "/",   "%",   "&",   "|",   "^",   "<<", ">>",
         "<<<", ">>>",  "==",   "!=",  "<",   ">",   "<=",  ">=",  "&&", "||",
         "=",   "+=",   "-=",   "*=",  "/=",  "%=",  "&=",  "|=",  "^=", "<<=",
         ">>=", "<<<=", ">>>=", ":=",  "::",  "=>",  "->",  "+%",  "-%", "*%",
         "+|",  "-|",   "*|",   "+%=", "-%=", "*%=", "+|=", "-|=", "*|="});
  }

public:
  // `apart` tells whether the source had whitespace here.
  bool before(const Token &t, bool apart) const {
    auto p = last.text, c = t.text;
    if (first)
      return false;
    if (t.kind == Kind::Comment)
      return c.starts_with("//") || !in(p, {"(", "["});
    if (last.kind == Kind::Comment)
      return !in(c, {",", ";", ")", "]"});
    // NAME: Type : value
    if (c == ":" && typed.back())
      return true;
    if (c == "}" && !opens.empty())
      return p != "{" && opens.back() != Open::Literal;
    if (p == "{")
      return opens.back() != Open::Literal;
    if (in(c, {",", ";", ")", "]", "?", ":", ".."}))
      return in(c, {".."}) &&
             (last.kind == Kind::Keyword || last.kind == Kind::Directive);
    if (p == "(" || p == "[" || p == "." || p == ".." || prefix)
      // Two ampersands would become one operator.
      return prefix && p == "&" && in(c, {"&", "&&", "&="});
    if (c == ".")
      return !operand;
    if (c == "(") {
      if (p == "#if")
        return true;
      if (last.kind == Kind::Directive)
        return in(p, {"#run", "#unsafe", "#insert"}) && apart;
      if (last.kind == Kind::Name && in(p, {"in", "from", "for"}))
        return apart;
      return !operand;
    }
    if (c == "[")
      return !operand && !(p == "]");
    // The element type follows an array or slice without a space.
    if (p == "]" && !operand)
      return c == "{" || (binary(c) && c != "&" && c != "*");
    return true;
  }
  void push(const Token &t) {
    auto p = last.text, c = t.text;
    bool value = operand;
    prefix = in(c, {"!", "~"}) || (in(c, {"-", "-%", "*", "&"}) && !value);
    switch (t.kind) {
    case Kind::Comment:
      // A comment does not change the meaning of what surrounds it.
      prefix = false;
      first = false;
      last = t;
      return;
    case Kind::Keyword:
      operand = in(c, {"true", "false", "null"});
      break;
    case Kind::Name:
      operand = !(in(c, {"in", "dyn"}) && first == false &&
                  (p == "&" || p == "mut" || last.kind == Kind::Name));
      break;
    case Kind::Symbol:
      operand = c == "?";
      if (c == "{")
        opens.push_back(p == "." ? Open::Literal : Open::Block);
      else if (c == "(")
        opens.push_back(Open::Group);
      else if (c == "[")
        opens.push_back(value || p == "." ? Open::Index : Open::List);
      else if ((c == "}" || c == ")" || c == "]") && !opens.empty()) {
        // After `[N]` comes a type, and after a block a new statement.
        operand = opens.back() != Open::Block && opens.back() != Open::List;
        opens.pop_back();
      }
      break;
    default:
      operand = t.kind != Kind::Directive;
    }
    if (t.kind == Kind::Symbol) {
      if (c == ":")
        typed.back() = true;
      else if (c == "{" || c == "(" || c == "[")
        typed.push_back(false);
      else if ((c == "}" || c == ")" || c == "]") && typed.size() > 1)
        typed.pop_back();
      if (c == ";" || c == "," || c == "}")
        typed.back() = false;
    }
    first = false;
    last = t;
  }
};

class Formatter {
  Text input;
  const std::vector<Token> &tokens;
  std::string out;
  struct Level {
    bool block;
    // Fields may have attributes with any name.
    bool record;
    // Indentation of the closing bracket, and of what is inside.
    int outer;
  };
  std::vector<Level> levels;

  static bool attribute(Text text) {
    return text == "#generic" || text == "#reflect" || text == "#opaque" ||
           text == "#unsafe" || text == "#async" || text == "#interrupt" ||
           text == "#test" || text == "#register" || text == "#export";
  }
  // The parenthesis of a loop header, as opposed to a function named for.
  bool loop(size_t i) const {
    return i && i + 2 < tokens.size() && tokens[i - 1].text == "for" &&
           tokens[i].text == "(" && tokens[i + 2].text == "in";
  }
  void comment(Text text) {
    std::string copy(text);
    std::erase(copy, '\r');
    if (copy.starts_with("//"))
      copy.erase(copy.find_last_not_of(" \t\v\f") + 1);
    out += copy;
  }

public:
  Formatter(Text input, const std::vector<Token> &tokens)
      : input(input), tokens(tokens) {}
  std::string run() {
    Spacing spacing;
    int line = 0, statement = 0;
    // A statement continues until its last token says otherwise.
    bool inside = false, attributes = false;
    Token code{Kind::End, {}};
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
      auto &t = tokens[i];
      auto from = i ? tokens[i - 1].text.data() + tokens[i - 1].text.size()
                    : input.data();
      Text gap(from, t.text.data() - from);
      auto breaks = std::ranges::count(gap, '\n');
      bool closes = t.text == "}" || t.text == ")" || t.text == "]";
      closes &= t.kind == Kind::Symbol;
      bool starts = !i || breaks;
      if (starts) {
        if (i) {
          out += '\n';
          bool edge = tokens[i - 1].text == "{" || t.text == "}";
          if (breaks > 1 && !edge)
            out += '\n';
        }
        int inner = levels.empty() ? 0 : levels.back().outer + width;
        bool block = levels.empty() || levels.back().block;
        if (closes && !levels.empty())
          line = levels.back().outer;
        else if (block && inside && !attributes && t.text != "{")
          line = statement + width;
        else if (block && inside)
          line = statement;
        else
          line = inner;
        out.append(line, ' ');
      } else if (t.kind == Kind::Comment && gap.size() > 1 &&
                 !gap.contains('\t') && t.text.starts_with("//"))
        // Comments at the end of neighbouring lines may be aligned.
        out += gap;
      else if (spacing.before(t, !gap.empty() || loop(i)))
        out += ' ';
      if (t.kind == Kind::Comment) {
        comment(t.text);
        spacing.push(t);
        continue;
      }
      out += t.text;
      spacing.push(t);

      bool block = levels.empty() || levels.back().block;
      auto marks = [&] {
        return attribute(t.text) || (!levels.empty() && levels.back().record &&
                                     t.kind == Kind::Directive);
      };
      if (block && !inside) {
        if (starts || !levels.empty() || t.text != "}")
          statement = line;
        attributes = marks();
      } else if (block && attributes && t.text != "(")
        attributes = marks();
      inside = true;
      if (t.kind == Kind::Symbol) {
        if (t.text == "{") {
          bool literal = code.text == ".";
          levels.push_back({true, code.text == "struct",
                            literal || !block ? line : statement});
          inside = attributes = false;
        } else if (t.text == "(" || t.text == "[")
          levels.push_back({false, false, line});
        else if (closes && !levels.empty()) {
          bool ended = levels.back().block;
          auto outer = levels.back().outer;
          levels.pop_back();
          if (ended)
            statement = outer;
          // A block ends its statement, but a literal is part of one.
          auto next = tokens[i + 1].text;
          inside = !ended || next == "." || next == ")" || next == "," ||
                   next == ";" || next == "?" || next == "]";
        } else if (t.text == ";" || t.text == ",")
          inside = false;
      }
      code = t;
    }
    if (!out.empty())
      out += '\n';
    return out;
  }
};
} // namespace

std::string
joinTokens(const std::vector<Token> &tokens,
           llvm::function_ref<std::string(const Token &, size_t)> write) {
  Spacing spacing;
  std::string out;
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (spacing.before(tokens[i], true))
      out += ' ';
    out += write(tokens[i], i);
    spacing.push(tokens[i]);
  }
  return out;
}

std::optional<std::string> format(Text input, Diagnostics &diag) {
  auto tokens = lex(input, diag, true);
  if (diag.errors)
    return std::nullopt;
  std::vector<Token> code;
  std::ranges::copy_if(tokens, std::back_inserter(code),
                       [](auto &t) { return t.kind != Kind::Comment; });
  parse(code, diag);
  if (diag.errors)
    return std::nullopt;
  auto out = Formatter(input, tokens).run();
  // Never hand out a file that reads differently, whatever went wrong.
  llvm::SourceMgr source;
  Diagnostics quiet{source};
  quiet.silent = true;
  auto again = lex(out, quiet, true);
  auto same = [](const Token &a, const Token &b) {
    if (a.kind != b.kind)
      return false;
    if (a.kind != Kind::Comment)
      return a.text == b.text;
    auto visible = [](Text text) {
      std::string copy(text);
      std::erase_if(copy,
                    [](char c) { return c == ' ' || (c >= 9 && c <= 13); });
      return copy;
    };
    return visible(a.text) == visible(b.text);
  };
  if (quiet.errors || !std::ranges::equal(tokens, again, same)) {
    diag.error(input.substr(0, 0), "formatting would change this file");
    return std::nullopt;
  }
  return out;
}

int formatFiles(const std::vector<std::string> &paths, bool check) {
  std::vector<std::string> files;
  bool standard = paths.size() == 1 && paths.front() == "-";
  if (standard)
    files = paths;
  else if (!collectFiles(paths, files))
    return 2;
  int status = 0;
  for (auto &path : files) {
    auto buffer = llvm::MemoryBuffer::getFileOrSTDIN(path);
    if (!buffer) {
      llvm::errs() << path << ": " << buffer.getError().message() << "\n";
      return 2;
    }
    llvm::SourceMgr source;
    Text input = (*buffer)->getBuffer();
    source.AddNewSourceBuffer(std::move(*buffer), {});
    Diagnostics diag{source};
    auto text = format(input, diag);
    if (!text) {
      status = std::max(status, 1);
      continue;
    }
    if (standard && !check) {
      llvm::outs() << *text;
      continue;
    }
    if (*text == input)
      continue;
    if (check) {
      llvm::outs() << path << "\n";
      status = std::max(status, 1);
    } else if (!replaceFile(path, *text))
      return 2;
    else
      llvm::outs() << "formatted " << path << "\n";
  }
  return status;
}
} // namespace alloy
