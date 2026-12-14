#include "Names.h"
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <poll.h>
#include <set>
#include <unistd.h>

namespace alloy {
namespace {
using namespace llvm;
using namespace llvm::json;
using Documents = std::map<std::string, std::string>;

void send(Object message) {
  std::string bytes;
  raw_string_ostream out(bytes);
  out << Value(std::move(message));
  std::cout << "Content-Length: " << bytes.size() << "\r\n\r\n"
            << bytes << std::flush;
}

std::string pathFromURI(StringRef uri) {
  if (!uri.consume_front("file://") || !uri.starts_with("/"))
    return {};
  std::string path;
  while (!uri.empty()) {
    if (uri.front() == '%') {
      unsigned byte;
      if (uri.size() < 3 || uri.substr(1, 2).getAsInteger(16, byte) || !byte)
        return {};
      path.push_back(char(byte));
      uri = uri.drop_front(3);
    } else {
      path.push_back(uri.front());
      uri = uri.drop_front();
    }
  }
  if (!isUTF8(path))
    return {};
  std::error_code ec;
  auto canonical = std::filesystem::weakly_canonical(path, ec);
  return ec ? "" : canonical.string();
}
std::string fileURI(Text path) {
  std::string uri = "file://";
  for (unsigned char c : path) {
    if (isAlnum(c) || Text("/._~-").contains(c))
      uri += char(c);
    else {
      uri += '%';
      uri += hexdigit(c >> 4);
      uri += hexdigit(c & 15);
    }
  }
  return uri;
}
// SourceMgr columns count bytes. LSP positions count UTF-16 code units.
unsigned units(StringRef bytes) {
  unsigned n = 0;
  for (unsigned char c : bytes) {
    if ((c & 0xc0) != 0x80)
      n += c >= 0xf0 ? 2 : 1;
  }
  return n;
}
Object point(unsigned line, unsigned col) {
  return Object{{"line", line}, {"character", col}};
}
Object range(unsigned line, unsigned col, unsigned width) {
  return Object{{"start", point(line, col)}, {"end", point(line, col + width)}};
}
// Converts an LSP position to a byte offset, or nothing if it is out of range.
std::optional<size_t> offsetOf(StringRef text, const Object *position) {
  if (!position)
    return {};
  auto line = position->getInteger("line").value_or(-1),
       col = position->getInteger("character").value_or(-1);
  if (line < 0 || col < 0)
    return {};
  size_t offset = 0;
  for (; line; --line) {
    auto nl = text.find('\n', offset);
    if (nl == StringRef::npos)
      return {};
    offset = nl + 1;
  }
  while (offset < text.size() && text[offset] != '\n' && col > 0) {
    col -= (unsigned char)text[offset] >= 0xf0 ? 2 : 1;
    ++offset;
    while (offset < text.size() && (text[offset] & 0xc0) == 0x80)
      ++offset;
  }
  return offset;
}
bool wordByte(char c) { return isAlnum(c) || c == '_'; }
Text leadingWord(Text s) {
  size_t n = 0;
  while (n < s.size() && wordByte(s[n]))
    ++n;
  return s.substr(0, n);
}
Text trailingWord(Text s) {
  size_t n = s.size();
  while (n && wordByte(s[n - 1]))
    --n;
  return s.substr(n);
}
// A file that an analysis depends on, or a path whose absence or target did.
struct Stamp {
  std::filesystem::path path, target;
  std::optional<std::filesystem::file_time_type> time;
  uintmax_t size = 0;
  bool operator==(const Stamp &) const = default;
};
Stamp stampOf(const std::filesystem::path &path) {
  std::error_code ec;
  Stamp s{path, std::filesystem::canonical(path, ec), {}};
  auto time = std::filesystem::last_write_time(path, ec);
  if (ec)
    return s;
  s.time = time;
  if (std::filesystem::is_regular_file(path, ec))
    s.size = std::filesystem::file_size(path, ec);
  return s;
}

// Stands for the name that is being completed after a dot.
constexpr Text placeholder = "alloy_completion_";

struct Session {
  SourceMgr source;
  Diagnostics diag{source};
  Array diagnostics;
  Tree tree;
  Analysis analysis;
  std::vector<Token> tokens;
  std::string path;
  // Names in the source and the nodes that declare them. Copies of generic
  // code share the positions of their template.
  std::map<const char *, Id, std::less<>> targets;
  std::map<Text, Id> globals;
  static void diagnostic(const SMDiagnostic &d, void *opaque) {
    auto &s = *static_cast<Session *>(opaque);
    auto message = d.getMessage().str();
    unsigned line = 0, col = 0;
    if (d.getFilename() == s.path) {
      line = std::max(1, d.getLineNo()) - 1;
      col = units(d.getLineContents().take_front(std::max(0, d.getColumnNo())));
    } else {
      message = d.getFilename().str() + ":" + std::to_string(d.getLineNo()) +
                ": " + message;
    }
    s.diagnostics.push_back(
        Object{{"range", range(line, col, 0)},
               {"source", "alloy"},
               {"severity", d.getKind() == SourceMgr::DK_Error  ? 1
                            : d.getKind() == SourceMgr::DK_Note ? 3
                                                                : 2},
               {"message", fixUTF8(message)}});
  }
  // Other files the result depends on, unless that is not fully known.
  std::vector<Stamp> inputs;
  bool reusable = true;
  void track(const Tree &tree) {
    reusable &= tree.untracked.empty();
    for (auto paths : {&tree.inputs, &tree.consulted})
      for (auto &file : *paths)
        if (file != path)
          inputs.push_back(stampOf(file));
    // Something written since the analysis began may have been read before. The
    // clock of a file system can lag a little.
    for (auto &s : inputs)
      reusable &= !s.time || *s.time < began - std::chrono::milliseconds(20);
  }
  std::filesystem::file_time_type began =
      std::filesystem::file_time_type::clock::now();
  bool dependsOn(const std::string &file) const {
    return file == path || std::ranges::any_of(inputs, [&](auto &s) {
             return s.path == file || s.target == file;
           });
  }
  bool current() const {
    return reusable && std::ranges::all_of(inputs, [](auto &s) {
             return stampOf(s.path) == s;
           });
  }
  Session(const Documents &docs, std::string file, Target target)
      : path(std::move(file)) {
    source.setDiagHandler(diagnostic, this);
    diag.documents = &docs;
    auto buffer = MemoryBuffer::getMemBufferCopy(docs.at(path), path);
    Text text = buffer->getBuffer();
    source.AddNewSourceBuffer(std::move(buffer), {});
    tokens = lex(text, diag);
    if (diag.errors)
      return;
    tree = parse(tokens, diag);
    if (diag.errors)
      return;
    // A failed import or generator does not say which files it looked at.
    reusable = false;
    tree = loadImports(std::move(tree), path, target, diag);
    if (diag.errors)
      return;
    if (isBuildScript(path)) {
      BuildPlan plan{};
      runGenerators(tree, diag, target, &plan);
      reusable = !diag.errors;
      track(tree);
      return;
    }
    auto written = tree;
    tree = expand(std::move(tree), diag, target);
    if (!diag.errors) {
      reusable = true;
      track(written);
      track(tree);
      analysis = check(tree, diag, target);
    }
    if (!diag.errors)
      for (auto &f : lint(tokens, tree, analysis)) {
        Object item{{"range", wordRange(f.span, 1)},
                    {"source", "alloy"},
                    {"severity", 2},
                    {"code", f.rule.data()},
                    {"message", f.message}};
        // Editors can fade out what has no effect.
        if (f.rule != "redundant-mut")
          item["tags"] = Array{1};
        diagnostics.push_back(std::move(item));
      }
    link(written);
  }
  // Analyzes unfinished code for completion. Statements with syntax errors are
  // left out, and nothing is reported.
  Session(const Documents &docs, std::string file, Text text)
      : path(std::move(file)) {
    diag.documents = &docs;
    diag.silent = true;
    source.setDiagHandler([](const SMDiagnostic &, void *) {});
    auto buffer = MemoryBuffer::getMemBufferCopy(text, path);
    text = buffer->getBuffer();
    source.AddNewSourceBuffer(std::move(buffer), {});
    tokens = lex(text, diag);
    tree = parse(tokens, diag);
    syntaxErrors = std::exchange(diag.errors, 0);
    complete = std::ranges::any_of(
        tree.nodes, [](auto &n) { return n.value == placeholder; });
  }
  unsigned syntaxErrors = 0;
  // Whether the placeholder is part of the code that could be parsed.
  bool complete = false;
  void analyze(Target target) {
    if (isBuildScript(path))
      return;
    auto written = tree;
    tree = loadImports(std::move(tree), path, target, diag);
    if (!diag.errors) {
      written = tree;
      tree = expand(std::move(tree), diag, target);
    }
    if (!diag.errors)
      analysis = check(tree, diag, target);
    link(written);
  }

