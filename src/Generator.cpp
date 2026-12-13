#include "Frontend.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <libxml/parser.h>
#include <llvm/Support/SaveAndRestore.h>
#include <memory>
#include <set>
#include <utility>
#include <variant>

namespace alloy {
namespace {
namespace fs = std::filesystem;
struct Failed {};
struct Decl {
  Id id;
  bool typed = false;
};
struct TypeInfo {
  Id type;
};
struct Sequence;
using Bytes = std::shared_ptr<std::string>;
using List = std::shared_ptr<Sequence>;
using Syntax = std::shared_ptr<const Tree>;
// Aliasing shared pointers keep the document alive for child nodes.
using Element = std::shared_ptr<xmlNode>;
using Value =
    std::variant<uint64_t, bool, Bytes, Decl, TypeInfo, List, Syntax, Element>;
struct Sequence {
  std::vector<Value> items;
};
struct Binding {
  Value value;
  bool writable;
};
using Scope = std::map<Text, Binding>;

// Declaration generation precedes type checking. Only syntax from the
// original import graph is visible during reflection. Queue new nodes until
// every generator has finished so no references into the input are invalidated.
class Generator {
  const Tree &input;
  const std::vector<Node> &nodes;
  std::unique_ptr<Analysis> types;
  Analysis &inspect() {
    if (!types)
      types = std::make_unique<Analysis>(inspectTypes(input, diag, target));
    if (diag.errors)
      throw Failed{};
    return *types;
  }
  Diagnostics &diag;
  Target target;
  BuildPlan *plan;
  std::vector<Scope> scopes;
  std::map<Text, Id> named, helpers;
  List declarations = std::make_shared<Sequence>();
  std::vector<Id> items;
  std::vector<Node> generated;
  size_t steps = 100000, bytes = 16 * 1024 * 1024, outputs = 0,
         tokensLeft = 200000;
  unsigned depth = 0;

  [[noreturn]] void fail(Id id, Text why) {
    diag.error(nodes[id].span, llvm::StringRef(why));
    throw Failed{};
  }
  void step(Id id) {
    if (!steps)
      fail(id, "generator evaluation limit exceeded");
    --steps;
  }
  void charge(Id id, size_t amount) {
    if (amount > bytes)
      fail(id, "generator allocation limit exceeded");
    bytes -= amount;
  }
  Bytes string(Id id, Text value) {
    charge(id, value.size() + 1);
    return std::make_shared<std::string>(value);
  }
  template <typename T> const T &as(Id id, const Value &v, Text what) {
    if (auto p = std::get_if<T>(&v))
      return *p;
    fail(id, what);
  }
  uint64_t integer(Id id, const Value &v) {
    return as<uint64_t>(id, v, "expected unsigned integer");
  }
  bool boolean(Id id, const Value &v) {
    return as<bool>(id, v, "expected boolean");
  }
  const std::string &text(Id id, const Value &v) {
    return *as<Bytes>(id, v, "expected string or byte buffer");
  }
  uint64_t number(Id id, Text value) {
    bool hex = value.starts_with("0x");
    if (hex)
      value.remove_prefix(2);
    uint64_t result;
    auto [last, ec] =
        std::from_chars(value.begin(), value.end(), result, hex ? 16 : 10);
    if (ec != std::errc{} || last != value.end())
      fail(id, "invalid or out-of-range generator integer");
    return result;
  }
  Binding *lookup(Text key) {
    for (auto i = scopes.rbegin(); i != scopes.rend(); ++i)
      if (auto it = i->find(key); it != i->end())
        return &it->second;
    return nullptr;
  }
  llvm::SMLoc location(Id id) {
    return llvm::SMLoc::getFromPointer(nodes[id].span.data());
  }
  std::string filename(Id id) {
    auto buffer = diag.source.FindBufferContainingLoc(location(id));
    return diag.source.getMemoryBuffer(buffer)->getBufferIdentifier().str();
  }
  Bytes readFile(Id id, const std::string &name) {
    if (name.empty() || name.contains('\0') || fs::path(name).is_absolute())
      fail(id, "expected a source-relative file name");
    std::error_code ec;
    auto file = filename(id);
    auto base = file == "<stdin>" ? fs::current_path(ec)
                                  : fs::canonical(file, ec).parent_path();
    if (ec)
      fail(id, "cannot resolve generator source directory");
    auto path = fs::canonical(base / name, ec);
    auto relative = path.lexically_relative(base);
    if (ec || relative.empty() || *relative.begin() == ".." ||
        !fs::is_regular_file(path, ec))
      fail(id, "expected a regular file inside the source directory");
    auto size = fs::file_size(path, ec);
    if (ec || size > 1024 * 1024)
      fail(id, "generator file exceeds 1 MiB");
    charge(id, size + 1);
    auto contents = std::make_shared<std::string>(size, '\0');
    std::ifstream input(path, std::ios::binary);
    if (!input.read(contents->data(), size) ||
        input.peek() != std::char_traits<char>::eof())
      fail(id, "could not read generator input");
    return contents;
  }

