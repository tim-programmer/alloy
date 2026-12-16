#include "Names.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <libxml/parser.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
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
// Text copied from an input file remembers where each piece came from, so a
// later error in generated code can point back at the input.
struct Blob : std::string {
  using std::string::string;
  using std::string::operator=;
  Blob(std::string s) : std::string(std::move(s)) {}
  explicit Blob(Text s) : std::string(s) {}
  std::vector<Diagnostics::Generated::Input> origins;
};
// The chain of generator calls that produced a value, innermost first.
struct Frame {
  Text site;
  std::shared_ptr<const Frame> caller;
};
using Trace = std::shared_ptr<const Frame>;
// Source of one declaration assembled from validated parts.
struct Fragment {
  Blob code;
  Trace trace;
};
struct Sequence;
using Bytes = std::shared_ptr<Blob>;
using Declaration = std::shared_ptr<const Fragment>;
using List = std::shared_ptr<Sequence>;
using Syntax = std::shared_ptr<const Tree>;
// Aliasing shared pointers keep the document alive for child nodes.
using Element = std::shared_ptr<xmlNode>;
// An integer below zero. Others are a uint64_t.
struct Negative {
  int64_t value;
};
using Value = std::variant<uint64_t, Negative, bool, Bytes, Decl, TypeInfo,
                           List, Syntax, Element, Declaration>;
// Wide enough for every sum, difference and product.
using Wide = llvm::APInt;
std::optional<Wide> wide(const Value &v) {
  if (auto n = std::get_if<uint64_t>(&v))
    return Wide(130, *n);
  if (auto n = std::get_if<Negative>(&v))
    return Wide(130, static_cast<uint64_t>(n->value), true);
  return {};
}
bool sameKind(const Value &a, const Value &b) {
  return a.index() == b.index() || (wide(a) && wide(b));
}
struct Sequence {
  std::vector<Value> items;
  unsigned nesting = 1;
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
  // Device descriptions have a separate budget because they can exceed all
  // other generator input by orders of magnitude.
  static constexpr size_t fileLimit = 1024 * 1024,
                          documentLimit = 32 * 1024 * 1024;
  size_t steps, bytes = 16 * 1024 * 1024, outputs = 0, tokensLeft = 200000,
                documentBytes = documentLimit;
  unsigned depth = 0;
  Trace trace;
  struct File {
    Text text;
    unsigned buffer;
    Element document;
  };
  std::map<std::string, File> files;
  std::vector<std::string> inputs;