  Id typeOf(Id id) const {
    return id < analysis.typeIds.size() ? analysis.typeIds[id] : 0;
  }
  // The type whose members a dot reaches, through at most one reference.
  Shape subject(Id id) const {
    auto type = typeOf(id);
    if (!type)
      return {};
    auto shape = analysis.shapes[type];
    if (shape.name == "&" || shape.name == "&mut")
      shape = analysis.shapes[shape.element];
    return shape;
  }
  Id global(Text name) const {
    auto it = globals.find(name);
    return it == globals.end() ? 0 : it->second;
  }
  // Specialized declarations have made-up names. Find the one in the source.
  Text declared(Id id) {
    auto &n = tree.nodes[id];
    if (inFile(n.value))
      return n.value;
    auto end = n.span.find("::");
    if (end == Text::npos)
      return n.value;
    return trailingWord(Text(StringRef(n.span.substr(0, end)).rtrim()));
  }
  bool inFile(Text word) {
    auto id = buffer(word);
    return id &&
           source.getMemoryBuffer(id)->getBufferIdentifier().starts_with("/");
  }
  // Expansion drops traits and generic code. The declarations as they were
  // written are added after the checked ones, which come first in any search.
  void link(const Tree &written) {
    if (diag.errors && analysis.types.empty())
      tree = {};
    auto &nodes = tree.nodes;
    auto add = [&](auto &self, Id parent) -> void {
      for (auto id : nodes[parent].children) {
        auto &n = nodes[id];
        if (n.kind == "unsafe" || n.kind == "test" || n.kind == "interrupt" ||
            n.kind == "foreign")
          self(self, id);
        else if (kind(n.kind))
          globals.emplace(n.value, id);
      }
    };
    if (!nodes.empty())
      add(add, tree.root);
    auto refer = [&](Text word, Id decl) {
      // A type parameter stands for another name in each specialization.
      if (decl && !word.empty() && inFile(word) && word == declared(decl))
        targets.emplace(word.data(), decl);
    };
    for (Id id = 0; id < analysis.declarations.size(); ++id) {
      auto &n = nodes[id];
      auto &c = n.children;
      auto decl = analysis.declarations[id];
      if (n.kind == "name" || n.kind == "await-until")
        refer(n.value, decl);
      else if (n.kind == "trait-target")
        refer(trailingWord(n.span), decl);
      else if (n.kind == "member" && c.size() == 1) {
        if (!decl)
          decl = findMember(nodes, global(subject(c[0]).name), n.value);
        // In Color.Red the base names the type and has none itself.
        if (!decl && !typeOf(c[0]) && nodes[c[0]].kind == "name") {
          auto base = global(nodes[c[0]].value);
          decl = findMember(nodes, base, n.value);
          if (decl)
            refer(nodes[c[0]].value, base);
        }
        refer(n.value, decl);
      } else if (n.kind == "case")
        refer(n.value, findMember(nodes, global(subject(id).name), n.value));
      else if (n.kind == "match") {
        auto type = global(subject(c[0]).name);
        for (auto arm : c)
          if (nodes[arm].kind == "arm")
            refer(nodes[arm].value, findMember(nodes, type, nodes[arm].value));
      } else if (n.kind == "query" && c.size() == 2)
        refer(nodes[c[1]].value,
              findMember(nodes, global(subject(c[0]).name), nodes[c[1]].value));
      else if (n.kind == "construct" || n.kind == "record-pattern" ||
               (n.kind == "type" && c.empty()))
        refer(leadingWord(n.span), global(n.value));
    }
    // Node zero means nothing found.
    if (nodes.empty())
      nodes.push_back({});
    auto base = nodes.size();
    for (auto n : written.nodes) {
      for (auto &c : n.children)
        c += base;
      nodes.push_back(std::move(n));
    }
    auto names = resolveNames(nodes, base + written.root, globals);
    targets.merge(names.targets);
    globals.merge(names.globals);
    owners = std::move(names.owners);
  }
  std::map<Id, Id> owners;