  Syntax syntax(Id id, const std::string &code) {
    if (++outputs > 1024 || code.size() > 1024 * 1024 || code.contains('\0'))
      fail(id, "invalid or excessive generated source");
    charge(id, code.size() + 1);
    auto loc = location(id);
    auto label = filename(id) + ":" +
                 std::to_string(diag.source.FindLineNumber(loc)) +
                 " <generated " + std::to_string(outputs) + ">";
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(code, label);
    auto source = buffer->getBuffer();
    diag.source.AddNewSourceBuffer(std::move(buffer), loc);
    auto tokens = lex(Text(source), diag);
    if (diag.errors)
      throw Failed{};
    if (tokens.size() > tokensLeft)
      fail(id, "generated token limit exceeded");
    tokensLeft -= tokens.size();
    auto tree = std::make_shared<Tree>(parse(tokens, diag));
    if (diag.errors)
      throw Failed{};
    for (auto item : tree->nodes[tree->root].children) {
      auto &n = tree->nodes[item];
      if (n.kind == "import" || n.kind == "c-import" || n.kind == "generator" ||
          n.kind == "meta") {
        diag.error(n.span,
                   "generated imports and nested generators are unsupported");
        throw Failed{};
      }
    }
    return tree;
  }
  void insert(Id id, const Value &v) {
    Syntax tree = std::holds_alternative<Syntax>(v) ? std::get<Syntax>(v)
                                                    : syntax(id, text(id, v));
    if (generated.size() + tree->nodes.size() > 200000)
      fail(id, "generated node limit exceeded");
    auto base = nodes.size() + generated.size();
    for (auto child : tree->nodes[tree->root].children)
      items.push_back(base + child);
    for (auto n : tree->nodes) {
      for (auto &child : n.children)
        child += base;
      // Inserted code has the access rights of the #run block inserting it.
      n.module = nodes[id].module;
      generated.push_back(std::move(n));
    }
  }