  [[noreturn]] void fail(Id id, Text why,
                         std::initializer_list<const Blob *> about = {}) {
    diag.error(nodes[id].span, llvm::StringRef(why));
    unsigned shown = 0;
    for (auto blob : about)
      for (auto &piece : blob->origins)
        if (shown++ < 3)
          diag.note(piece.from, "input is here");
    callers(trace);
    throw Failed{};
  }
  [[noreturn]] void fail(Id id, Text why, const Element &element) {
    diag.error(nodes[id].span, llvm::StringRef(why));
    if (auto at = position(element.get()))
      diag.note(at, "input is here");
    callers(trace);
    throw Failed{};
  }
  void callers(Trace at) {
    for (unsigned i = 0; at && i < 8; ++i, at = at->caller)
      diag.note(at->site.data(), "called from here");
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
    return std::make_shared<Blob>(value);
  }
  // Copy a range together with the origins of its bytes.
  Bytes slice(Id id, const Blob &from, size_t at, size_t size) {
    auto out = string(id, Text(from).substr(at, size));
    for (auto piece : from.origins) {
      auto begin = std::max(piece.at, at);
      auto end = std::min(piece.at + piece.size, at + size);
      if (begin < end)
        origin(id, *out, begin - at, end - begin,
               piece.from + (begin - piece.at));
    }
    return out;
  }
  void origin(Id id, Blob &to, size_t at, size_t size, const char *from) {
    if (!to.origins.empty()) {
      auto &last = to.origins.back();
      if (last.at + last.size == at && last.from + last.size == from) {
        last.size += size;
        return;
      }
    }
    charge(id, sizeof(to.origins[0]));
    to.origins.push_back({at, size, from});
  }
  void extend(Id id, Blob &to, const Blob &from) {
    charge(id, from.size());
    auto base = to.size();
    to += from;
    for (auto piece : from.origins)
      origin(id, to, base + piece.at, piece.size, piece.from);
  }
  template <typename T> const T &as(Id id, const Value &v, Text what) {
    if (auto p = std::get_if<T>(&v))
      return *p;
    fail(id, what);
  }
  uint64_t integer(Id id, const Value &v) {
    if (auto n = std::get_if<Negative>(&v))
      fail(id, "expected an integer that is not negative, found " +
                   std::to_string(n->value));
    return as<uint64_t>(id, v, "expected unsigned integer");
  }
  // Either kind of integer.
  Wide number(Id id, const Value &v) {
    if (auto n = wide(v))
      return *n;
    fail(id, "expected integer");
  }
  Value narrowed(Id id, const Wide &n) {
    if (!n.isNegative() && n.getActiveBits() <= 64)
      return n.getZExtValue();
    if (n.isNegative() && n.getSignificantBits() <= 64)
      return Negative{n.getSExtValue()};
    fail(id, "generator integer overflow");
  }
  bool boolean(Id id, const Value &v) {
    return as<bool>(id, v, "expected boolean");
  }
  const Blob &text(Id id, const Value &v) {
    return *as<Bytes>(id, v, "expected string or byte buffer");
  }
  uint64_t number(Id id, Text value, const Blob *source = nullptr) {
    bool hex = value.starts_with("0x");
    if (hex)
      value.remove_prefix(2);
    uint64_t result;
    auto [last, ec] = std::from_chars(value.data(), value.data() + value.size(),
                                      result, hex ? 16 : 10);
    if (ec != std::errc{} || last != value.data() + value.size())
      source ? fail(id, "invalid or out-of-range generator integer", {source})
             : fail(id, "invalid or out-of-range generator integer");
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
  // Each file is read once, so every use in a compilation sees the same bytes.
  File &open(Id id, const Blob &name, size_t limit) {
    if (name.empty() || name.contains('\0') ||
        fs::path(Text(name)).is_absolute())
      fail(id, "expected a source-relative file name");
    if (diag.isolated) {
      std::string key(name);
      if (!diag.documents || !diag.documents->contains(key))
        fail(id, "files are unavailable here");
      auto [entry, fresh] = files.try_emplace(key);
      if (fresh) {
        auto buffer =
            llvm::MemoryBuffer::getMemBufferCopy(diag.documents->at(key), key);
        entry->second.text = Text(buffer->getBuffer());
        entry->second.buffer =
            diag.source.AddNewSourceBuffer(std::move(buffer), {});
      }
      if (entry->second.text.size() > limit)
        fail(id, "generator file is too large");
      return entry->second;
    }
    std::error_code ec;
    auto file = filename(id);
    auto base = file == "<stdin>" ? fs::current_path(ec)
                                  : fs::canonical(file, ec).parent_path();
    if (ec)
      fail(id, "cannot resolve generator source directory");
    auto path = fs::canonical(base / Text(name), ec);
    auto relative = path.lexically_relative(base);
    if (ec || relative.empty() || *relative.begin() == ".." ||
        !fs::is_regular_file(path, ec))
      fail(id, "expected a regular file inside the source directory");
    auto size = fs::file_size(path, ec);
    if (ec || size > limit)
      fail(id,
           "generator file exceeds " + std::to_string(limit >> 20) + " MiB");
    auto [entry, fresh] = files.try_emplace(path.string());
    if (fresh) {
      std::string contents(size, '\0');
      std::ifstream input(path, std::ios::binary);
      if (!input.read(contents.data(), size) ||
          input.peek() != std::char_traits<char>::eof())
        fail(id, "could not read generator input");
      auto buffer =
          llvm::MemoryBuffer::getMemBufferCopy(contents, path.string());
      entry->second.text = Text(buffer->getBuffer());
      entry->second.buffer =
          diag.source.AddNewSourceBuffer(std::move(buffer), {});
    }
    // Record the name used to reach the file, which may be a symlink.
    auto opened = (base / Text(name)).string();
    if (std::ranges::find(inputs, opened) == inputs.end())
      inputs.push_back(opened);
    if (entry->second.text.size() > limit)
      fail(id,
           "generator file exceeds " + std::to_string(limit >> 20) + " MiB");
    return entry->second;
  }
  Bytes readFile(Id id, const Blob &name) {
    auto &file = open(id, name, fileLimit);
    auto out = string(id, file.text);
    if (!file.text.empty() && !file.text.contains('\0'))
      origin(id, *out, 0, out->size(), file.text.data());
    return out;
  }
  Value readDocument(Id id, const Blob &name) {
    auto &file = open(id, name, documentLimit);
    if (!file.document) {
      if (file.text.size() > documentBytes)
        fail(id, "generator XML budget exceeded");
      documentBytes -= file.text.size();
      file.document = document(id, file.text, file.buffer);
    }
    return file.document;
  }

  std::vector<Text> sites(Id id, Trace at) {
    std::vector<Text> out{nodes[id].span};
    for (; at && out.size() < 8; at = at->caller)
      out.push_back(at->site);
    charge(id, out.size() * sizeof(Text));
    return out;
  }
  Syntax syntax(Id id, const Blob &code) {
    return syntax(id, code, {{0, sites(id, trace)}});
  }
  Syntax syntax(Id id, const Blob &code,
                std::vector<Diagnostics::Generated::Part> parts) {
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
    diag.generated[source.data()] = {Text(source), code.origins,
                                     std::move(parts)};
    auto tokens = lex(Text(source), diag);
    if (diag.errors)
      throw Failed{};
    if (tokens.size() > tokensLeft)
      fail(id, "generated token limit exceeded");
    tokensLeft -= tokens.size();
    auto found = input.scopes.find(nodes[id].module);
    auto scope = found == input.scopes.end() ? nullptr : found->second.get();
    auto tree = std::make_shared<Tree>(parse(tokens, diag, scope));
    if (diag.errors)
      throw Failed{};
    if (scope) {
      applyScope(tree->nodes, tree->root, *scope, diag);
      if (diag.errors)
        throw Failed{};
      std::erase_if(tree->nodes[tree->root].children, [&](Id item) {
        return scope->elsewhere && leftOut(tree->nodes[item]);
      });
    }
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
  // Parse neighbouring declarations together. A large device description
  // would otherwise need one source buffer per constant.
  void insert(Id id, const std::vector<Value> &list) {
    Blob code;
    std::vector<Diagnostics::Generated::Part> parts;
    auto flush = [&] {
      if (parts.empty())
        return;
      auto count = parts.size();
      auto tree = syntax(id, std::exchange(code, {}), std::exchange(parts, {}));
      if (tree->nodes[tree->root].children.size() != count)
        fail(id, "malformed structured declaration");
      splice(id, tree);
    };
    for (auto &item : list) {
      step(id);
      auto decl = std::get_if<Declaration>(&item);
      if (!decl) {
        flush();
        insert(id, item);
        continue;
      }
      if (code.size() + (*decl)->code.size() > fileLimit / 2)
        flush();
      parts.push_back({code.size(), {}});
      for (auto at = (*decl)->trace; at && parts.back().sites.size() < 8;
           at = at->caller)
        parts.back().sites.push_back(at->site);
      charge(id, parts.back().sites.size() * sizeof(Text));
      extend(id, code, (*decl)->code);
    }
    flush();
  }
  void insert(Id id, const Value &v) {
    if (auto list = std::get_if<List>(&v))
      insert(id, (*list)->items);
    else if (std::holds_alternative<Declaration>(v))
      insert(id, std::vector<Value>{v});
    else
      splice(id, std::holds_alternative<Syntax>(v) ? std::get<Syntax>(v)
                                                   : syntax(id, text(id, v)));
  }
  void splice(Id id, const Syntax &tree) {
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
                  : t.starts_with("(")         ? "function"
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
          n.kind == "shared" || n.kind == "protected")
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
    if (auto inner = std::get_if<List>(&item)) {
      list->nesting = std::max(list->nesting, (*inner)->nesting + 1);
      if (list->nesting > 64)
        fail(id, "generator list nesting limit exceeded");
    }
    list->items.push_back(std::move(item));
  }
  Decl declaration(Id id, const Value &arg) {
    if (auto d = std::get_if<Decl>(&arg))
      return *d;
    if (auto found = declared(id, text(id, arg)))
      return {*found};
    fail(id, "unknown reflected declaration");
  }
  // A typedef in a C header names the struct itself.
  Text unaliased(Text name) const {
    auto it = input.aliases.find(name);
    return it == input.aliases.end() ? name : it->second;
  }
  std::optional<Id> declared(Id id, Text name) {
    if (auto it = named.find(unaliased(name)); it != named.end())
      return it->second;
    explain(id, name);
    return std::nullopt;
  }
  // Fails with the reason if a C header declares what Alloy cannot import.
  void explain(Id id, Text name) {
    if (auto it = input.unavailable.find(name); it != input.unavailable.end())
      fail(id, it->second);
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
  // Map an element to its tag in the file it was read from, if known.
  const char *position(const xmlNode *element) {
    auto buffer = static_cast<unsigned>(
        reinterpret_cast<uintptr_t>(element->doc->_private));
    auto line = xmlGetLineNo(element);
    if (!buffer || line <= 0)
      return nullptr;
    auto start = diag.source.FindLocForLineAndColumn(buffer, line, 1);
    if (!start.isValid())
      return nullptr;
    auto at = start.getPointer();
    Text rest(at, diag.source.getMemoryBuffer(buffer)->getBufferEnd() - at);
    rest = rest.substr(0, 4096);
    auto tag = "<" + std::string(reinterpret_cast<const char *>(element->name));
    auto found = rest.find(tag);
    return at + (found == Text::npos ? 0 : found);
  }
  Bytes content(Id id, const xmlNode *element, Text value) {
    auto out = string(id, value);
    auto at = position(element);
    if (!at || value.empty())
      return out;
    auto buffer = static_cast<unsigned>(
        reinterpret_cast<uintptr_t>(element->doc->_private));
    Text rest(at, diag.source.getMemoryBuffer(buffer)->getBufferEnd() - at);
    // Entities and comments can make the text differ from the file. The tag
    // is then the best available position.
    auto begin = rest.find_first_not_of(" \t\r\n", rest.find('>') + 1);
    bool exact = begin != Text::npos && rest.substr(begin).starts_with(value);
    origin(id, *out, 0, out->size(), exact ? at + begin : at);
    return out;
  }
  Element xml(Id id, const Blob &input) {
    if (input.size() > fileLimit)
      fail(id, "expected UTF-8 XML without a DTD, up to 1 MiB");
    unsigned buffer = 0;
    if (input.origins.size() == 1 && input.origins[0].size == input.size()) {
      auto from = input.origins[0].from;
      auto id = diag.source.FindBufferContainingLoc(
          llvm::SMLoc::getFromPointer(from));
      if (diag.source.getMemoryBuffer(id)->getBufferStart() == from)
        buffer = id;
    }
    return document(id, input, buffer);
  }
  Element document(Id id, Text input, unsigned buffer) {
    if (input.contains('\0') || input.contains("<!DOCTYPE"))
      fail(id, "expected UTF-8 XML without a DTD");
    // No DTD processing, entity substitution, XInclude or external resources.
    int options = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING |
                  XML_PARSE_BIG_LINES;
#if LIBXML_VERSION >= 21300
    options |= XML_PARSE_NO_XXE;
#endif
    xmlResetLastError();
    std::shared_ptr<xmlDoc> doc(
        xmlReadMemory(input.data(), input.size(), nullptr, "UTF-8", options),
        xmlFreeDoc);
    if (!doc || doc->intSubset || doc->extSubset ||
        !xmlDocGetRootElement(doc.get())) {
      Blob where;
      auto problem = xmlGetLastError();
      if (buffer && problem && problem->line > 0)
        if (auto at =
                diag.source.FindLocForLineAndColumn(buffer, problem->line, 1);
            at.isValid())
          where.origins.push_back({0, 0, at.getPointer()});
      fail(id, "invalid generator XML", {&where});
    }
    doc->_private = reinterpret_cast<void *>(static_cast<uintptr_t>(buffer));
    return Element(doc, xmlDocGetRootElement(doc.get()));
  }
  Value children(Id id, Text op, const Value &parent, const std::string &name) {
    auto &element = as<Element>(id, parent, "expected XML element");
    if (op == "xml_attribute") {
      for (auto attribute = element->properties; attribute;
           attribute = attribute->next) {
        step(id);
        if (name != reinterpret_cast<const char *>(attribute->name))
          continue;
        auto value = std::unique_ptr<xmlChar, decltype(xmlFree)>(
            xmlNodeListGetString(element->doc, attribute->children, 1),
            xmlFree);
        auto out = string(
            id, value ? Text(reinterpret_cast<const char *>(value.get())) : "");
        if (auto at = position(element.get()); at && !out->empty())
          origin(id, *out, 0, out->size(), at);
        return out;
      }
      return string(id, "");
    }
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
      fail(id, "expected exactly one XML child named " + name, element);
    if (op == "xml_child")
      return found->items.front();
    auto node = std::get<Element>(found->items.front());
    auto content = string(id, "");
    for (auto part = node->children; part; part = part->next) {
      if (part->type == XML_COMMENT_NODE)
        continue;
      if (part->type != XML_TEXT_NODE && part->type != XML_CDATA_SECTION_NODE)
        fail(id, "expected plain XML text", node);
      Text piece(reinterpret_cast<const char *>(part->content));
      charge(id, piece.size());
      *content += piece;
    }
    return this->content(id, node.get(),
                         Text(llvm::StringRef(*content).trim()));
  }

  // Structured declarations. Every part is validated or escaped here, so
  // data can never introduce additional syntax.
  std::string typeText(Id id, const Value &v) {
    if (auto info = std::get_if<TypeInfo>(&v))
      return inspect().layouts[info->type].name;
    if (auto d = std::get_if<Decl>(&v)) {
      auto &n = nodes[d->id];
      if (n.kind != "struct" && n.kind != "enum" && n.kind != "union")
        fail(id, "expected a type declaration");
      return std::string(n.value);
    }
    auto &s = text(id, v);
    constexpr Text allowed =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWX"
        "YZ0123456789_[]&*.,()# ";
    // An arrow gives the result of a function pointer.
    size_t at = 0;
    while ((at = s.find_first_not_of(allowed, at)) != Text::npos &&
           s.compare(at, 2, "->") == 0)
      at += 2;
    if (s.empty() || at != Text::npos)
      fail(id, "invalid generated type '" + printable(s) + "'", {&s});
    return s;
  }
  static std::string printable(Text s) {
    std::string out;
    for (unsigned char c : s.substr(0, 80))
      out += c >= ' ' && c != 0x7f ? static_cast<char>(c) : '?';
    return out + (s.size() > 80 ? "..." : "");
  }
  const Blob &identifier(Id id, const Value &v) {
    auto &s = text(id, v);
    if (!isIdentifier(s))
      fail(id, "invalid generated identifier '" + printable(s) + "'", {&s});
    return s;
  }
  Bytes quote(Id id, const Blob &s) {
    charge(id, 2 * s.size() + 2);
    auto result = std::make_shared<Blob>(1, '"');
    // Source text stays readable and valid UTF-8.
    bool utf8 = llvm::json::isUTF8(llvm::StringRef(s.data(), s.size()));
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
        if (llvm::isPrint(ch) || (utf8 && (ch & 0x80)))
          *result += ch;
        else {
          charge(id, 2);
          *result += "\\x" + llvm::utohexstr(uint8_t(ch), true, 2);
        }
      }
    }
    *result += '"';
    if (!s.origins.empty())
      origin(id, *result, 0, result->size(), s.origins.front().from);
    return result;
  }
  void literal(Id id, Blob &to, const Value &v) {
    step(id);
    if (auto n = std::get_if<uint64_t>(&v))
      extend(id, to, std::to_string(*n));
    else if (auto n = std::get_if<Negative>(&v))
      extend(id, to, std::to_string(n->value));
    else if (auto b = std::get_if<bool>(&v))
      extend(id, to, *b ? "true" : "false");
    else if (auto s = std::get_if<Bytes>(&v))
      extend(id, to, *quote(id, **s));
    else if (auto list = std::get_if<List>(&v)) {
      to += '[';
      for (size_t i = 0; i < (*list)->items.size(); ++i) {
        if (i)
          extend(id, to, ", ");
        literal(id, to, (*list)->items[i]);
      }
      to += ']';
    } else
      fail(id, "expected integer, boolean, string or list value");
  }
  Value declare(Id id, Text op, const std::vector<Value> &args) {
    auto result = std::make_shared<Fragment>();
    result->trace = std::make_shared<Frame>(nodes[id].span, trace);
    auto &code = result->code;
    auto &name = identifier(id, args[0]);
    auto add = [&](Text s) { extend(id, code, Blob(s)); };
    auto &list = op == "table_decl" || op == "struct_decl" || op == "enum_decl"
                     ? as<List>(id, args.back(), "expected a list")->items
                     : args;
    if (op == "register_decl") {
      auto &access = text(id, args[1]);
      if (access != "ro" && access != "wo" && access != "rw")
        fail(id, "register access must be ro, wo or rw", {&access, &name});
      auto type = typeText(id, args[3]);
      if (type != "u8" && type != "u16" && type != "u32")
        fail(id, "register type must be u8, u16 or u32", {&name});
      auto address = integer(id, args[2]);
      auto width = type == "u8" ? 1 : type == "u16" ? 2 : 4;
      if (!address || address > UINT32_MAX || address % width)
        fail(id, "expected a nonzero aligned 32-bit register address", {&name});
      add("#register(" + std::string(access) + ", " + "0x" +
          llvm::utohexstr(address) + ") ");
      extend(id, code, name);
      add(": " + type + ";\n");
      return Declaration(result);
    }
    extend(id, code, name);
    if (op == "constant_decl") {
      auto inferred = std::get_if<Bytes>(&args[1]);
      if (inferred && (*inferred)->empty())
        add(" :: ");
      else
        add(": " + typeText(id, args[1]) + " : ");
      literal(id, code, args[2]);
      add(";\n");
      return Declaration(result);
    }
    if (op == "table_decl") {
      add(": [" + std::to_string(list.size()) + "]" + typeText(id, args[1]) +
          " = ");
      literal(id, code, args[2]);
      add(";\n");
      return Declaration(result);
    }
    bool record = op == "struct_decl";
    if (record)
      add(" :: struct {");
    else {
      auto &storage = text(id, args[1]);
      if (storage != "u8" && storage != "u16" && storage != "u32" &&
          storage != "u64")
        fail(id, "enum storage must be u8, u16, u32 or u64", {&storage, &name});
      if (list.empty())
        fail(id, "enum needs at least one member", {&name});
      add(" :: enum " + std::string(storage) + " {");
    }
    std::map<Text, const Blob *> seen;
    for (auto &item : list) {
      step(id);
      auto pair = std::get_if<List>(&item);
      if (!pair || (*pair)->items.size() != 2)
        fail(id, record ? "expected [name, type] field"
                        : "expected [name, value] enum member");
      auto &parts = (*pair)->items;
      auto &key = identifier(id, parts[0]);
      auto [known, added] = seen.emplace(key, &key);
      if (!added)
        fail(id,
             std::string(record ? "duplicate field '" : "duplicate member '") +
                 key + "'",
             {&key, known->second});
      add(" ");
      extend(id, code, key);
      if (record)
        add(": " + typeText(id, parts[1]) + ";");
      else
        add(" = " + std::to_string(integer(id, parts[1])) + ",");
    }
    add(" }\n");
    return Declaration(result);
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
    llvm::SaveAndRestore chain(
        trace, Trace(std::make_shared<Frame>(nodes[id].span, trace)));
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
        {"target", 0},     {"float_abi", 0},     {"basepri", 0},
        {"cpu", 0},        {"pointer_bits", 0},  {"declarations", 0},
        {"type_info", 1},  {"decl", 1},          {"fields", 1},
        {"params", 1},     {"variants", 1},      {"str", 1},
        {"parse_int", 1},  {"trim", 1},          {"lower", 1},
        {"upper", 1},      {"contains", 2},      {"split", 2},
        {"replace", 3},    {"identifier", 1},    {"quote", 1},
        {"alloc", 1},      {"read_file", 1},     {"byte_array", 1},
        {"syntax", 1},     {"xml", 1},           {"xml_children", 2},
        {"xml_child", 2},  {"xml_text", 2},      {"board", 0},
        {"read_xml", 1},   {"xml_attribute", 2}, {"constant_decl", 3},
        {"table_decl", 3}, {"register_decl", 4}, {"struct_decl", 2},
        {"enum_decl", 3},  {"c_macro", 1},       {"c_defined", 1}};
    return arities;
  }
  std::set<std::pair<unsigned, std::string>> asked;
  // Asks Clang the first time, which takes far longer than other steps.
  Value macro(Id id, Text op, const Blob &name) {
    bool fresh = asked.emplace(nodes[id].module, name).second;
    const size_t cost = fresh ? 500 : 1;
    if (steps < cost)
      fail(id, "generator evaluation limit exceeded");
    steps -= cost;
    if (!isCName(name))
      fail(id,
           "expected the name of a C macro, found '" + printable(name) + "'",
           {&name});
    auto found = input.macro ? input.macro(nodes[id].module, name)
                             : Macro{Macro::Unimported};
    if (found.kind == Macro::Unimported)
      fail(id, std::string(op) + " needs a #c_import in this module");
    if (op == "c_defined")
      return found.kind != Macro::Undefined && !found.enumerator;
    if (!found.conflict.empty())
      fail(id, found.conflict);
    auto label = (found.enumerator ? "C enum member " : "C macro ") + name;
    if (found.kind == Macro::Undefined)
      fail(id, label + " is not defined here. Test it with c_defined");
    if (found.kind == Macro::Function)
      fail(id, label + " takes arguments");
    if (found.kind != Macro::Integer)
      fail(id, label + " is not an integer constant");
    if (found.negative)
      return Negative{static_cast<int64_t>(found.bits)};
    return found.bits;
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
      auto it = a.namedTypes.find(unaliased(name));
      if (it == a.namedTypes.end()) {
        explain(id, name);
        fail(id, "expected a declared type");
      }
      return TypeInfo{it->second};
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
      if (op == "cpu")
        return string(id, target.cpu);
      if (op == "basepri")
        return uint64_t(target.basepri);
      if (op == "float_abi")
        return string(id, hardFloat(target) ? "hard" : "soft");
      if (op == "pointer_bits")
        return uint64_t(target == Target::Host ? sizeof(void *) * 8 : 32);
      return string(id, targetName(target));
    }
    if (op == "xml_child" || op == "xml_children" || op == "xml_text" ||
        op == "xml_attribute")
      return children(id, op, args[0], text(id, args[1]));
    if (op.ends_with("_decl"))
      return declare(id, op, args);
    auto &arg = args.front();
    if (op == "fields" || op == "variants" || op == "params" || op == "decl")
      return reflect(id, op, arg);
    if (op == "str") {
      if (auto n = std::get_if<uint64_t>(&arg))
        return string(id, std::to_string(*n));
      if (auto n = std::get_if<Negative>(&arg))
        return string(id, std::to_string(n->value));
      if (auto b = std::get_if<bool>(&arg))
        return string(id, *b ? "true" : "false");
      return as<Bytes>(id, arg, "expected scalar generator value");
    }
    if (op == "alloc") {
      auto n = integer(id, arg);
      if (n > 1024 * 1024)
        fail(id, "generator buffer exceeds 1 MiB");
      charge(id, n + 1);
      return std::make_shared<Blob>(n, '\0');
    }
    auto &s = text(id, arg);
    charge(id, s.size());
    if (op == "c_macro" || op == "c_defined")
      return macro(id, op, s);
    if (op == "xml")
      return xml(id, s);
    if (op == "read_xml")
      return readDocument(id, s);
    if (op == "read_file")
      return readFile(id, s);
    if (op == "syntax")
      return syntax(id, s);
    if (op == "parse_int")
      return Text(s).starts_with('-')
                 ? narrowed(id, -Wide(130, number(id, Text(s).substr(1), &s)))
                 : number(id, s, &s);
    if (op == "trim") {
      auto piece = llvm::StringRef(s).trim();
      return slice(id, s, piece.data() - s.data(), piece.size());
    }
    if (op == "upper" || op == "lower") {
      auto copy = slice(id, s, 0, s.size());
      for (auto &ch : *copy) {
        if (op == "upper" && ch >= 'a' && ch <= 'z')
          ch -= 'a' - 'A';
        if (op == "lower" && ch >= 'A' && ch <= 'Z')
          ch += 'a' - 'A';
      }
      return copy;
    }
    if (op == "identifier") {
      identifier(id, arg);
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
        auto piece = slice(id, s, pos, std::min(end, s.size()) - pos);
        if (op == "split")
          append(id, parts, piece);
        else {
          extend(id, *result, *piece);
          if (end != Text::npos)
            extend(id, *result, text(id, args[2]));
        }
        if (end == Text::npos)
          break;
        pos = end + sep.size();
      }
      if (op == "split")
        return parts;
      return result;
    }
    if (op == "quote")
      return quote(id, s);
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
      if (!sameKind(lhs, rhs))
        fail(id, "incompatible generator operands");
      bool equal;
      if (auto b = std::get_if<bool>(&lhs))
        equal = *b == boolean(id, rhs);
      else if (auto t = std::get_if<TypeInfo>(&lhs))
        equal = t->type == std::get<TypeInfo>(rhs).type;
      else if (auto n = wide(lhs))
        equal = *n == *wide(rhs);
      else if (auto node = std::get_if<Element>(&lhs))
        equal = *node == std::get<Element>(rhs);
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
      auto out = slice(id, s, 0, s.size());
      extend(id, *out, t);
      return out;
    }
    if (op == "+" && std::holds_alternative<List>(lhs)) {
      auto out = std::make_shared<Sequence>();
      for (auto side : {&lhs, &rhs})
        for (auto &item : as<List>(id, *side, "expected list")->items)
          append(id, out, item);
      return out;
    }
    auto x = number(id, lhs), y = number(id, rhs);
    if (op == "<")
      return x.slt(y);
    if (op == ">")
      return x.sgt(y);
    if (op == "<=")
      return x.sle(y);
    if (op == ">=")
      return x.sge(y);
    if (op == "+")
      return narrowed(id, x + y);
    if (op == "-")
      return narrowed(id, x - y);
    if (op == "*")
      return narrowed(id, x * y);
    if ((op == "/" || op == "%") && !y)
      fail(id, "generator division by zero");
    if (op == "/")
      return narrowed(id, x.sdiv(y));
    if (op == "%")
      return narrowed(id, x.srem(y));
    // The others work on 64 bits without a sign.
    auto a = integer(id, lhs), b = integer(id, rhs);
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
    if (op == "+%")
      return a + b;
    if (op == "-%")
      return a - b;
    if (op == "*%")
      return a * b;
    if (op == "+|")
      return a <= UINT64_MAX - b ? a + b : UINT64_MAX;
    if (op == "-|")
      return a >= b ? a - b : 0;
    if (op == "*|")
      return !b || a <= UINT64_MAX / b ? a * b : UINT64_MAX;
    fail(id, "unsupported generator expression");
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
      if (auto found = declared(id, op))
        if (!deciding || !valued(nodes[*found].kind))
          return Decl{*found};
      if (deciding && std::ranges::any_of(items, [&](Id item) {
            return nodes[item].value == op && !valued(nodes[item].kind);
          }))
        fail(id, "'" + std::string(op) +
                     "' is generated, and #if only knows declarations that are "
                     "written in a file");
      if (deciding)
        fail(id, "'" + std::string(op) +
                     "' is not known in #if, which is decided before constants "
                     "and variables have values. Use a C macro or a #meta "
                     "function");
      fail(id, "unknown generator name");
    }
    if (n.kind == "literal") {
      if (op == "true" || op == "false")
        return op == "true";
      if (!op.starts_with('"'))
        return number(id, op);
      charge(id, op.size());
      return std::make_shared<Blob>(decodeString(op));
    }
    if (n.kind == "elements" && op.empty()) {
      auto list = std::make_shared<Sequence>();
      for (auto item : c)
        append(id, list, eval(item));
      return list;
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
      return slice(id, s, begin, end - begin);
    }
    if (n.kind == "unary" && op == "-")
      return narrowed(id, -number(id, eval(c[0])));
    if (n.kind == "unary" && op == "!")
      return !boolean(id, eval(c[0]));
    if (n.kind == "unary" && op == "~")
      return ~integer(id, eval(c[0]));
    if (n.kind == "unary" && op == "-%")
      return 0 - integer(id, eval(c[0]));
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
      // Extend an unshared list in place so that building one stays linear.
      auto list = std::get_if<List>(&dest->value);
      if (op == "+" && list && list->use_count() == 1) {
        for (auto &item : as<List>(id, rhs, "expected list")->items)
          append(id, *list, item);
        return;
      }
      if (!op.empty())
        rhs = binary(id, op, dest->value, rhs);
      if (!sameKind(dest->value, rhs))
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
      storage = slice(id, s, 0, s.size());
    (*storage)[i] = static_cast<char>(byte);
  }
  // Set while a break or continue is on its way to the enclosing loop.
  enum class Exit { None, Break, Continue } leaving = Exit::None;
  // Returns false if the loop has ended.
  bool repeat(Id body, Scope scope = {}) {
    block(body, std::move(scope));
    return std::exchange(leaving, Exit::None) != Exit::Break;
  }
  void loop(Id id) {
    auto &n = nodes[id];
    auto &seq = nodes[n.children.front()];
    auto iteration = [&](Value v) {
      step(id);
      return repeat(n.children.back(), {{n.value, {std::move(v), false}}});
    };
    if (seq.kind == "range") {
      auto first = number(id, eval(seq.children[0]));
      auto end = number(id, eval(seq.children[1]));
      for (auto i = first; i.slt(end); ++i)
        if (!iteration(narrowed(id, i)))
          break;
    } else {
      auto value = eval(n.children.front());
      if (auto list = std::get_if<List>(&value)) {
        for (auto &item : (*list)->items)
          if (!iteration(item))
            break;
      } else
        for (unsigned char ch : text(id, value))
          if (!iteration(uint64_t(ch)))
            break;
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
      if (!diag.isolated)
        llvm::errs() << message << "\n";
      return;
    }
    if (n.value != "#warning")
      fail(id, message, {&message});
    if (++warnings > 32)
      fail(id, "generator warning limit exceeded");
    diag.source.PrintMessage(llvm::errs(), location(id),
                             llvm::SourceMgr::DK_Warning, message, {}, {},
                             false);
  }
  // Whether this evaluates the condition of an #if.
  bool deciding = false;
  static bool valued(Text kind) {
    return kind == "constant" || kind == "binding" || kind == "mut" ||
           kind == "shared" || kind == "protected";
  }
  // Takes the branches that this build keeps into the blocks around them. The
  // others go away unseen, with the conditions in them.
  class Branches {
    Generator &g;
    std::vector<Node> &nodes;
    std::vector<bool> holds;
    void keep(Id id, std::vector<Id> &out) {
      if (nodes[id].kind != "static-if") {
        walk(id);
        out.push_back(id);
        return;
      }
      auto parts = nodes[id].children;
      Id chosen = 0;
      if (g.decide(parts[0]))
        chosen = parts[1];
      else if (parts.size() == 3)
        chosen = parts[2];
      else
        return;
      if (nodes[chosen].kind == "static-if")
        return keep(chosen, out);
      for (auto child : std::vector(nodes[chosen].children))
        keep(child, out);
    }

  public:
    Branches(Generator &g, std::vector<Node> &nodes)
        : g(g), nodes(nodes), holds(nodes.size()) {
      // Children come before their parents.
      for (Id id = 0; id < nodes.size(); ++id)
        holds[id] = nodes[id].kind == "static-if" ||
                    std::ranges::any_of(nodes[id].children,
                                        [&](Id child) { return holds[child]; });
    }
    void walk(Id id) {
      if (!holds[id])
        return;
      std::vector<Id> kept;
      for (auto child : std::vector(nodes[id].children))
        keep(child, kept);
      nodes[id].children = std::move(kept);
    }
  };
  bool decide(Id id) {
    llvm::SaveAndRestore guard(deciding, true);
    scopes.clear();
    auto value = eval(id);
    if (auto answer = std::get_if<bool>(&value))
      return *answer;
    fail(id, "expected a condition that is true or false");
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
      if (leaving != Exit::None)
        break;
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
        while (boolean(child, eval(c[0])) && repeat(c[1]))
          ;
      } else if (n.kind == "break" || n.kind == "continue") {
        leaving = n.kind == "break" ? Exit::Break : Exit::Continue;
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
               n.kind != "insert" && n.kind != "executor") {
      append(id, declarations, Decl{id});
      named.try_emplace(n.value, id);
    }
  }