  Array members() {
    Array list;
    auto &nodes = tree.nodes;
    auto add = [&](Text label, int k, std::string info) {
      list.push_back(Object{{"label", std::string(label)},
                            {"kind", k},
                            {"detail", std::move(info)}});
    };
    auto variants = [&](const Shape &shape) {
      if (auto type = global(shape.name)) {
        for (auto id : nodes[type].children)
          if (nodes[id].kind == "variant")
            add(nodes[id].value, 20, detail(id));
      } else if (analysis.applied.contains(shape.name))
        for (auto &[tag, v] : analysis.sums.at(shape.name))
          add(tag, 20,
              v.payload ? displayType(analysis.shapes, v.payload) : "");
    };
    for (Id id = 0; id < nodes.size() && list.empty(); ++id) {
      auto &n = nodes[id];
      auto &c = n.children;
      if (n.kind == "match") {
        for (auto arm : c)
          if (nodes[arm].kind == "arm" && nodes[arm].value == placeholder)
            variants(subject(c[0]));
        continue;
      }
      if (n.value != placeholder)
        continue;
      if (n.kind == "case")
        variants(subject(id));
      if (n.kind != "member")
        continue;
      auto shape = subject(c[0]);
      if (shape.name.empty()) {
        auto found = owners.find(id);
        if (found == owners.end())
          continue;
        auto &owner = nodes[found->second];
        std::vector<Id> sources{found->second};
        if (owner.kind == "type-param") {
          sources.clear();
          for (auto bound : owner.children)
            sources.push_back(global(nodes[bound].value));
        } else if (owner.kind == "type" || owner.kind == "array" ||
                   owner.kind == "elements" || owner.kind == "repeat")
          add("len", 5, "len: usize");
        else if (owner.opaque && owner.module != n.module)
          continue;
        for (auto source : sources)
          if (source)
            for (auto item : nodes[source].children) {
              auto k = nodes[item].kind;
              if (k == "field" || k == "variant" || k == "requirement")
                add(nodes[item].value,
                    k == "field"     ? 5
                    : k == "variant" ? 20
                                     : 2,
                    detail(item));
            }
        continue;
      }
      if (shape.name.starts_with("[]"))
        add("len", 5, "len: usize");
      if (dynamicRef(shape.name))
        for (Id trait = 0; trait < nodes.size(); ++trait)
          if (nodes[trait].kind == "interface" &&
              nodes[trait].value == shape.trait)
            for (auto slot : nodes[trait].children)
              add(nodes[slot].value, 2, detail(slot));
      auto type = global(shape.name);
      if (!type || nodes[type].kind != "struct" ||
          (nodes[type].opaque && nodes[type].module != n.module))
        continue;
      for (auto field : nodes[type].children)
        add(nodes[field].value, 5, detail(field));
    }
    return list;
  }