  Value typeMember(Id id, Id type, Text key) {
    auto &a = inspect();
    auto &layout = a.layouts[type];
    auto &s = a.shapes[type];
    auto t = s.name;
    if (key == "name")
      return string(id, layout.name);
    if (key == "size")
      return layout.size;
    if (key == "alignment")
      return layout.alignment;
    if (key == "kind") {
      Text kind = a.records.contains(t)        ? "struct"
                  : a.enumWidths.contains(t)   ? "enum"
                  : a.sums.contains(t)         ? "union"
                  : t == "[]<fixed>"           ? "array"
                  : t.starts_with("[]")        ? "slice"
                  : t.starts_with("&")         ? "reference"
                  : t.starts_with("*")         ? "pointer"
                  : t == "bool" || t == "void" ? t
                  : t.starts_with("f")         ? "float"
                                               : "integer";
      return string(id, kind);
    }
    if (key == "element" && s.element)
      return TypeInfo{s.element};
    if (key == "mutable")
      return t == "&mut" || t == "*mut" || t == "[]mut";
    if (key == "length" && t == "[]<fixed>")
      return s.length;
    if (key == "layout" && t == "[]<fixed>")
      return string(id, s.soa ? "soa" : "aos");
    if (key == "fields" && a.records.contains(t))
      return reflect(id, key, Decl{a.records.at(t), true});
    if (key == "variants" && (a.enumWidths.contains(t) || a.sums.contains(t)) &&
        named.contains(t))
      return reflect(id, key, Decl{named.at(t), true});
    fail(id, "property unavailable on this type");
  }
  Value member(Id id, const Value &value) {
    auto key = nodes[id].value;
    if (key == "len") {
      if (auto list = std::get_if<List>(&value))
        return uint64_t((*list)->items.size());
      return uint64_t(text(id, value).size());
    }
    if (auto type = std::get_if<TypeInfo>(&value))
      return typeMember(id, type->type, key);
    auto d = as<Decl>(id, value, "expected reflected declaration");
    auto &n = nodes[d.id];
    if (key == "file")
      return string(id, filename(d.id));
    if (key == "line" || key == "column") {
      auto pos = diag.source.getLineAndColumn(location(d.id));
      return uint64_t(key == "line" ? pos.first : pos.second);
    }
    if (key == "mutable")
      return n.kind == "mut" || n.kind == "mut-param";
    if (key == "value" && n.kind == "variant" &&
        inspect().discriminants.contains(d.id))
      return inspect().discriminants.at(d.id);
    if (key == "offset" && n.kind == "field")
      return inspect().offsets.at(d.id);
    if (key == "type" && n.kind == "field" && d.typed)
      return TypeInfo{inspect().typeIds.at(d.id)};
    if (key == "attributes" && n.kind == "field") {
      auto list = std::make_shared<Sequence>();
      for (auto child : n.children)
        if (nodes[child].kind == "attribute")
          append(id, list, Decl{child});
      return list;
    }
    if (key == "args" && n.kind == "attribute") {
      auto list = std::make_shared<Sequence>();
      for (auto child : n.children) {
        auto v = nodes[child].value;
        if (v.starts_with('"'))
          append(id, list, string(id, decodeString(v)));
        else
          append(id, list, string(id, v));
      }
      return list;
    }
    if (key == "name")
      return string(id, n.value);
    if (key == "kind")
      return string(id, n.kind);
    if (key == "source")
      return string(id, n.span);
    if (key == "type") {
      if (n.kind == "field" || n.kind == "param" || n.kind == "mut-param" ||
          n.kind == "shared")
        return string(id, nodes[n.children[0]].span);
      if (n.kind == "register")
        return string(id, nodes[n.children.back()].span);
      if (n.kind == "function" || n.kind == "prototype") {
        for (auto p : n.children)
          if (nodes[p].kind == "result")
            return string(id, nodes[nodes[p].children.front()].span);
        return string(id, "void");
      }
      if ((n.kind == "constant" || n.kind == "binding" || n.kind == "mut") &&
          n.children.size() == 2)
        return string(id, nodes[n.children.front()].span);
      if (n.kind == "variant" && !n.children.empty() &&
          nodes[n.children.front()].kind != "literal")
        return string(id, nodes[n.children.front()].span);
      return string(id, "");
    }
    fail(id, "unknown reflection property");
  }
  void append(Id id, const List &list, Value item) {
    charge(id, sizeof(Value));
    if (list->items.size() >= 65536)
      fail(id, "generator sequence limit exceeded");
    list->items.push_back(std::move(item));
  }
  Decl declaration(Id id, const Value &arg) {
    if (auto d = std::get_if<Decl>(&arg))
      return *d;
    auto it = named.find(text(id, arg));
    if (it == named.end())
      fail(id, "unknown reflected declaration");
    return {it->second};
  }
  Value reflect(Id id, Text op, const Value &arg) {
    auto decl = declaration(id, arg);
    if (op == "decl")
      return decl;
    auto &n = nodes[decl.id];
    if ((op == "fields" && n.kind != "struct") ||
        (op == "params" && n.kind != "function" && n.kind != "prototype") ||
        (op == "variants" && n.kind != "enum" && n.kind != "union"))
      fail(id, "wrong declaration kind for reflection");
    auto list = std::make_shared<Sequence>();
    for (auto child : n.children) {
      auto kind = nodes[child].kind;
      if (kind == "field" || kind == "variant" || kind == "param" ||
          kind == "mut-param")
        append(id, list, Decl{child, decl.typed});
    }
    return list;
  }
  Element xml(Id id, const std::string &input) {
    if (input.size() > 1024 * 1024 || input.contains('\0') ||
        input.contains("<!DOCTYPE"))
      fail(id, "expected UTF-8 XML without a DTD, up to 1 MiB");
    // No DTD processing, entity substitution, XInclude or external resources.
    int options = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING;
#if LIBXML_VERSION >= 21300
    options |= XML_PARSE_NO_XXE;
#endif
    std::shared_ptr<xmlDoc> doc(
        xmlReadMemory(input.data(), input.size(), nullptr, "UTF-8", options),
        xmlFreeDoc);
    if (!doc || doc->intSubset || doc->extSubset ||
        !xmlDocGetRootElement(doc.get()))
      fail(id, "invalid generator XML");
    return Element(doc, xmlDocGetRootElement(doc.get()));
  }
  Value children(Id id, Text op, const Value &parent, const std::string &name) {
    auto &element = as<Element>(id, parent, "expected XML element");
    auto found = std::make_shared<Sequence>();
    for (auto child = element->children; child; child = child->next) {
      step(id);
      if (child->type == XML_ELEMENT_NODE &&
          name == reinterpret_cast<const char *>(child->name))
        append(id, found, Element(element, child));
    }
    if (op == "xml_children")
      return found;
    if (found->items.size() != 1)
      fail(id, "expected exactly one XML child named " + name);
    if (op == "xml_child")
      return found->items.front();
    auto node = std::get<Element>(found->items.front());
    auto content = string(id, "");
    for (auto part = node->children; part; part = part->next) {
      if (part->type == XML_COMMENT_NODE)
        continue;
      if (part->type != XML_TEXT_NODE && part->type != XML_CDATA_SECTION_NODE)
        fail(id, "expected plain XML text");
      Text piece(reinterpret_cast<const char *>(part->content));
      charge(id, piece.size());
      *content += piece;
    }
    return string(id, Text(llvm::StringRef(*content).trim()));
  }
  struct Returned {
    Value value;
  };
  unsigned calls = 0;
  Value helper(Id id, Id fn, const std::vector<Value> &args) {
    if (calls >= 64)
      fail(id, "generator call depth exceeded");
    llvm::SaveAndRestore guard(calls, calls + 1);
    auto &parts = nodes[fn].children;
    if (args.size() + 1 != parts.size())
      fail(id, "wrong #meta argument count");
    Scope parameters;
    for (size_t i = 0; i < args.size(); ++i)
      parameters.emplace(nodes[parts[i]].value, Binding{args[i], false});
    // A helper sees only its parameters, local scopes and module declarations.
    auto caller = std::exchange(scopes, {});
    try {
      block(parts.back(), std::move(parameters));
    } catch (Returned &result) {
      scopes = std::move(caller);
      return std::move(result.value);
    }
    fail(id, "#meta function did not return a value");
  }
  static const std::map<Text, unsigned> &builtins() {
    static const std::map<Text, unsigned> arities{
        {"target", 0},    {"pointer_bits", 0}, {"declarations", 0},
        {"type_info", 1}, {"decl", 1},         {"fields", 1},
        {"params", 1},    {"variants", 1},     {"str", 1},
        {"parse_int", 1}, {"trim", 1},         {"lower", 1},
        {"upper", 1},     {"contains", 2},     {"split", 2},
        {"replace", 3},   {"identifier", 1},   {"quote", 1},
        {"alloc", 1},     {"read_file", 1},    {"byte_array", 1},
        {"syntax", 1},    {"xml", 1},          {"xml_children", 2},
        {"xml_child", 2}, {"xml_text", 2},     {"board", 0}};
    return arities;
  }
  Value call(Id id) {
    auto &c = nodes[id].children;
    auto &fn = nodes[c.front()];
    if (fn.kind != "name")
      fail(id, "expected a named generator builtin");
    auto op = fn.value;
    auto builtin = builtins().find(op);
    if (builtin == builtins().end() && !helpers.contains(op))
      fail(id, "unknown generator builtin or #meta function '" +
                   std::string(op) + "'");
    if (builtin != builtins().end() && builtin->second != c.size() - 1)
      fail(id, "wrong generator argument count");
    if (op == "type_info") {
      auto &a = inspect();
      auto &arg = nodes[c[1]];
      Text name = arg.value;
      Value v;
      if (arg.kind != "name" || lookup(name)) {
        v = eval(c[1]);
        if (auto info = std::get_if<TypeInfo>(&v))
          return *info;
        if (auto d = std::get_if<Decl>(&v)) {
          if (nodes[d->id].kind == "field")
            return TypeInfo{a.typeIds[d->id]};
          name = nodes[d->id].value;
        } else
          name = text(id, v);
      }
      if (!a.namedTypes.contains(name))
        fail(id, "expected a declared type");
      return TypeInfo{a.namedTypes.at(name)};
    }
    std::vector<Value> args;
    for (size_t i = 1; i < c.size(); ++i)
      args.push_back(eval(c[i]));
    if (auto fn = helpers.find(op); fn != helpers.end())
      return helper(id, fn->second, args);
    if (args.empty()) {
      if (op == "board")
        return string(id, plan ? plan->board : Text{});
      if (op == "declarations")
        return declarations;
      if (op == "pointer_bits")
        return uint64_t(target == Target::Host ? sizeof(void *) * 8 : 32);
      return string(id, targetName(target));
    }
    if (op == "xml_child" || op == "xml_children" || op == "xml_text") {
      return children(id, op, args[0], text(id, args[1]));
    }
    auto &arg = args.front();
    if (op == "fields" || op == "variants" || op == "params" || op == "decl")
      return reflect(id, op, arg);
    if (op == "str") {
      if (auto n = std::get_if<uint64_t>(&arg))
        return string(id, std::to_string(*n));
      if (auto b = std::get_if<bool>(&arg))
        return string(id, *b ? "true" : "false");
      return as<Bytes>(id, arg, "expected scalar generator value");
    }
    if (op == "alloc") {
      auto n = integer(id, arg);
      if (n > 1024 * 1024)
        fail(id, "generator buffer exceeds 1 MiB");
      charge(id, n + 1);
      return std::make_shared<std::string>(n, '\0');
    }
    auto &s = text(id, arg);
    charge(id, s.size());
    if (op == "xml")
      return xml(id, s);
    if (op == "read_file")
      return readFile(id, s);
    if (op == "syntax")
      return syntax(id, s);
    if (op == "parse_int")
      return number(id, s);
    if (op == "trim")
      return string(id, Text(llvm::StringRef(s).trim()));
    if (op == "upper" || op == "lower") {
      auto copy = string(id, s);
      for (auto &ch : *copy) {
        if (op == "upper" && ch >= 'a' && ch <= 'z')
          ch -= 'a' - 'A';
        if (op == "lower" && ch >= 'A' && ch <= 'Z')
          ch += 'a' - 'A';
      }
      return copy;
    }
    if (op == "identifier") {
      if (!isIdentifier(s))
        fail(id, "invalid generated identifier");
      return arg;
    }
    if (op == "contains" || op == "split" || op == "replace") {
      auto &sep = text(id, args[1]);
      if (sep.empty())
        fail(id, "expected nonempty separator");
      if (op == "contains")
        return s.contains(sep);
      auto parts = std::make_shared<Sequence>();
      auto result = string(id, "");
      size_t pos = 0;
      while (true) {
        auto end = s.find(sep, pos);
        auto piece = Text(s).substr(pos, end - pos);
        if (op == "split")
          append(id, parts, string(id, piece));
        else {
          charge(id, piece.size());
          *result += piece;
          if (end != Text::npos) {
            auto &replacement = text(id, args[2]);
            charge(id, replacement.size());
            *result += replacement;
          }
        }
        if (end == Text::npos)
          break;
        pos = end + sep.size();
      }
      if (op == "split")
        return parts;
      return result;
    }
    if (op == "quote") {
      charge(id, 2 * s.size() + 2);
      auto result = std::make_shared<std::string>(1, '"');
      for (char ch : s) {
        switch (ch) {
        case '\n':
          *result += "\\n";
          break;
        case '\r':
          *result += "\\r";
          break;
        case '\t':
          *result += "\\t";
          break;
        case '\0':
          *result += "\\0";
          break;
        case '"':
        case '\\':
          *result += '\\';
          [[fallthrough]];
        default:
          *result += ch;
        }
      }
      *result += '"';
      return result;
    }
    if (op == "byte_array") {
      charge(id, s.size() * 4);
      auto result = string(id, "[");
      for (unsigned char ch : s) {
        if (result->size() > 1)
          *result += ",";
        *result += std::to_string(ch);
      }
      *result += "]";
      return result;
    }
    fail(id, "unknown generator builtin");
  }