public:
  Generator(Tree &tree, Diagnostics &diag, Target target, BuildPlan *plan)
      : input(tree), nodes(tree.nodes), diag(diag), target(target), plan(plan),
        steps(diag.generatorSteps) {}
  void run(Tree &tree) {
    auto &source = nodes[tree.root].children;
    if (std::ranges::none_of(source,
                             [&](Id id) {
                               return nodes[id].kind == "generator" ||
                                      nodes[id].kind == "meta";
                             }) &&
        std::ranges::none_of(nodes,
                             [](auto &n) { return n.kind == "static-if"; }))
      return;
    for (auto id : source)
      record(id);
    for (auto id : source) {
      if (nodes[id].kind == "generator")
        block(nodes[id].children.front());
      else if (nodes[id].kind != "meta")
        items.push_back(id);
    }
    for (auto &path : inputs)
      tree.addInput(path);
    Id first = tree.nodes.size();
    tree.nodes.insert(tree.nodes.end(),
                      std::make_move_iterator(generated.begin()),
                      std::make_move_iterator(generated.end()));
    // The root still has the declarations as they were written, which is what
    // the conditions see.
    Branches branches(*this, tree.nodes);
    for (auto id : items)
      branches.walk(id);
    pairPrototypes(tree, items, first, diag);
    tree.nodes[tree.root].children = std::move(items);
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