  unsigned buffer(Text word) {
    if (word.empty())
      return 0;
    return source.FindBufferContainingLoc(SMLoc::getFromPointer(word.data()));
  }
  Object wordRange(Text word, unsigned id) {
    auto [line, col] =
        source.getLineAndColumn(SMLoc::getFromPointer(word.data()), id);
    auto before = StringRef(word.data() - (col - 1), col - 1);
    return range(line - 1, units(before), units(StringRef(word)));
  }
  static int kind(Text k) {
    if (k == "function" || k == "prototype" || k == "meta")
      return 12;
    if (k == "trait")
      return 11;
    if (k == "struct")
      return 23;
    if (k == "enum" || k == "union")
      return 10;
    if (k == "constant")
      return 14;
    if (k == "binding" || k == "mut" || k == "item" || k == "param" ||
        k == "mut-param" || k == "shared" || k == "protected" ||
        k == "register" || k == "event")
      return 13;
    return 0;
  }
  std::string detail(Id id) {
    auto &n = tree.nodes[id];
    if (n.kind == "function" || n.kind == "prototype" || n.kind == "slot" ||
        n.kind == "variant" || n.kind == "requirement" || n.kind == "meta")
      return fixUTF8(StringRef(n.span.substr(0, n.span.find('{'))).trim());
    std::string result(n.value);
    if (auto type = typeOf(id))
      result += ": " + displayType(analysis.shapes, type);
    else if (!n.children.empty() &&
             (n.kind == "param" || n.kind == "mut-param" || n.kind == "field" ||
              n.kind == "shared" || n.kind == "protected" ||
              n.children.size() == 2))
      result += ": " + fixUTF8(StringRef(tree.nodes[n.children.front()].span));
    else
      result += " (" + std::string(n.kind) + ")";
    return result;
  }
  Value query(StringRef method, const Object &params) {
    Array list;
    if (method == "textDocument/documentSymbol") {
      std::set<const char *> seen;
      for (auto &n : tree.nodes) {
        int k = kind(n.kind);
        if (!k || k == 13 || buffer(n.value) != 1 ||
            !seen.insert(n.value.data()).second)
          continue;
        list.push_back(Object{{"name", std::string(n.value)},
                              {"kind", k},
                              {"range", wordRange(n.value, 1)},
                              {"selectionRange", wordRange(n.value, 1)}});
      }
      return list;
    }
    auto text = source.getMemoryBuffer(1)->getBuffer();
    auto offset = offsetOf(text, params.getObject("position"));
    if (!offset)
      return nullptr;
    auto cursor = text.data() + *offset;
    if (method == "textDocument/completion") {
      std::set<Text> labels;
      auto add = [&](Text label, int k, std::string info) {
        if (label.empty() || !labels.insert(label).second)
          return;
        list.push_back(Object{{"label", std::string(label)},
                              {"kind", k},
                              {"detail", std::move(info)}});
      };
      // Only expose parameters and block locals in their enclosing scope.
      std::vector<bool> hidden(tree.nodes.size());
      for (auto &scope : tree.nodes) {
        if (scope.kind != "block" && scope.kind != "function" &&
            scope.kind != "prototype" && scope.kind != "for")
          continue;
        bool inside = buffer(scope.span) == 1 && scope.span.data() <= cursor &&
                      cursor <= scope.span.data() + scope.span.size();
        for (auto child : scope.children)
          if (kind(tree.nodes[child].kind) == 13)
            hidden[child] = !inside || buffer(tree.nodes[child].value) != 1 ||
                            tree.nodes[child].value.data() > cursor;
      }
      for (Id id = 0; id < tree.nodes.size(); ++id) {
        auto &n = tree.nodes[id];
        auto k = kind(n.kind);
        if (!k)
          continue;
        if (hidden[id])
          continue;
        add(n.value, k == 12 ? 3 : k == 23 ? 22 : 6, detail(id));
      }
      // Keep completion useful while the current declaration is incomplete.
      if (diag.errors)
        for (size_t i = 0; i + 1 < tokens.size(); ++i)
          if (tokens[i].kind == Kind::Name &&
              (tokens[i + 1].text == "::" || tokens[i + 1].text == ":=" ||
               tokens[i + 1].text == ":"))
            add(tokens[i].text, 6, "declaration");
      for (auto key :
           {"mut",    "return",   "if",      "else",     "while",   "match",
            "break",  "continue", "for",     "struct",   "defer",   "bool",
            "i32",    "u32",      "usize",   "#test",    "#unsafe", "#import",
            "#trait", "#impl",    "Drop",    "#generic", "#insert", "#exchange",
            "#trap",  "#run",     "#assert", "widen",    "narrow"})
        add(key, 14, "Alloy");
      return list;
    }
    Text word;
    bool member = false;
    for (size_t i = 0; i < tokens.size(); ++i) {
      auto &t = tokens[i];
      if (t.kind == Kind::Name && t.text.data() <= cursor &&
          cursor <= t.text.data() + t.text.size()) {
        word = t.text;
        member = i && tokens[i - 1].text == ".";
        break;
      }
    }
    if (word.empty())
      return nullptr;
    std::optional<Id> found;
    if (auto it = targets.find(word.data()); it != targets.end())
      found = it->second;
    for (Id id = 0; id < tree.nodes.size() && !found; ++id) {
      auto &n = tree.nodes[id];
      if (n.value.data() == word.data() && n.value == word &&
          (kind(n.kind) || n.kind == "field" || n.kind == "variant" ||
           n.kind == "requirement" || n.kind == "type-param" ||
           n.kind == "size-param" || n.kind == "pattern"))
        found = id;
    }
    // Code that was not analyzed, such as an unused generic function, can only
    // be matched by name. That says nothing about a name after a dot.
    for (Id id = 0; id < tree.nodes.size() && !found && !member; ++id) {
      auto &n = tree.nodes[id];
      if (n.value == word && kind(n.kind) && kind(n.kind) != 13)
        found = id;
    }
    if (!found)
      return nullptr;
    auto decl = declared(*found);
    if (method == "textDocument/hover")
      return Object{{"contents",
                     Object{{"kind", "plaintext"}, {"value", detail(*found)}}},
                    {"range", wordRange(word, 1)}};
    auto id = buffer(decl);
    if (!id)
      return nullptr;
    auto file = source.getMemoryBuffer(id)->getBufferIdentifier();
    if (!file.starts_with("/"))
      return nullptr;
    return Object{{"uri", fileURI(Text(file))}, {"range", wordRange(decl, id)}};
  }
};

// Completes the name after a dot. Returns nothing if there is no dot.
std::optional<Array> completeMember(const Documents &docs,
                                    const std::string &path, Target target,
                                    const Object *position) {
  Text text = docs.at(path);
  auto offset = offsetOf(text, position);
  if (!offset)
    return {};
  auto begin = *offset - trailingWord(text.substr(0, *offset)).size();
  auto end = *offset + leadingWord(text.substr(*offset)).size();
  SourceMgr source;
  auto buffer = MemoryBuffer::getMemBufferCopy(text.substr(0, begin), path);
  Text input = buffer->getBuffer();
  source.AddNewSourceBuffer(std::move(buffer), {});
  Diagnostics quiet{source};
  quiet.silent = true;
  auto tokens = lex(input, quiet, true);
  tokens.pop_back();
  if (tokens.empty() || tokens.back().text != ".")
    return {};
  auto before = std::string(text.substr(0, begin)) + std::string(placeholder);
  auto after = std::string(text.substr(end));
  // Try to finish the statement or match arm that is being written.
  std::vector<std::string> attempts{before + after, before + ";" + after,
                                    before + " => {}," + after};
  // Otherwise keep only the expression before the dot, up to the line's end.
  auto i = tokens.size() - 1;
  auto chain = i;
  while (i) {
    auto t = tokens[i - 1];
    if (t.text == ")" || t.text == "]") {
      int open = 0;
      do {
        --i;
        open += tokens[i].text == ")" || tokens[i].text == "]";
        open -= tokens[i].text == "(" || tokens[i].text == "[";
      } while (i && open);
      chain = i;
      if (open || !i ||
          (tokens[i - 1].kind != Kind::Name && tokens[i - 1].text != ")" &&
           tokens[i - 1].text != "]" && tokens[i - 1].text != "?"))
        break;
    } else if (t.text == "?")
      --i;
    else if (t.kind == Kind::Name) {
      chain = --i;
      if (!i || tokens[i - 1].text != ".")
        break;
      --i;
    } else
      break;
  }
  if (chain + 1 < tokens.size()) {
    auto first = chain;
    while (first && tokens[first - 1].text != ";" &&
           tokens[first - 1].text != "}" &&
           (tokens[first - 1].text != "{" ||
            (first > 1 && tokens[first - 2].text == ".")))
      --first;
    auto at = [&](size_t n) { return tokens[n].text.data() - input.data(); };
    auto rest = after.find('\n');
    attempts.push_back(before.substr(0, at(first)) + before.substr(at(chain)) +
                       ";" +
                       (rest == std::string::npos ? "" : after.substr(rest)));
  }
  std::vector<std::unique_ptr<Session>> sessions;
  for (auto &attempt : attempts)
    if (auto s = std::make_unique<Session>(docs, path, attempt); s->complete)
      sessions.push_back(std::move(s));
  std::ranges::stable_sort(sessions, {},
                           [](auto &s) { return s->syntaxErrors; });
  for (auto &s : sessions) {
    s->analyze(target);
    if (auto list = s->members(); !list.empty())
      return list;
  }
  return Array{};
}

// Reads messages and can look ahead to one that has already arrived.
class Input {
  std::string bytes;
  std::optional<Value> next;
  bool fill() {
    char chunk[65536];
    ssize_t n;
    do
      n = ::read(STDIN_FILENO, chunk, sizeof chunk);
    while (n < 0 && errno == EINTR);
    if (n > 0)
      bytes.append(chunk, n);
    return n > 0;
  }
  std::optional<Value> read() {
    for (;;) {
      size_t size = 0;
      for (;;) {
        size_t end;
        while ((end = bytes.find('\n')) == std::string::npos)
          if (!fill())
            return {};
        auto line = StringRef(bytes).take_front(end).trim().str();
        bytes.erase(0, end + 1);
        if (line.empty())
          break;
        auto [key, value] = StringRef(line).split(':');
        if (key.equals_insensitive("Content-Length") &&
            value.trim().getAsInteger(10, size))
          return {};
      }
      if (!size || size > 16 * 1024 * 1024)
        return {};
      while (bytes.size() < size)
        if (!fill())
          return {};
      auto json = llvm::json::parse(StringRef(bytes).take_front(size));
      bytes.erase(0, size);
      if (json)
        return std::move(*json);
      consumeError(json.takeError());
    }
  }

public:
  // Returns nothing at the end of the input or after a malformed header.
  std::optional<Value> take() {
    if (next)
      return std::exchange(next, {});
    return read();
  }
  const Value *peek() {
    pollfd in{STDIN_FILENO, POLLIN, 0};
    if (!next && (!bytes.empty() || ::poll(&in, 1, 0) > 0))
      next = read();
    return next ? &*next : nullptr;
  }
};

struct Server {
  Documents docs;
  Target target = Target::Host;
  Input input;
  bool stopped = false;
  std::map<std::string, std::unique_ptr<Session>> sessions;
  // Analyses are kept until something they depend on changes.
  Session &session(const std::string &path) {
    auto &s = sessions[path];
    if (!s || !s->current())
      s = std::make_unique<Session>(docs, path, target);
    return *s;
  }
  void forget(const std::string &path) {
    std::erase_if(sessions,
                  [&](auto &entry) { return entry.second->dependsOn(path); });
  }
  // Whether the next message already replaces the text of this document.
  bool superseded(StringRef uri) {
    auto next = input.peek();
    auto request = next ? next->getAsObject() : nullptr;
    if (!request || request->getString("method") != "textDocument/didChange")
      return false;
    auto params = request->getObject("params");
    auto doc = params ? params->getObject("textDocument") : nullptr;
    return doc && doc->getString("uri") == uri;
  }
  void process(const Object &request) {
    auto method = request.getString("method").value_or("");
    auto id = request.get("id");
    auto reply = [&](Value result) {
      if (id)
        send(Object{
            {"jsonrpc", "2.0"}, {"id", *id}, {"result", std::move(result)}});
    };
    auto error = [&](int code, const char *message) {
      if (id)
        send(Object{{"jsonrpc", "2.0"},
                    {"id", *id},
                    {"error", Object{{"code", code}, {"message", message}}}});
    };
    if (stopped)
      return error(-32600, "server shut down");
    if (method == "initialize")
      return reply(
          Object{{"capabilities",
                  Object{{"textDocumentSync", 1},
                         {"hoverProvider", true},
                         {"definitionProvider", true},
                         {"documentSymbolProvider", true},
                         {"documentFormattingProvider", true},
                         {"completionProvider",
                          Object{{"triggerCharacters", Array{"."}}}}}}});
    if (method == "shutdown") {
      stopped = true;
      return reply(nullptr);
    }
    auto params = request.getObject("params");
    auto doc = params ? params->getObject("textDocument") : nullptr;
    if (!doc)
      return error(-32601, "unsupported method");
    auto uri = doc->getString("uri").value_or("");
    auto path = pathFromURI(uri);
    if (path.empty())
      return error(-32602, "expected a file URI");
    auto publish = [&](Array items) {
      send(Object{
          {"jsonrpc", "2.0"},
          {"method", "textDocument/publishDiagnostics"},
          {"params", Object{{"uri", uri}, {"diagnostics", std::move(items)}}}});
    };
    if (method == "textDocument/didClose") {
      docs.erase(path);
      forget(path);
      return publish({});
    }
    if (method == "textDocument/didOpen" ||
        method == "textDocument/didChange") {
      if (method == "textDocument/didChange") {
        auto edits = params->getArray("contentChanges");
        if (!edits || edits->empty() || !(doc = edits->back().getAsObject()) ||
            doc->get("range"))
          return;
      }
      auto text = doc->getString("text");
      if (!text)
        return;
      docs[path] = text->str();
      forget(path);
      if (superseded(uri))
        return;
      return publish(Array(session(path).diagnostics));
    }
    if (!docs.contains(path))
      return reply(nullptr);
    if (method == "textDocument/formatting") {
      SourceMgr source;
      auto &text = docs.at(path);
      auto buffer = MemoryBuffer::getMemBufferCopy(text, path);
      Text input = buffer->getBuffer();
      source.AddNewSourceBuffer(std::move(buffer), {});
      Diagnostics quiet{source};
      quiet.silent = true;
      auto result = format(input, quiet);
      // Broken code stays as it is. Its errors are already on display.
      if (!result || *result == text)
        return reply(Array{});
      auto lines = unsigned(std::ranges::count(text, '\n'));
      return reply(Array{Object{{"range", Object{{"start", point(0, 0)},
                                                 {"end", point(lines + 1, 0)}}},
                                {"newText", *result}}});
    }
    if (method == "textDocument/hover" || method == "textDocument/definition" ||
        method == "textDocument/completion" ||
        method == "textDocument/documentSymbol") {
      if (method == "textDocument/completion")
        if (auto list = completeMember(docs, path, target,
                                       params->getObject("position")))
          return reply(std::move(*list));
      return reply(session(path).query(method, *params));
    }
    error(-32601, "unsupported method");
  }
};
} // namespace
int languageServer(Target target) {
  Server server;
  server.target = target;
  while (auto message = server.input.take())
    if (auto request = message->getAsObject()) {
      if (request->getString("method") == "exit")
        break;
      server.process(*request);
    }
  return server.stopped ? 0 : 1;
}
} // namespace alloy
