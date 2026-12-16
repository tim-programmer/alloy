#include "Frontend.h"
#include <llvm/Support/SaveAndRestore.h>
#include <set>
#include <utility>

namespace alloy {
namespace {
int precedence(Text op) {
  if (op == "||")
    return 1;
  if (op == "&&")
    return 2;
  if (op == "|")
    return 3;
  if (op == "^")
    return 4;
  if (op == "&")
    return 5;
  if (op == "==" || op == "!=")
    return 6;
  if (op == "<" || op == ">" || op == "<=" || op == ">=")
    return 7;
  if (op == "<<" || op == ">>" || op == "<<<" || op == ">>>")
    return 8;
  if (op == "+" || op == "-" || op == "+%" || op == "-%" || op == "+|" ||
      op == "-|")
    return 9;
  if (op == "*" || op == "/" || op == "%" || op == "*%" || op == "*|")
    return 10;
  return 0;
}

// The operator that a wrapping or saturating builtin stands for. Negation
// is "neg", as wrapping_sub is -% too.
Text arithmetic(const Node &callee) {
  if (callee.kind != "name")
    return {};
  static const std::pair<Text, Text> builtins[] = {
      {"wrapping_add", "+%"},   {"wrapping_sub", "-%"},
      {"wrapping_mul", "*%"},   {"wrapping_neg", "neg"},
      {"saturating_add", "+|"}, {"saturating_sub", "-|"},
      {"saturating_mul", "*|"}};
  for (auto [name, op] : builtins)
    if (callee.value == name)
      return op;
  return {};
}

class Parser {
  const std::vector<Token> &tokens;
  Diagnostics &diag;
  Tree tree;
  size_t pos = 0;
  bool generating = false;
  // The types that the #generic around a declaration takes.
  std::set<Text> typeParameters;
  unsigned depth = 0;
  // What break and continue would leave. A #for block is repeated by the
  // compiler and has no runtime loop.
  enum class Loop { None, Fields, Runtime } loop = Loop::None;
  struct Guard {
    Parser &p;
    explicit Guard(Parser &p) : p(p) {
      if (p.depth >= 256)
        p.fail("nesting limit exceeded");
      ++p.depth;
    }
    ~Guard() { --p.depth; }
  };
  struct ParseError {};
  [[noreturn]] void fail(const llvm::Twine &message) {
    diag.error(current().text, message);
    throw ParseError{};
  }
  Token current() const { return tokens[pos]; }
  Text at(size_t offset = 0) const {
    return offset < tokens.size() - pos ? tokens[pos + offset].text : Text{};
  }
  bool eat(Text s) {
    if (at() != s)
      return false;
    ++pos;
    return true;
  }
  void expect(Text s) {
    if (!eat(s))
      fail(llvm::Twine("expected '") + llvm::StringRef(s) + "'");
  }
  Text name() {
    if (current().kind != Kind::Name)
      fail("expected identifier");
    return tokens[pos++].text;
  }
  Id node(size_t start, Text kind, Text value = {},
          std::vector<Id> children = {}) {
    auto first = tokens[start].text.data();
    auto last = pos == start
                    ? first
                    : tokens[pos - 1].text.data() + tokens[pos - 1].text.size();
    tree.nodes.push_back(
        {kind, value, Text(first, last - first), std::move(children)});
    return tree.nodes.size() - 1;
  }
  Text arrayLayout() {
    if (at() != "#soa" && at() != "#aos")
      return {};
    Text layout = tokens[pos++].text;
    if (at() != "[")
      fail("expected '[' after array layout");
    return layout;
  }
  Id type() {
    Guard guard(*this);
    size_t start = pos;
    if (eat("&") || eat("*")) {
      Text op = tokens[start].text;
      if (eat("mut"))
        op = op == "&" ? "&mut" : "*mut";
      if (op == "*" && at() == "(")
        return node(start, "type", op, {signatureType()});
      if (op != "&" && at() == "(")
        fail("expected * without mut before a function type");
      if (op.starts_with("&") && at() == "dyn" &&
          current().kind == Kind::Name && tokens[pos + 1].kind == Kind::Name) {
        ++pos;
        return node(start, op == "&" ? "&dyn" : "&mut dyn", name());
      }
      return node(start, "type", op, {type()});
    }
    Text layout = arrayLayout();
    if (eat("[")) {
      if (eat("]")) {
        if (!layout.empty())
          fail("array layout requires a fixed length");
        Text op = eat("mut") ? "[]mut" : "[]";
        return node(start, "type", op, {type()});
      }
      Id count = expression();
      expect("]");
      return node(start, "array", layout, {count, type()});
    }
    auto label = name();
    if ((label == "Option" || label == "Result") && eat("(")) {
      std::vector<Id> args{type()};
      if (label == "Result") {
        expect(",");
        args.push_back(type());
      }
      expect(")");
      return node(start, "sum-type", label, std::move(args));
    }
    if (eat("(")) {
      auto args = arguments();
      expect(")");
      return node(start, "applied", label, std::move(args));
    }
    if (at() == "." && at(1) != "{") {
      ++pos;
      return node(start, "associated", name(), {node(start, "type", label)});
    }
    return node(start, "type", label);
  }
  // The parameter and result types of a function pointer, as in
  // *(u32, *mut void) -> bool. The value is -> if there is a result.
  Id signatureType() {
    size_t start = pos;
    expect("(");
    std::vector<Id> parts;
    while (at() != ")") {
      parts.push_back(type());
      if (!eat(","))
        break;
    }
    expect(")");
    Text arrow;
    if (eat("->")) {
      arrow = "->";
      parts.push_back(type());
    }
    return node(start, "function-type", arrow, std::move(parts));
  }
  // Types and integers for the parameters of a generic declaration.
  std::vector<Id> arguments() {
    std::vector<Id> args;
    do {
      if (current().kind == Kind::Integer) {
        auto p = pos++;
        args.push_back(node(p, "literal", tokens[p].text));
      } else
        args.push_back(type());
    } while (eat(","));
    return args;
  }
  // Tells Pair(u8).{1, 2} from a call.
  bool constructsGeneric() const {
    if (generating || current().kind != Kind::Name || at(1) != "(")
      return false;
    size_t i = 1, open = 0;
    do {
      open += at(i) == "(";
      open -= at(i) == ")";
      ++i;
    } while (open && !at(i).empty());
    return !open && at(i) == "." && at(i + 1) == "{";
  }
  Id expression(int min = 1) {
    Guard guard(*this);
    size_t start = pos;
    Text layout = arrayLayout();
    auto t = current();
    Id left;
    if (layout.empty() && constructsGeneric()) {
      std::vector<Id> parts{type()};
      expect(".");
      expect("{");
      while (at() != "}") {
        parts.push_back(expression());
        if (!eat(","))
          break;
      }
      expect("}");
      left = node(start, "construct-applied", {}, std::move(parts));
    } else if (!generating && layout.empty() && at() == "dyn" && at(1) == "(") {
      pos += 2;
      auto trait = name();
      expect(",");
      auto input = expression();
      expect(")");
      left = node(start, "dyn", trait, {input});
    } else if (!generating && layout.empty() && at(1) == "(" &&
               (at() == "field_name" || at() == "field_type" ||
                at() == "field_offset")) {
      pos += 2;
      auto ty = type();
      expect(",");
      auto index = expression();
      expect(")");
      left = node(start, "metadata", t.text, {ty, index});
    } else if (layout.empty() && t.kind == Kind::Name && at() == "await" &&
               tokens[pos + 1].kind == Kind::Name) {
      size_t callee = ++pos;
      auto target = name();
      expect("(");
      std::vector<Id> args;
      if (target == "until") {
        auto event = name();
        expect(",");
        args.push_back(expression());
        expect(")");
        left = node(start, "await-until", event, std::move(args));
      } else if (target == "yield") {
        expect(")");
        left = node(start, "await-yield");
      } else {
        --pos;
        args.push_back(node(callee, "name", target));
        ++pos;
        if (at() != ")")
          do {
            args.push_back(expression());
          } while (eat(","));
        expect(")");
        auto call = node(callee, "call", {}, std::move(args));
        left = node(start, "await", {}, {call});
      }
    } else if (!generating && layout.empty() && eat("#exchange")) {
      expect("(");
      auto place = expression();
      expect(",");
      auto value = expression();
      expect(")");
      left = node(start, "exchange", {}, {place, value});
    } else if (layout.empty() &&
               (((at() == "widen" || at() == "narrow") && at(1) == "(") ||
                wrapping())) {
      auto conversion = at();
      pos += 2;
      auto target = type();
      expect(",");
      auto arg = expression();
      expect(")");
      left = node(start, conversion, {}, {target, arg});
    } else if (layout.empty() && at() == "cast" && at(1) == "(") {
      pos += 2;
      auto target = type();
      expect(",");
      auto arg = expression();
      expect(")");
      left = node(start, "raw-cast", {}, {target, arg});
    } else if (!generating && layout.empty() && isRounding(at()) &&
               at(1) == "(") {
      auto name = at();
      pos += 2;
      std::vector<Id> args;
      while (at() != ")") {
        args.push_back(expression());
        if (!eat(","))
          break;
      }
      expect(")");
      left = node(start, "rounding", name, std::move(args));
    } else if (layout.empty() && at(1) == "(" &&
               (at() == "size_of" || at() == "align_of" ||
                at() == "offset_of" || at() == "field_count")) {
      pos += 2;
      std::vector<Id> args{type()};
      if (t.text == "offset_of") {
        expect(",");
        size_t p = pos;
        args.push_back(node(p, "field-name", name()));
      }
      expect(")");
      left = node(start, "query", t.text, std::move(args));
    } else if (at() == "[" ||
               (t.kind == Kind::Name && at(1) == "." && at(2) == "{")) {
      bool array = eat("[");
      bool repeat = false;
      if (!array)
        pos += 3;
      Text end = array ? "]" : "}";
      std::vector<Id> parts;
      while (at() != end) {
        parts.push_back(expression());
        if (array && parts.size() == 1 && eat(";")) {
          repeat = true;
          parts.push_back(expression());
          break;
        }
        if (!eat(","))
          break;
      }
      expect(end);
      left = node(start,
                  repeat  ? "repeat"
                  : array ? "elements"
                          : "construct",
                  array ? layout : t.text, std::move(parts));
    } else if (eat(".")) {
      auto tag = name();
      std::vector<Id> args;
      if (eat("(")) {
        args.push_back(expression());
        expect(")");
      }
      left = node(start, "case", tag, std::move(args));
    } else if (eat("(")) {
      left = expression();
      expect(")");
    } else if (eat("-") || eat("-%") || eat("~") || eat("!") || eat("*") ||
               eat("&") || eat("#unsafe") || eat("#run")) {
      Text op = t.text;
      if (op == "&" && eat("mut"))
        op = "&mut";
      left = node(start, "unary", op, {expression(11)});
    } else if (t.kind == Kind::Name) {
      left = node(start, "name", name());
    } else if (t.kind == Kind::Integer || t.kind == Kind::Float ||
               t.kind == Kind::String || at() == "true" || at() == "false" ||
               at() == "null") {
      ++pos;
      left = node(start, "literal", t.text);
    } else
      fail("expected expression");
    while (true) {
      if (eat("(")) {
        std::vector<Id> args{left};
        if (at() != ")")
          do {
            args.push_back(expression());
          } while (eat(","));
        expect(")");
        auto callee = tree.nodes[left].value;
        if (tree.nodes[left].kind == "name" &&
            (callee == "atomic_load" || callee == "atomic_store" ||
             callee == "atomic_add" || callee == "atomic_exchange")) {
          args.erase(args.begin());
          left = node(start, "atomic", callee, std::move(args));
        } else if (tree.nodes[left].kind == "name" &&
                   (callee == "reg_load" || callee == "reg_store")) {
          args.erase(args.begin());
          left = node(start, "hardware", callee, std::move(args));
        } else if (tree.nodes[left].kind == "name" &&
                   (callee == "volatile_load" || callee == "volatile_store")) {
          args.erase(args.begin());
          left = node(start, "volatile", callee, std::move(args));
        } else if (tree.nodes[left].kind == "name" &&
                   (callee == "load" || callee == "store")) {
          args.erase(args.begin());
          left = node(start, "raw", callee, std::move(args));
        } else if (tree.nodes[left].kind == "name" &&
                   (callee == "interrupts_masked" ||
                    callee == "simulate_interrupt" ||
                    callee == "simulate_pending" ||
                    callee == "simulate_mask")) {
          args.erase(args.begin());
          left = node(start, "interrupt-op", callee, std::move(args));
        } else if (tree.nodes[left].kind == "name" &&
                   (callee == "task_spawn" || callee == "task_poll" ||
                    callee == "task_ready" || callee == "task_active" ||
                    callee == "task_cancel" || callee == "event_signal")) {
          args.erase(args.begin());
          left = node(start, "task-op", callee, std::move(args));
        } else if (auto op = arithmetic(tree.nodes[left]); !op.empty()) {
          // wrapping_add(a, b) is a +% b, and so on.
          args.erase(args.begin());
          bool negate = op == "neg";
          if (args.size() != (negate ? 1u : 2u))
            fail(std::string(callee) +
                 (negate ? " takes one argument" : " takes two arguments"));
          left = node(start, negate ? "unary" : "binary",
                      negate ? Text("-%") : op, std::move(args));
        } else
          left = node(start, "call", {}, std::move(args));
      } else if (eat("?")) {
        left = node(start, "propagate", {}, {left});
      } else if (eat("[")) {
        bool mut = eat("mut");
        Id index = at() == ".." ? node(pos, "omitted") : expression();
        if (eat("..")) {
          Id end = at() == "]" ? node(pos, "omitted") : expression();
          expect("]");
          left = node(start, "slice", mut ? "[]mut" : "[]", {left, index, end});
        } else {
          if (mut)
            fail("expected '..' for mutable slice");
          expect("]");
          left = node(start, "index", {}, {left, index});
        }
      } else if (eat(".")) {
        if (eat("[")) {
          auto field = name();
          expect("]");
          left = node(start, "project-field", field, {left});
        } else
          left = node(start, "member", name(), {left});
      } else {
        Text op = at();
        int prec = precedence(op);
        if (prec < min)
          break;
        ++pos;
        left = node(start, "binary", op, {left, expression(prec + 1)});
      }
    }
    return left;
  }
  // Whether this is wrap(type, x). Functions can have the name as well, so
  // anything but the name of a type after the parenthesis is an argument.
  bool wrapping() {
    static constexpr Text numbers[] = {
        "i8",   "i16", "i32",  "i64",    "isize",  "u8",
        "u16",  "u32", "u64",  "usize",  "f32",    "f64",
        "bool", "int", "uint", "c_long", "c_ulong"};
    if (at() != "wrap" || at(1) != "(")
      return false;
    if (at(2) == "Self" || typeParameters.contains(at(2)))
      return at(3) == "," || (at(3) == "." && at(5) == ",");
    return at(3) == "," && std::ranges::contains(numbers, at(2));
  }
  void reserve(Text label) {
    if (label == "cast" || label == "load" || label == "store")
      fail("'" + std::string(label) + "' is a builtin");
  }
  Id function(size_t start, Text label, bool foreign, bool trait = false) {
    // A C header can still declare such a name.
    if (!foreign)
      reserve(label);
    expect("(");
    std::vector<Id> parts;
    if (at() != ")")
      do {
        size_t p = pos;
        bool mut = eat("mut");
        Text param = name();
        expect(":");
        parts.push_back(node(p, mut ? "mut-param" : "param", param, {type()}));
      } while (eat(","));
    expect(")");
    if (eat("->")) {
      size_t result = pos;
      parts.push_back(node(result, "result", {}, {type()}));
      if (eat("from")) {
        expect("(");
        do {
          size_t origin = pos;
          parts.push_back(node(origin, "origin", name()));
        } while (eat(","));
        expect(")");
      }
    }
    if (foreign && !(trait && at() == "{"))
      expect(";");
    else
      parts.push_back(block());
    return node(start, foreign ? "prototype" : "function", label,
                std::move(parts));
  }
  Id declaration() {
    size_t start = pos;
    if (eat("#meta")) {
      auto label = name();
      expect("::");
      expect("(");
      std::vector<Id> parts;
      if (at() != ")")
        do {
          auto p = pos;
          auto key = name();
          parts.push_back(node(p, "meta-param", key));
        } while (eat(","));
      expect(")");
      llvm::SaveAndRestore guard(generating, true);
      parts.push_back(block());
      return node(start, "meta", label, std::move(parts));
    }
    if (at() == "#if")
      fail("#if works inside functions. For declarations, use "
           "#run { if (...) { #insert ...; } }");
    if (eat("#run")) {
      llvm::SaveAndRestore guard(generating, true);
      return node(start, "generator", {}, {block()});
    }
    if (eat("#interrupt")) {
      expect("(");
      if (current().kind != Kind::Integer)
        fail("expected vector number");
      auto vector = tokens[pos++].text;
      bool urgent = eat(",");
      if (urgent && !eat("urgent"))
        fail("expected urgent");
      expect(")");
      auto key = name();
      expect("::");
      auto handler =
          node(start, "interrupt", vector, {function(start, key, false)});
      tree.nodes[handler].urgent = urgent;
      return handler;
    }
    if (eat("#shared")) {
      auto key = name();
      expect(":");
      auto t = type();
      expect("=");
      if (current().kind != Kind::Integer)
        fail("expected shared word initializer");
      auto p = pos++;
      auto value = node(p, "literal", tokens[p].text);
      expect(";");
      return node(start, "shared", key, {t, value});
    }
    if (eat("#export")) {
      auto first = pos;
      constexpr const char *expected =
          "#export requires a function or a constant";
      if (at() != "#unsafe" &&
          (current().kind != Kind::Name || (at(1) != "::" && at(1) != ":")))
        fail(expected);
      auto item = declaration();
      auto &def = tree.nodes[item];
      Id fn = def.kind == "unsafe" ? def.children.front() : item;
      if (tree.nodes[fn].kind != "function" && def.kind != "constant") {
        pos = first;
        fail(expected);
      }
      tree.nodes[fn].exported = true;
      return item;
    }
    if (eat("#async")) {
      auto key = name();
      expect("::");
      auto fn = function(start, key, false);
      tree.nodes[fn].async = true;
      return fn;
    }
    if (eat("#event")) {
      auto key = name();
      expect(";");
      return node(start, "event", key);
    }
    if (eat("#executor")) {
      expect("(");
      if (current().kind != Kind::Integer)
        fail("expected task capacity");
      auto count = tokens[pos++].text;
      expect(")");
      expect(";");
      return node(start, "executor", count);
    }
    if (eat("#protected")) {
      auto key = name();
      expect(":");
      auto t = type();
      expect("=");
      auto value = expression();
      expect(";");
      return node(start, "protected", key, {t, value});
    }
    if (eat("#register")) {
      expect("(");
      auto p = pos;
      auto access = name();
      auto mode = node(p, "access", access);
      expect(",");
      if (current().kind != Kind::Integer)
        fail("expected register address");
      auto v = pos++;
      auto address = node(v, "literal", tokens[v].text);
      expect(")");
      auto key = name();
      expect(":");
      auto t = type();
      expect(";");
      return node(start, "register", key, {mode, address, t});
    }
    if (eat("#trait")) {
      auto key = name();
      expect("{");
      std::vector<Id> methods;
      while (!eat("}")) {
        auto p = pos;
        if (at() == "type" && at(1) != "::") {
          ++pos;
          auto key = name();

          methods.push_back(node(p, "associated-decl", key));
          expect(";");
          continue;
        }
        bool unsafe = eat("#unsafe");
        auto method = name();
        expect("::");
        auto signature = function(p, method, true, true);
        tree.nodes[signature].kind = "requirement";
        tree.nodes[signature].unsafe = unsafe;
        methods.push_back(signature);
      }
      return node(start, "trait", key, std::move(methods));
    }
    if (eat("#impl")) {
      auto key = name();
      expect("for");
      auto target = pos;
      std::vector<Id> parts{node(target, "type", name())};
      expect("{");
      while (!eat("}")) {
        auto p = pos;
        if (at() == "type" && at(1) != "=") {
          ++pos;
          auto key = name();
          expect("=");
          parts.push_back(node(p, "associated-def", key, {type()}));
          expect(";");
          continue;
        }
        auto method = name();
        expect("=");
        auto fn = pos;
        auto binding = node(fn, "name", name());
        expect(";");
        parts.push_back(node(p, "method", method, {binding}));
      }
      return node(start, "impl", key, std::move(parts));
    }
    if (eat("#generic")) {
      Guard guard(*this);
      llvm::SaveAndRestore types(typeParameters);
      expect("(");
      std::vector<Id> parts;
      do {
        auto p = pos;
        auto key = name();
        expect(":");
        if (eat("usize"))
          parts.push_back(node(p, "size-param", key));
        else {
          std::vector<Id> bounds;
          if (!eat("type")) {
            do {
              auto bound = pos;
              bounds.push_back(node(bound, "bound", name()));
            } while (eat("+"));
          }
          typeParameters.insert(key);
          parts.push_back(node(p, "type-param", key, std::move(bounds)));
        }
      } while (eat(","));
      expect(")");
      if (at() == "#unsafe") {
        auto p = pos++;
        auto key = name();
        expect("::");
        parts.push_back(function(p, key, false));
        tree.nodes[parts.back()].unsafe = true;
        return node(start, "generic", key, std::move(parts));
      }
      if (at() != "#opaque" && at() != "#async" &&
          (current().kind != Kind::Name || at(1) != "::"))
        fail("expected generic function or struct");
      auto body = declaration();
      auto &def = tree.nodes[body];
      if (def.kind != "function" && def.kind != "struct")
        fail("expected generic function or struct");
      parts.push_back(body);
      return node(start, "generic", def.value, std::move(parts));
    }
    if (eat("#insert")) {
      auto key = name();
      expect("(");
      auto parts = arguments();
      expect(")");
      expect("as");
      auto p = pos;
      auto alias = name();
      reserve(alias);
      parts.push_back(node(p, "alias", alias));
      expect(";");
      return node(start, "insert", key, std::move(parts));
    }
    if (at() == "#import" &&
        (at(1) != ";" && tokens[pos + 1].kind == Kind::Name)) {
      // `#import math;`, `#import math as m;` or `#import math.PI as pi;`
      pos += 2;
      auto file = tokens[pos - 1].text;
      std::vector<Id> parts;
      auto p = pos - 1;
      if (eat(".")) {
        p = pos;
        parts.push_back(node(p, "import-name", name()));
      }
      auto alias = tokens[p].text;
      if (eat("as")) {
        p = pos;
        alias = name();
      }
      parts.push_back(node(p, "import-as", alias));
      expect(";");
      return node(start, "import", file, std::move(parts));
    }
    if (eat("#import") || eat("#c_import")) {
      if (current().kind != Kind::String)
        fail("expected quoted import path");
      Text file = tokens[pos++].text;
      bool c = tokens[start].text == "#c_import";
      std::vector<Id> parts;
      if (!c && eat("as")) {
        auto p = pos;
        parts.push_back(node(p, "import-as", name()));
      }
      expect(";");
      return node(start, c ? "c-import" : "import", file, std::move(parts));
    }
    if (eat("#assert")) {
      expect("(");
      Id test = expression();
      expect(")");
      expect(";");
      return node(start, "static-assert", {}, {test});
    }
    if (eat("#test")) {
      Text label = name();
      expect("::");
      return node(start, "test", {}, {function(start, label, false)});
    }
    if (eat("#unsafe")) {
      Text label = name();
      expect("::");
      return node(start, "unsafe", {}, {function(start, label, false)});
    }
    if (eat("#foreign")) {
      expect("\"C\"");
      expect("{");
      std::vector<Id> items;
      while (at() != "}" && !at().empty()) {
        size_t p = pos;
        Text label = name();
        expect("::");
        items.push_back(function(p, label, true));
      }
      expect("}");
      return node(start, "foreign", "C", std::move(items));
    }
    bool reflected = false, opaque = false;
    while (at() == "#reflect" || at() == "#opaque") {
      auto mark = at();
      auto &seen = mark == "#reflect" ? reflected : opaque;
      if (std::exchange(seen, true))
        fail("duplicate " + std::string(mark));
      ++pos;
      if (at() != "#reflect" && at() != "#opaque" &&
          (at(1) != "::" || at(2) != "struct"))
        fail(std::string(mark) + " requires a struct");
    }
    bool mut = eat("mut");
    Text label = name();
    if (!mut && eat("::")) {
      if (eat("union")) {
        expect("{");
        std::vector<Id> variants;
        do {
          auto p = pos;
          auto tag = name();
          std::vector<Id> args;
          if (eat("(")) {
            args.push_back(type());
            expect(")");
          }
          variants.push_back(node(p, "variant", tag, std::move(args)));
        } while (eat(",") && at() != "}");
        expect("}");
        return node(start, "union", label, std::move(variants));
      }
      if (eat("enum")) {
        size_t p = pos;
        Text storage = at() == "{" ? Text{"u32"} : name();
        std::vector<Id> parts{node(p, "storage", storage)};
        expect("{");
        do {
          auto field = pos;
          auto key = name();
          std::vector<Id> value;
          if (eat("=")) {
            if (current().kind != Kind::Integer)
              fail("expected integer enum discriminant");
            auto v = pos++;
            value.push_back(node(v, "literal", tokens[v].text));
          }
          parts.push_back(node(field, "variant", key, std::move(value)));
        } while (eat(",") && at() != "}");
        expect("}");
        return node(start, "enum", label, std::move(parts));
      }
      if (eat("struct")) {
        expect("{");
        std::vector<Id> fields;
        while (at() != "}" && !at().empty()) {
          size_t p = pos;
          std::vector<Id> parts{0};
          while (current().kind == Kind::Directive) {
            auto begin = pos;
            auto key = tokens[pos++].text.substr(1);
            std::vector<Id> args;
            if (eat("(")) {
              if (at() != ")")
                do {
                  auto arg = pos;
                  if (current().kind != Kind::String &&
                      current().kind != Kind::Integer &&
                      current().kind != Kind::Float && at() != "true" &&
                      at() != "false")
                    fail("expected attribute literal");
                  auto value = tokens[pos++].text;
                  args.push_back(node(arg, "attribute-arg", value));
                } while (eat(","));
              expect(")");
            }
            parts.push_back(node(begin, "attribute", key, std::move(args)));
          }
          Text field = name();
          expect(":");
          Id ty = type();
          expect(";");
          parts.front() = ty;
          fields.push_back(node(p, "field", field, std::move(parts)));
        }
        expect("}");
        auto record = node(start, "struct", label, std::move(fields));
        tree.nodes[record].reflected = reflected;
        tree.nodes[record].opaque = opaque;
        return record;
      }
      // A parameter list starts with (), (mut ...), or (name: ...).
      if (at() == "(" && (at(1) == ")" || at(1) == "mut" || at(2) == ":"))
        return function(start, label, false);
      Id value = expression();
      expect(";");
      return node(start, "constant", label, {value});
    }
    std::vector<Id> parts;
    bool constant = false;
    if (!eat(":=")) {
      expect(":");
      parts.push_back(type());
      constant = !mut && eat(":");
      if (!constant)
        expect("=");
    }
    parts.push_back(expression());
    expect(";");
    return node(start,
                constant ? "constant"
                : mut    ? "mut"
                         : "binding",
                label, std::move(parts));
  }
  Id pattern() {
    Guard guard(*this);
    auto p = pos;
    bool array = eat("[");
    Text key = array ? Text{} : name();
    if (!array && !eat("."))
      return node(p, "pattern", key);
    if (!array)
      expect("{");
    Text end = array ? "]" : "}";
    std::vector<Id> parts;
    if (at() != end)
      do {
        parts.push_back(pattern());
      } while (eat(",") && at() != end);
    expect(end);
    return node(p, array ? "array-pattern" : "record-pattern", key,
                std::move(parts));
  }
  Id statement() {
    size_t start = pos;
    if (!generating && eat("#for")) {
      auto field = name();
      expect("in");
      expect("type_info");
      expect("(");
      auto ty = type();
      expect(")");
      expect(".");
      expect("fields");
      return node(start, "field-loop", field, {ty, repeated(Loop::Fields)});
    }
    if (generating && at() == "for" && at(2) == "in") {
      ++pos;
      auto label = name();
      expect("in");
      auto items = expression();
      if (eat(".."))
        items = node(start, "range", {}, {items, expression()});
      return node(start, "for", label, {items, repeated(Loop::Runtime)});
    }
    if (generating && eat("#insert")) {
      auto code = expression();
      expect(";");
      return node(start, "emit", {}, {code});
    }
    if (generating &&
        (eat("#print") || eat("#error") || eat("#warning") || eat("#assert"))) {
      auto op = tokens[start].text;
      expect("(");
      std::vector<Id> parts{expression()};
      if (op == "#assert" && eat(","))
        parts.push_back(expression());
      expect(")");
      expect(";");
      return node(start, "diagnostic", op, std::move(parts));
    }
    if (at() == "mut" || (current().kind == Kind::Name &&
                          (at(1) == ":" || at(1) == ":=" || at(1) == "::")))
      return declaration();
    if (eat("#assert")) {
      expect("(");
      Id condition = expression();
      expect(")");
      expect(";");
      return node(start, "assert", {}, {condition});
    }
    if (!generating && eat("#trap")) {
      expect("(");
      if (current().kind != Kind::String)
        fail("expected a quoted message");
      auto message = tokens[pos++].text;
      expect(")");
      expect(";");
      return node(start, "trap", message);
    }
    if (eat("defer")) {
      Id call = expression();
      expect(";");
      return node(start, "defer", {}, {call});
    }
    if (eat("return")) {
      std::vector<Id> values;
      if (at() != ";")
        values.push_back(expression());
      expect(";");
      return node(start, "return", {}, std::move(values));
    }
    if (at() == "#unsafe" && at(1) == "{") {
      ++pos;
      return node(start, "unsafe", {}, {block()});
    }
    if (at() == "critical" && at(1) == "{") {
      ++pos;
      return node(start, "critical", {}, {block()});
    }
    if (eat("match")) {
      expect("(");
      std::vector<Id> arms{expression()};
      expect(")");
      expect("{");
      while (at() != "}") {
        auto p = pos;
        Text kind = "arm", tag;
        std::vector<Id> parts;
        if (eat(".")) {
          tag = name();
          if (eat("(")) {
            parts.push_back(pattern());
            expect(")");
          }
        } else if (eat("_"))
          kind = "wildcard";
        else if (at() == "true" || at() == "false" ||
                 current().kind == Kind::Integer || at() == "-") {
          kind = "literal-arm";
          if (eat("-")) {
            kind = "negative-arm";
            if (current().kind != Kind::Integer)
              fail("expected integer pattern");
          }
          tag = tokens[pos++].text;
        } else {
          kind = "destructure";
          parts.push_back(pattern());
        }
        expect("=>");
        if (at() == "{")
          parts.push_back(block());
        else {
          auto v = pos;
          auto value = expression();
          auto stmt = node(v, "expr", {}, {value});
          parts.push_back(node(v, "block", {}, {stmt}));
        }
        arms.push_back(node(p, kind, tag, std::move(parts)));
        if (!eat(",") && at() != "}")
          fail("expected ',' between match arms");
      }
      expect("}");
      return node(start, "match", {}, std::move(arms));
    }
    if (!generating && at() == "for" && at(1) == "(" &&
        (at(3) == "in" || at(2) == "mut")) {
      pos += 2;
      if (eat("mut"))
        diag.error(tokens[pos - 1].text, "a loop variable is immutable");
      auto p = pos;
      auto item = node(p, "item", name());
      expect("in");
      auto source = pos;
      auto range = expression();
      auto &borrow = tree.nodes[range];
      if (eat(".."))
        range = node(source, "range", {}, {range, expression()});
      else if (borrow.kind == "unary" &&
               (borrow.value == "&" || borrow.value == "&mut")) {
        // The loop borrows all elements at once, like a whole slice.
        borrow.kind = "slice";
        borrow.value = borrow.value == "&" ? "[]" : "[]mut";
        // In &mut items[1..3] the borrow applies to that part as well.
        auto &items = tree.nodes[borrow.children.front()];
        if (items.kind == "slice" && borrow.value == "[]mut")
          items.value = "[]mut";
        for (int bound = 0; bound < 2; ++bound) {
          auto omitted = node(source, "omitted");
          tree.nodes[range].children.push_back(omitted);
        }
      } else
        diag.error(borrow.span, "a loop needs a range such as 0..n or borrowed "
                                "elements such as &items or &mut items");
      expect(")");
      return node(start, "for", {}, {item, range, repeated(Loop::Runtime)});
    }
    if ((at() == "break" || at() == "continue") && at(1) == ";") {
      auto word = at();
      if (loop != Loop::Runtime)
        diag.error(word,
                   loop == Loop::None
                       ? llvm::Twine(word) + " outside a loop"
                       : llvm::Twine(word) + " cannot leave a #for block");
      pos += 2;
      return node(start, word);
    }
    if (at() == "#if") {
      if (generating)
        fail("a generator decides while compiling, so use if without #");
      return staticIf();
    }
    if (eat("if") || eat("while")) {
      Text keyword = tokens[start].text;
      expect("(");
      Id condition = expression();
      expect(")");
      std::vector<Id> parts{
          condition, keyword == "while" ? repeated(Loop::Runtime) : block()};
      if (keyword == "if" && eat("else"))
        parts.push_back(at() == "if" ? chained() : block());
      return node(start, keyword, {}, std::move(parts));
    }
    Id lhs = expression();
    Text op = at();
    if (eat("=") || eat("+=") || eat("-=") || eat("*=") || eat("/=") ||
        eat("%=") || eat("|=") || eat("&=") || eat("^=") || eat("<<=") ||
        eat(">>=") || eat("<<<=") || eat(">>>=") || eat("+%=") || eat("-%=") ||
        eat("*%=") || eat("+|=") || eat("-|=") || eat("*|=")) {
      Id rhs = expression();
      expect(";");
      return node(start, "assign", op, {lhs, rhs});
    }
    expect(";");
    return node(start, "expr", {}, {lhs});
  }
  // A condition of the generator language, and branches that the surrounding
  // block can take in. The last child can be another one, after `else`.
  Id staticIf() {
    Guard guard(*this);
    size_t start = pos++;
    expect("(");
    std::vector<Id> parts;
    {
      llvm::SaveAndRestore inside(generating, true);
      parts.push_back(expression());
    }
    expect(")");
    parts.push_back(block());
    if (eat("else")) {
      if (at() == "if")
        fail("after #if write 'else #if (...)' or 'else { if (...) ... }'");
      parts.push_back(at() == "#if" ? staticIf() : block());
    }
    return node(start, "static-if", {}, std::move(parts));
  }
  // `else if` is short for a block that only holds the second `if`.
  Id chained() {
    Guard guard(*this);
    size_t start = pos;
    auto next = statement();
    return node(start, "block", {}, {next});
  }
  Id repeated(Loop kind) {
    llvm::SaveAndRestore inside(loop, kind);
    return block();
  }
  Id block() {
    Guard guard(*this);
    size_t start = pos;
    expect("{");
    return sequence(start, false);
  }
  Id sequence(size_t start, bool top) {
    std::vector<Id> items;
    while (!at().empty() && (top || at() != "}") && diag.errors < 20) {
      try {
        items.push_back(top ? declaration() : statement());
      } catch (ParseError &) {
        // Leave the enclosing block's closing brace for its owner.
        while (!at().empty() && at() != "}" && !eat(";"))
          ++pos;
        if (top)
          eat("}");
      }
    }
    if (!top)
      expect("}");
    return node(start, top ? "module" : "block", {}, std::move(items));
  }

public:
  Parser(const std::vector<Token> &tokens, Diagnostics &diag)
      : tokens(tokens), diag(diag) {}
  Tree run() {
    tree.root = sequence(0, true);
    return std::move(tree);
  }
};
} // namespace
// Makes one name of `math.PI` where `math` is an imported module, so that it
// works wherever a name does.
static std::vector<Token> qualify(const std::vector<Token> &tokens,
                                  Diagnostics &diag, const Scope *scope) {
  std::set<std::string, std::less<>> modules;
  if (scope)
    modules = scope->modules;
  auto text = [&](size_t i) {
    return i < tokens.size() ? tokens[i].text : Text{};
  };
  std::set<size_t> imports;
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i].text != "#import" || i + 2 >= tokens.size())
      continue;
    auto last = i + 1;
    bool file = tokens[last].kind == Kind::String;
    bool member = !file && text(last + 1) == ".";
    if (member)
      last += 2;
    bool renamed = text(last + 1) == "as";
    if (renamed)
      last += 2;
    if (last < tokens.size() && !member && (renamed || !file))
      modules.emplace(text(last));
    for (auto part = i; part <= last; ++part)
      imports.insert(part);
  }
  std::vector<Token> out;
  for (size_t i = 0; i < tokens.size(); ++i) {
    auto token = tokens[i];
    if (token.kind == Kind::Name && !imports.contains(i) &&
        (!i || text(i - 1) != ".")) {
      auto end = token.text.data() + token.text.size();
      Text whole;
      if (text(i + 1) == "." && tokens[i + 1].text.data() == end &&
          i + 2 < tokens.size() && tokens[i + 2].kind == Kind::Name &&
          tokens[i + 2].text.data() == end + 1)
        whole = Text(token.text.data(),
                     token.text.size() + 1 + tokens[i + 2].text.size());
      bool module = modules.contains(token.text);
      if (!whole.empty() &&
          (module || (scope && scope->names.contains(whole)))) {
        token.text = whole;
        i += 2;
      } else if (module)
        diag.error(token.text, "'" + std::string(token.text) +
                                   "' is an imported module, write '" +
                                   std::string(token.text) + ".name'");
    }
    out.push_back(token);
  }
  return out;
}
Tree parse(const std::vector<Token> &tokens, Diagnostics &diag,
           const Scope *scope) {
  if (!scope && std::ranges::none_of(
                    tokens, [](const Token &t) { return t.text == "#import"; }))
    return Parser(tokens, diag).run();
  auto joined = qualify(tokens, diag, scope);
  return Parser(joined, diag).run();
}
void Tree::dump() const {
  // Use an explicit stack for long left-associative expressions.
  std::vector<std::pair<Id, size_t>> stack{{root, 0}};
  while (!stack.empty()) {
    auto &[id, next] = stack.back();
    const Node &n = nodes[id];
    if (next == 0) {
      llvm::outs() << "("
                   << (n.async    ? "async-"
                       : n.urgent ? "urgent-"
                       : n.unsafe ? "unsafe-"
                                  : "")
                   << n.kind;
      if (!n.value.empty())
        llvm::outs() << " " << n.value;
    }
    if (next < n.children.size()) {
      llvm::outs() << " ";
      stack.emplace_back(n.children[next++], 0);
    } else {
      llvm::outs() << ")";
      stack.pop_back();
    }
  }
  llvm::outs() << "\n";
}
} // namespace alloy