  Value binary(Id id, Text op, const Value &lhs, const Value &rhs) {
    if (op == "==" || op == "!=") {
      if (lhs.index() != rhs.index())
        fail(id, "incompatible generator operands");
      bool equal;
      if (auto b = std::get_if<bool>(&lhs))
        equal = *b == boolean(id, rhs);
      else if (auto t = std::get_if<TypeInfo>(&lhs))
        equal = t->type == std::get<TypeInfo>(rhs).type;
      else if (auto n = std::get_if<uint64_t>(&lhs))
        equal = *n == integer(id, rhs);
      else {
        auto &s = text(id, lhs);
        charge(id, s.size());
        equal = s == text(id, rhs);
      }
      return op == "==" ? equal : !equal;
    }
    if (op == "+" && std::holds_alternative<Bytes>(lhs)) {
      auto &s = text(id, lhs);
      auto &t = text(id, rhs);
      charge(id, s.size() + t.size() + 1);
      return std::make_shared<std::string>(s + t);
    }
    auto a = integer(id, lhs), b = integer(id, rhs);
    if (op == "<")
      return a < b;
    if (op == ">")
      return a > b;
    if (op == "<=")
      return a <= b;
    if (op == ">=")
      return a >= b;
    if (op == "|")
      return a | b;
    if (op == "&")
      return a & b;
    if (op == "^")
      return a ^ b;
    if (op == "<<<")
      return std::rotl(a, static_cast<int>(b % 64));
    if (op == ">>>")
      return std::rotr(a, static_cast<int>(b % 64));
    if ((op == "<<" || op == ">>") && b >= 64)
      fail(id, "generator shift out of range");
    if (op == "<<")
      return a << b;
    if (op == ">>")
      return a >> b;
    if ((op == "/" || op == "%") && !b)
      fail(id, "generator division by zero");
    if (op == "/")
      return a / b;
    if (op == "%")
      return a % b;
    if (op == "+" && a <= UINT64_MAX - b)
      return a + b;
    if (op == "-" && a >= b)
      return a - b;
    if (op == "*" && (!b || a <= UINT64_MAX / b))
      return a * b;
    fail(id, "generator integer overflow");
  }
  Value eval(Id id) {
    step(id);
    if (depth >= 256)
      fail(id, "generator expression nesting limit exceeded");
    llvm::SaveAndRestore guard(depth, depth + 1);
    auto &n = nodes[id];
    auto &c = n.children;
    auto op = n.value;
    if (n.kind == "name") {
      if (auto binding = lookup(op))
        return binding->value;
      if (auto it = named.find(op); it != named.end())
        return Decl{it->second};
      fail(id, "unknown generator name");
    }
    if (n.kind == "literal") {
      if (op == "true" || op == "false")
        return op == "true";
      if (!op.starts_with('"'))
        return number(id, op);
      charge(id, op.size());
      return std::make_shared<std::string>(decodeString(op));
    }
    if (n.kind == "call")
      return call(id);
    if (n.kind == "member")
      return member(id, eval(c.front()));
    if (n.kind == "index") {
      auto base = eval(c[0]);
      auto i = integer(id, eval(c[1]));
      if (auto list = std::get_if<List>(&base)) {
        if (i >= (*list)->items.size())
          fail(id, "generator index out of bounds");
        return (*list)->items[i];
      }
      auto &s = text(id, base);
      if (i >= s.size())
        fail(id, "generator index out of bounds");
      return uint64_t(static_cast<unsigned char>(s[i]));
    }
    if (n.kind == "slice" && op == "[]") {
      auto base = eval(c.front());
      auto &s = text(id, base);
      auto begin = nodes[c[1]].kind == "omitted" ? 0 : integer(id, eval(c[1]));
      auto end =
          nodes[c[2]].kind == "omitted" ? s.size() : integer(id, eval(c[2]));
      if (begin > end || end > s.size())
        fail(id, "generator slice out of bounds");
      return string(id, Text(s).substr(begin, end - begin));
    }
    if (n.kind == "unary" && op == "!")
      return !boolean(id, eval(c[0]));
    if (n.kind == "unary" && op == "~")
      return ~integer(id, eval(c[0]));
    if (n.kind == "binary") {
      auto x = eval(c.front());
      if (op == "&&")
        return boolean(id, x) && boolean(id, eval(c[1]));
      if (op == "||")
        return boolean(id, x) || boolean(id, eval(c[1]));
      return binary(id, op, x, eval(c[1]));
    }
    fail(id, "unsupported generator expression");
  }
  void assign(Id id) {
    auto &n = nodes[id];
    auto &lhs = nodes[n.children[0]];
    bool indexed = lhs.kind == "index";
    auto &name = indexed ? nodes[lhs.children.front()] : lhs;
    auto dest = lookup(name.value);
    if (name.kind != "name" || !dest || !dest->writable)
      fail(id, "expected a mutable generator binding");
    auto op = n.value.substr(0, n.value.size() - 1);
    auto rhs = eval(n.children[1]);
    if (!indexed) {
      if (!op.empty())
        rhs = binary(id, op, dest->value, rhs);
      if (dest->value.index() != rhs.index())
        fail(id, "generator assignment type mismatch");
      dest->value = std::move(rhs);
      return;
    }
    auto i = integer(id, eval(lhs.children[1]));
    auto &s = text(id, dest->value);
    if (i >= s.size())
      fail(id, "generator index out of bounds");
    if (!op.empty())
      rhs = binary(id, op, uint64_t(static_cast<unsigned char>(s[i])), rhs);
    auto byte = integer(id, rhs);
    if (byte > 255)
      fail(id, "generator byte out of range");
    // Bindings and iteration snapshots have value semantics.
    auto &storage = std::get<Bytes>(dest->value);
    if (storage.use_count() > 1)
      storage = string(id, s);
    (*storage)[i] = static_cast<char>(byte);
  }
  void loop(Id id) {
    auto &n = nodes[id];
    auto &seq = nodes[n.children.front()];
    auto iteration = [&](Value v) {
      step(id);
      block(n.children.back(), {{n.value, {std::move(v), false}}});
    };
    if (seq.kind == "range") {
      auto first = integer(id, eval(seq.children[0]));
      auto end = integer(id, eval(seq.children[1]));
      for (auto i = first; i < end; ++i)
        iteration(i);
    } else {
      auto value = eval(n.children.front());
      if (auto list = std::get_if<List>(&value)) {
        for (auto &item : (*list)->items)
          iteration(item);
      } else
        for (unsigned char ch : text(id, value))
          iteration(uint64_t(ch));
    }
  }
  void diagnostic(Id id) {
    auto &n = nodes[id];
    if (n.value == "#assert") {
      if (boolean(id, eval(n.children.front())))
        return;
      if (n.children.size() == 1)
        fail(id, "generator assertion failed");
    }
    auto value = eval(n.children.back());
    auto &message = text(id, value);
    if (message.size() > 4096 || message.contains('\0'))
      fail(id, "invalid generator message");
    if (n.value == "#print") {
      if (++prints > 256)
        fail(id, "generator print limit exceeded");
      llvm::errs() << message << "\n";
      return;
    }
    if (n.value != "#warning")
      fail(id, message);
    if (++warnings > 32)
      fail(id, "generator warning limit exceeded");
    diag.source.PrintMessage(llvm::errs(), location(id),
                             llvm::SourceMgr::DK_Warning, message, {}, {},
                             false);
  }
  unsigned warnings = 0, prints = 0;
  void buildStep(Id id) {
    auto &c = nodes[id].children;
    if (!plan || calls || nodes[id].kind != "call" ||
        nodes[c.front()].kind != "name")
      fail(id, "expected a project action in alloyc project");
    auto action = nodes[c.front()].value;
    if (plan->steps.size() >= 256)
      fail(id, "project action limit exceeded");
    BuildStep step{action, nodes[id].span, {}};
    for (size_t i = 1; i < c.size(); ++i) {
      auto arg = eval(c[i]);
      auto &s = text(id, arg);
      if (s.empty() || s.size() > 4096 || s.contains('\0'))
        fail(id, "invalid project path");
      charge(id, s.size());
      step.args.push_back(s);
    }
    plan->steps.push_back(std::move(step));
  }
  void block(Id id, Scope scope = {}) {
    if (depth >= 256)
      fail(id, "generator nesting limit exceeded");
    llvm::SaveAndRestore guard(depth, depth + 1);
    scopes.push_back(std::move(scope));
    for (auto child : nodes[id].children) {
      step(child);
      auto &n = nodes[child];
      auto &c = n.children;
      if (n.kind == "binding" || n.kind == "mut" || n.kind == "constant") {
        if (c.size() != 1)
          fail(child, "generator bindings use inferred types");
        Binding b{eval(c.back()), n.kind == "mut"};
        if (!scopes.back().emplace(n.value, std::move(b)).second)
          fail(child, "duplicate generator binding");
      } else if (n.kind == "expr")
        buildStep(c.front());
      else if (n.kind == "assign")
        assign(child);
      else if (n.kind == "for")
        loop(child);
      else if (n.kind == "if") {
        if (boolean(child, eval(c[0])))
          block(c[1]);
        else if (c.size() == 3)
          block(c[2]);
      } else if (n.kind == "while") {
        while (boolean(child, eval(c[0])))
          block(c[1]);
      } else if (n.kind == "return") {
        if (!calls || c.empty())
          fail(child, "expected a value return inside #meta");
        throw Returned{eval(c.front())};
      } else if (n.kind == "emit") {
        if (calls)
          fail(child, "use #insert in a #run block");
        insert(child, eval(c.front()));
      } else if (n.kind == "diagnostic")
        diagnostic(child);
      else
        fail(child, "unsupported generator statement");
    }
    scopes.pop_back();
  }
  void record(Id id) {
    auto &n = nodes[id];
    if (n.kind == "meta") {
      if (builtins().contains(n.value))
        fail(id, "cannot shadow a generator builtin");
      if (!helpers.emplace(n.value, id).second)
        fail(id, "duplicate #meta function");
      std::set<Text> names;
      for (auto p : n.children)
        if (nodes[p].kind == "meta-param" &&
            !names.insert(nodes[p].value).second)
          fail(p, "duplicate #meta parameter");
    } else if (n.kind == "unsafe" || n.kind == "test" ||
               n.kind == "interrupt" || n.kind == "foreign") {
      for (auto child : n.children)
        record(child);
    } else if (n.kind != "generator" && n.kind != "static-assert" &&
               n.kind != "insert") {
      append(id, declarations, Decl{id});
      named.try_emplace(n.value, id);
    }
  }

public:
  Generator(Tree &tree, Diagnostics &diag, Target target, BuildPlan *plan)
      : input(tree), nodes(tree.nodes), diag(diag), target(target), plan(plan) {
  }
  void run(Tree &tree) {
    auto &source = nodes[tree.root].children;
    if (std::ranges::none_of(source, [&](Id id) {
          return nodes[id].kind == "generator" || nodes[id].kind == "meta";
        }))
      return;
    for (auto id : source)
      record(id);
    for (auto id : source) {
      if (nodes[id].kind == "generator")
        block(nodes[id].children.front());
      else if (nodes[id].kind != "meta")
        items.push_back(id);
    }
    tree.nodes[tree.root].children = std::move(items);
    tree.nodes.insert(tree.nodes.end(),
                      std::make_move_iterator(generated.begin()),
                      std::make_move_iterator(generated.end()));
  }
};
} // namespace
void runGenerators(Tree &tree, Diagnostics &diag, Target target,
                   BuildPlan *plan) {
  try {
    Generator(tree, diag, target, plan).run(tree);
  } catch (Failed &) {
  }
}
} // namespace alloy
