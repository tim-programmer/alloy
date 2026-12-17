#include "Files.h"
#include "Names.h"
#include "Platform.h"
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SaveAndRestore.h>
#include <set>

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
#ifdef _WIN32
  // file:///c%3A/folder names c:/folder.
  if (path.size() >= 3 && path[2] == ':')
    path.erase(0, 1);
#endif
  // As the loader names files, so that an open document stands in for the
  // file that another one imports.
  std::error_code ec;
  auto canonical = std::filesystem::weakly_canonical(path, ec);
  return ec ? "" : canonical.string();
}
std::string fileURI(Text path) {
  std::string uri = "file://";
#ifdef _WIN32
  if (path.size() >= 2 && path[1] == ':') {
    uri += '/';
    uri += path.substr(0, 2);
    path.remove_prefix(2);
  }
#endif
  for (unsigned char c : path) {
#ifdef _WIN32
    if (c == '\\')
      c = '/';
#endif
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

// Identifies a declaration across analyses.
struct Place {
  std::string file;
  size_t offset;
  bool operator==(const Place &) const = default;
};
// Whether the text mentions an identifier at all.
bool mentions(Text text, Text word) {
  for (size_t at = 0; (at = text.find(word, at)) != Text::npos; ++at)
    if ((!at || !wordByte(text[at - 1])) &&
        (at + word.size() == text.size() || !wordByte(text[at + word.size()])))
      return true;
  return false;
}
constexpr const char *semanticTypes[] = {
    "function",  "method",    "struct",   "enum",     "enumMember",
    "interface", "parameter", "variable", "property", "typeParameter"};
constexpr const char *semanticModifiers[] = {"declaration", "readonly"};

// What the command line says about the project.
struct Setup {
  Target target = Target::Host;
  std::vector<std::string> cOptions = {};
};

struct Session {
  SourceMgr source;
  Diagnostics diag{source};
  Array diagnostics;
  Tree tree;
  Analysis analysis;
  std::vector<Token> tokens;
  std::string path;
  const Setup &setup;
  // Names in the source and the nodes that declare them. Copies of generic
  // code share the positions of their template.
  std::map<const char *, Id, std::less<>> targets, declarations;
  std::map<Text, Id> globals;
  // The reported text, as far as it is on the first line. Where only a position
  // is known, the word there.
  static Object marked(const SMDiagnostic &d) {
    auto text = d.getLineContents();
    size_t begin = std::clamp<int>(d.getColumnNo(), 0, text.size());
    size_t end = begin;
    for (auto [first, last] : d.getRanges())
      if (first == begin)
        end = std::max(end, std::min<size_t>(last, text.size()));
    end = begin + text.slice(begin, end).rtrim().size();
    if (end == begin) {
      bool directive = text.drop_front(begin).starts_with("#");
      end += directive + leadingWord(text.drop_front(begin + directive)).size();
    }
    return range(std::max(1, d.getLineNo()) - 1, units(text.take_front(begin)),
                 units(text.slice(begin, end)));
  }
  // The line of this file through which another file or generated code came in.
  Text importer(SMLoc at) {
    auto id = at.isValid() ? source.FindBufferContainingLoc(at) : 0;
    while (id > 1) {
      at = source.getParentIncludeLoc(id);
      id = at.isValid() ? source.FindBufferContainingLoc(at) : 0;
    }
    if (!id)
      return {};
    auto rest =
        StringRef(at.getPointer(),
                  source.getMemoryBuffer(1)->getBufferEnd() - at.getPointer());
    return rest.split('\n').first.rtrim();
  }
  static void diagnostic(const SMDiagnostic &d, void *opaque) {
    auto &s = *static_cast<Session *>(opaque);
    auto message = d.getMessage().str();
    Object where = range(0, 0, 0);
    if (d.getFilename() == s.path)
      where = marked(d);
    else {
      message = d.getFilename().str() + ":" + std::to_string(d.getLineNo()) +
                ": " + message;
      if (auto site = s.importer(d.getLoc()); !site.empty())
        where = s.wordRange(site, 1);
    }
    s.diagnostics.push_back(
        Object{{"range", std::move(where)},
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
  Session(const Documents &docs, std::string file, const Setup &setup)
      : path(std::move(file)), setup(setup) {
    source.setDiagHandler(diagnostic, this);
    diag.documents = &docs;
    auto buffer = MemoryBuffer::getMemBufferCopy(docs.at(path), path);
    Text text = buffer->getBuffer();
    source.AddNewSourceBuffer(std::move(buffer), {});
    tokens = lex(text, diag);
    if (diag.errors) {
      recover({});
      return;
    }
    tree = parse(tokens, diag);
    if (diag.errors) {
      recover(std::move(tree));
      return;
    }
    auto written = tree;
    // A failed import or generator does not say which files it looked at.
    reusable = false;
    tree =
        loadImports(std::move(tree), path, setup.target, diag, setup.cOptions);
    if (diag.errors) {
      tree = {};
      link(written);
      return;
    }
    written = tree;
    if (isBuildScript(path)) {
      BuildPlan plan{};
      runGenerators(tree, diag, setup.target, &plan);
      reusable = !diag.errors;
      track(tree);
      tree = {};
      link(written);
      return;
    }
    tree = expand(std::move(tree), diag, setup.target);
    if (!diag.errors) {
      reusable = true;
      track(written);
      track(tree);
      analysis = check(tree, diag, setup.target);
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
  // Keeps names known while the file has syntax errors. Their statements are
  // missing from the tree, and the imports only matter if they are intact.
  void recover(Tree parsed) {
    SaveAndRestore errors(diag.errors, 0u);
    SaveAndRestore quiet(diag.silent, true);
    if (parsed.nodes.empty())
      parsed = parse(tokens, diag);
    diag.errors = 0;
    auto written = parsed;
    auto merged = loadImports(std::move(parsed), path, Target::Host, diag,
                              setup.cOptions);
    reusable = !diag.errors;
    if (reusable) {
      track(merged);
      written = std::move(merged);
    }
    tree = {};
    link(written);
  }
  // Analyzes unfinished code for completion. Statements with syntax errors are
  // left out, and nothing is reported.
  Session(const Documents &docs, std::string file, const Setup &setup,
          Text text)
      : path(std::move(file)), setup(setup) {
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
        tree.nodes, [](auto &n) { return n.value.ends_with(placeholder); });
  }
  unsigned syntaxErrors = 0;
  // Whether the placeholder is part of the code that could be parsed.
  bool complete = false;
  void analyze() {
    if (isBuildScript(path))
      return;
    auto written = tree;
    tree =
        loadImports(std::move(tree), path, setup.target, diag, setup.cOptions);
    if (!diag.errors) {
      written = tree;
      tree = expand(std::move(tree), diag, setup.target);
    }
    if (!diag.errors)
      analysis = check(tree, diag, setup.target);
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
  static bool declares(const Node &n) {
    return kind(n.kind) || n.kind == "field" || n.kind == "variant" ||
           n.kind == "requirement" || n.kind == "type-param" ||
           n.kind == "size-param" || n.kind == "meta-param" ||
           n.kind == "pattern" || n.kind == "alias" ||
           n.kind == "associated-decl" || n.kind == "field-loop" ||
           (n.kind == "for" && !n.value.empty());
  }
  // What a name in this file refers to or declares itself.
  Id resolve(Text word) const {
    for (auto names : {&targets, &declarations})
      if (auto it = names->find(word.data()); it != names->end())
        return it->second;
    return 0;
  }
  std::optional<Place> place(Id id) {
    auto name = declared(id);
    if (!inFile(name))
      return {};
    auto file = source.getMemoryBuffer(buffer(name));
    return Place{file->getBufferIdentifier().str(),
                 size_t(name.data() - file->getBufferStart())};
  }
  // Visible in other files, unlike a parameter or a local variable.
  bool exported(Id id) {
    auto &n = tree.nodes[id];
    if (n.kind == "field" || n.kind == "variant" || n.kind == "requirement" ||
        n.kind == "slot" || n.kind == "associated-decl")
      return true;
    auto decl = global(n.value);
    return decl && declared(decl).data() == declared(id).data();
  }
  size_t offset(Text word) const {
    return word.data() - tokens.front().text.data() + first;
  }
  // Offset of the first token, which can follow a comment.
  size_t first = 0;
  // All names in this file that stand for a declaration, including itself.
  std::vector<Text> uses(const Place &decl) {
    std::vector<Text> out;
    std::map<Id, bool> known;
    Text name;
    for (auto &t : tokens) {
      auto id = t.kind == Kind::Name ? resolve(t.text) : 0;
      // An import can give it another name in this file.
      if (!id || (!name.empty() && t.text != name) || t.text != declared(id))
        continue;
      auto [it, fresh] = known.try_emplace(id);
      if (fresh)
        it->second = place(id) == decl;
      if (it->second)
        out.push_back(name = t.text);
    }
    return out;
  }
  // A name that could stand for the declaration but was not resolved, or one
  // that a generator may look up by its text.
  std::optional<Text> doubtful(Text name) {
    for (auto &t : tokens)
      if (t.kind == Kind::Name && t.text == name && !resolve(t.text))
        return t.text;
    for (auto &n : tree.nodes)
      if ((n.kind == "generator" || n.kind == "meta") && buffer(n.span) == 1)
        for (auto &t : tokens)
          if (t.kind == Kind::String && t.text.data() >= n.span.data() &&
              t.text.data() < n.span.data() + n.span.size() &&
              mentions(t.text, name))
            return t.text;
    return {};
  }
  // Another declaration of the name in an #if. Each build keeps one of them, so
  // code after it means a different one there.
  std::optional<Text> varies(Text name, const Place &decl) {
    for (auto &n : tree.nodes)
      if (n.kind == "static-if" && buffer(n.span) == 1)
        for (auto &t : tokens)
          if (t.kind == Kind::Name && t.text == name &&
              declarations.contains(t.text.data()) &&
              std::less_equal<>{}(n.span.data(), t.text.data()) &&
              std::less<>{}(t.text.data(), n.span.data() + n.span.size()) &&
              place(resolve(t.text)) != decl)
            return t.text;
    return {};
  }
  Array semanticTokens() {
    Array data;
    auto text = source.getMemoryBuffer(1)->getBuffer();
    auto at = text.data();
    for (auto &t : tokens) {
      auto id = t.kind == Kind::Name ? resolve(t.text) : 0;
      if (!id)
        continue;
      auto &n = tree.nodes[id];
      auto k = n.kind;
      int type = k == "function" || k == "prototype" || k == "meta"      ? 0
                 : k == "requirement" || k == "slot"                     ? 1
                 : k == "struct"                                         ? 2
                 : k == "enum" || k == "union"                           ? 3
                 : k == "variant"                                        ? 4
                 : k == "trait" || k == "interface"                      ? 5
                 : k == "param" || k == "mut-param" || k == "meta-param" ? 6
                 : k == "field"                                          ? 8
                 : k == "type-param" || k == "associated-decl"           ? 9
                 : k == "alias"                                          ? -1
                                                                         : 7;
      if (type < 0)
        continue;
      bool fixed = k == "constant" || k == "binding" || k == "param" ||
                   k == "size-param" || k == "item" || k == "pattern" ||
                   k == "for";
      unsigned modifiers =
          (declared(id).data() == t.text.data()) | unsigned(fixed) << 1;
      auto gap = StringRef(at, t.text.data() - at);
      auto lines = unsigned(gap.count('\n'));
      if (lines)
        gap = gap.drop_front(gap.rfind('\n') + 1);
      // Positions are relative to the start of the previous name.
      for (int64_t part :
           {int64_t(lines), int64_t(units(gap)), int64_t(units(t.text)),
            int64_t(type), int64_t(modifiers)})
        data.push_back(part);
      at = t.text.data();
    }
    return data;
  }
  Text declared(Id id) {
    auto &n = tree.nodes[id];
    if (auto name = diag.original(n.value); inFile(name))
      return name;
    auto end = n.span.find("::");
    if (end == Text::npos)
      return n.value;
    return trailingWord(Text(StringRef(n.span.substr(0, end)).rtrim()));
  }
  bool inFile(Text word) {
    auto id = buffer(word);
    if (!id)
      return false;
    auto file = source.getMemoryBuffer(id)->getBufferIdentifier();
    return sys::path::is_absolute(file) && !file.contains(" <generated ") &&
           !file.ends_with(" (C imports)");
  }
  // Expansion drops traits and generic code. The declarations as they were
  // written are added after the checked ones, which come first in any search.
  void link(const Tree &written) {
    if (diag.errors && analysis.types.empty())
      tree = {};
    auto &nodes = tree.nodes;
    auto text = source.getMemoryBuffer(1)->getBuffer();
    first = tokens.front().text.data() - text.data();
    auto own = [&](Text word) {
      return std::less_equal<>{}(text.begin(), word.data()) &&
             std::less<>{}(word.data(), text.end());
    };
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
      if (decl && !word.empty() && own(word) && word == declared(decl))
        targets.emplace(word.data(), decl);
    };
    for (Id id = 0; id < analysis.declarations.size(); ++id) {
      auto &n = nodes[id];
      auto &c = n.children;
      auto decl = analysis.declarations[id];
      if (n.kind == "name" || n.kind == "await-until")
        refer(n.value, decl);
      else if (n.kind == "trait-target" && !n.span.contains('.'))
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
    for (auto &[at, decl] : names.targets) {
      // In `math.PI` the last part names the declaration.
      auto word = diag.original(Text(at, nodes[decl].value.size()));
      targets.emplace(
          word.contains('.') ? trailingWord(word).data() : word.data(), decl);
    }
    for (auto &[module, scope] : written.scopes)
      if (scope->prefix.empty())
        for (auto &n : written.nodes)
          if (n.module == module && n.kind == "import")
            for (auto child : n.children) {
              // Of `#import math.PI as pi;`, both names stand for PI.
              auto &part = written.nodes[child];
              auto &alias = written.nodes[n.children.back()].value;
              auto found = scope->names.find(alias);
              if (n.children.size() == 2 && own(part.value) &&
                  found != scope->names.end())
                if (auto decl = names.globals.find(found->second);
                    decl != names.globals.end())
                  targets.emplace(part.value.data(), decl->second);
            }
    scopes = written.scopes;
    globals.merge(names.globals);
    owners = std::move(names.owners);
    for (Id id = 0; id < nodes.size(); ++id)
      if (!nodes[id].value.empty() && own(nodes[id].value) &&
          declares(nodes[id]))
        declarations.emplace(nodes[id].value.data(), id);
  }
  std::map<Id, Id> owners;
  std::map<unsigned, std::shared_ptr<const Scope>> scopes;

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
      if (n.value.ends_with(placeholder) && n.value != placeholder &&
          scopes.contains(n.module)) {
        // After the name of a module come its declarations.
        auto module = n.value.substr(0, n.value.size() - placeholder.size());
        for (auto &[name, meaning] : scopes.at(n.module)->names)
          if (auto decl = global(meaning); decl && name.starts_with(module)) {
            auto k = kind(nodes[decl].kind);
            add(Text(name).substr(module.size()),
                k == 12   ? 3
                : k == 23 ? 22
                          : 6,
                detail(decl));
          }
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
      if (shape.name == "u16" || shape.name == "u32" || shape.name == "u64" ||
          shape.name == "u8" || shape.name == "usize") {
        unsigned width = shape.name == "usize" ? analysis.pointerBits()
                         : shape.name == "u8"  ? 8
                         : shape.name == "u16" ? 16
                         : shape.name == "u32" ? 32
                                               : 64;
        if (width > 8)
          add("u8", 5, "u8[index]: u8");
        if (width > 16)
          add("u16", 5, "u16[index]: u16");
        if (width > 32)
          add("u32", 5, "u32[index]: u32");
        add("bit", 5, "bit[index]: bool");
        add("bits", 5, "bits[first..end]: " + std::string(shape.name));
      }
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
      return fixUTF8(
          StringRef(n.span.substr(0, n.span.find_first_of("{;"))).trim());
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
           {"mut",   "return",   "if",       "else",      "while",
            "match", "break",    "continue", "for",       "struct",
            "defer", "bool",     "i32",      "u32",       "usize",
            "#test", "#unsafe",  "#import",  "#trait",    "#impl",
            "Drop",  "#generic", "#insert",  "#exchange", "#trap",
            "#run",  "#assert",  "widen",    "narrow",    "wrap",
            "trunc", "floor",    "ceil",     "round",     "#export",
            "cast",  "load",     "store",    "copy",      "leading_zeros"})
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
    if (auto id = resolve(word))
      found = id;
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
    // Generated code has no file. Go to what generated it.
    if (!inFile(decl)) {
      auto next = diag.generated.upper_bound(decl.data());
      if (next == diag.generated.begin())
        return nullptr;
      auto &code = std::prev(next)->second;
      auto at = size_t(decl.data() - code.text.data());
      auto part = std::ranges::upper_bound(code.parts, at, {},
                                           &Diagnostics::Generated::Part::at);
      if (at >= code.text.size() || part == code.parts.begin() ||
          std::prev(part)->sites.empty())
        return nullptr;
      decl = std::prev(part)->sites.back();
      decl = decl.substr(0, decl.find('\n'));
      if (!inFile(decl))
        return nullptr;
    }
    return location(decl);
  }
  Object location(Text word) {
    auto id = buffer(word);
    auto file = source.getMemoryBuffer(id)->getBufferIdentifier();
    return Object{{"uri", fileURI(Text(file))}, {"range", wordRange(word, id)}};
  }
  // The name under the cursor, or right before it.
  Text nameAt(const Object *position) {
    auto text = source.getMemoryBuffer(1)->getBuffer();
    auto at = offsetOf(text, position);
    if (at)
      for (auto &t : tokens)
        if (t.kind == Kind::Name && t.text.data() <= text.data() + *at &&
            text.data() + *at <= t.text.data() + t.text.size())
          return t.text;
    return {};
  }
};

// Completes the name after a dot. Returns nothing if there is no dot.
std::optional<Array> completeMember(const Documents &docs,
                                    const std::string &path, const Setup &setup,
                                    size_t offset) {
  Text text = docs.at(path);
  auto begin = offset - trailingWord(text.substr(0, offset)).size();
  auto end = offset + leadingWord(text.substr(offset)).size();
  SourceMgr source;
  auto buffer = MemoryBuffer::getMemBufferCopy(text.substr(0, begin), path);
  Text input = buffer->getBuffer();
  source.AddNewSourceBuffer(std::move(buffer), {});
  Diagnostics quiet{source};
  quiet.silent = true;
  auto tokens = lex(input, quiet, true);
  tokens.pop_back();
  // Nothing to complete inside a comment or string.
  auto done = tokens.empty() ? 0
                             : tokens.back().text.data() +
                                   tokens.back().text.size() - input.data();
  auto rest = StringRef(input).drop_front(done);
  if (rest.ltrim().starts_with("/*") || rest.ltrim().starts_with("\"") ||
      (!tokens.empty() && tokens.back().text.starts_with("//") &&
       !rest.contains('\n')))
    return Array{};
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
    auto line = after.find('\n');
    attempts.push_back(before.substr(0, at(first)) + before.substr(at(chain)) +
                       ";" +
                       (line == std::string::npos ? "" : after.substr(line)));
  }
  std::vector<std::unique_ptr<Session>> sessions;
  for (auto &attempt : attempts)
    if (auto s = std::make_unique<Session>(docs, path, setup, attempt);
        s->complete)
      sessions.push_back(std::move(s));
  std::ranges::stable_sort(sessions, {},
                           [](auto &s) { return s->syntaxErrors; });
  for (auto &s : sessions) {
    s->analyze();
    if (auto list = s->members(); !list.empty())
      return list;
  }
  return Array{};
}

// Describes the call around the cursor. `callee` finds a signature by name and,
// for a method, by its position.
Value signatureHelp(
    Text text, size_t offset,
    function_ref<std::string(Text name, size_t at, bool member)> callee) {
  SourceMgr source;
  auto buffer = MemoryBuffer::getMemBufferCopy(text.substr(0, offset), "");
  Text input = buffer->getBuffer();
  source.AddNewSourceBuffer(std::move(buffer), {});
  Diagnostics quiet{source};
  quiet.silent = true;
  auto tokens = lex(input, quiet);
  tokens.pop_back();
  int depth = 0;
  unsigned active = 0;
  for (size_t i = tokens.size(); i--;) {
    auto t = tokens[i].text;
    if (t == ")" || t == "]" || t == "}")
      ++depth;
    else if (t == "(" || t == "[" || t == "{") {
      if (depth) {
        --depth;
        continue;
      }
      if (t == "{" && (!i || tokens[i - 1].text != "."))
        return nullptr;
      // The cursor is inside an argument. Look at the call around it.
      if (t != "(" || !i || tokens[i - 1].kind != Kind::Name) {
        if (i && tokens[i - 1].kind == Kind::Keyword)
          return nullptr;
        active = 0;
        continue;
      }
      auto name = tokens[i - 1].text;
      auto label = callee(name, name.data() - input.data(),
                          i > 1 && tokens[i - 2].text == ".");
      auto open = label.find('(');
      if (open == std::string::npos)
        return nullptr;
      Array parameters;
      int nested = 0;
      size_t start = open + 1;
      for (auto at = start; at < label.size(); ++at) {
        char c = label[at];
        if (!nested && (c == ',' || c == ')')) {
          while (start < at && label[start] == ' ')
            ++start;
          auto before = StringRef(label);
          if (start < at)
            parameters.push_back(Object{
                {"label", Array{int64_t(units(before.take_front(start))),
                                int64_t(units(before.take_front(at)))}}});
          start = at + 1;
          if (c == ')')
            break;
        }
        nested += c == '(' || c == '[';
        nested -= c == ')' || c == ']';
      }
      return Object{
          {"signatures", Array{Object{{"label", label},
                                      {"parameters", std::move(parameters)}}}},
          {"activeSignature", 0},
          {"activeParameter", active}};
    } else if (!depth && t == ",")
      ++active;
    else if (!depth && t == ";")
      return nullptr;
  }
  return nullptr;
}

// Reads messages and can look ahead to one that has already arrived.
class Input {
  std::string bytes;
  std::optional<Value> next;
  bool fill() {
    char chunk[65536];
    auto n = platform::readInput(chunk, sizeof chunk);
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
    if (!next && (!bytes.empty() || platform::inputWaiting()))
      next = read();
    return next ? &*next : nullptr;
  }
};

struct Server {
  Documents docs;
  Setup setup;
  Input input;
  bool stopped = false;
  std::map<std::string, std::unique_ptr<Session>> sessions;
  // Analyses are kept until something they depend on changes.
  Session &session(const std::string &path) {
    auto &s = sessions[path];
    if (!s || !s->current())
      s = std::make_unique<Session>(docs, path, setup);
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
  std::vector<std::string> roots;
  // Open documents and all files below the open folders that mention a name.
  Documents mentioning(std::initializer_list<Text> names) const {
    Documents found;
    auto consider = [&](const std::string &path, Text text) {
      if (std::ranges::any_of(names, [&](Text n) { return mentions(text, n); }))
        found.emplace(path, text);
    };
    for (auto &[path, text] : docs)
      consider(path, text);
    std::vector<std::string> files;
    if (!roots.empty())
      collectFiles(roots, files);
    for (auto &name : files) {
      std::error_code ec;
      auto path = std::filesystem::canonical(name, ec).string();
      if (ec || docs.contains(path))
        continue;
      if (auto file = MemoryBuffer::getFile(path))
        consider(path, Text((*file)->getBuffer()));
    }
    return found;
  }
  Value references(const std::string &path, const Object &params) {
    auto &here = session(path);
    auto id = here.resolve(here.nameAt(params.getObject("position")));
    auto decl = id ? here.place(id) : std::nullopt;
    if (!decl)
      return nullptr;
    auto context = params.getObject("context");
    bool all =
        !context || context->getBoolean("includeDeclaration").value_or(true);
    Array list;
    auto add = [&](Session &s) {
      for (auto word : s.uses(*decl))
        if (all || Place{s.path, s.offset(word)} != *decl)
          list.push_back(s.location(word));
    };
    if (!here.exported(id)) {
      add(here);
      return list;
    }
    auto files = mentioning({here.declared(id)});
    auto view = docs;
    view.insert(files.begin(), files.end());
    for (auto &[file, text] : files)
      if (docs.contains(file))
        add(session(file));
      else {
        Session other(view, file, setup);
        add(other);
      }
    return list;
  }
  static std::string describe(Session &s, Text word) {
    auto line =
        s.source.getLineAndColumn(SMLoc::getFromPointer(word.data()), 1).first;
    return std::filesystem::path(s.path).filename().string() + ":" +
           std::to_string(line);
  }
  // Returns why the name under the cursor cannot be changed, if so.
  std::string fixedName(Session &s, Text word) {
    auto id = s.resolve(word);
    if (!id)
      return "nothing to rename here";
    auto decl = s.place(id);
    if (!decl)
      return "'" + std::string(word) + "' is declared in generated code";
    auto kind = s.tree.nodes[id].kind;
    if (kind == "prototype")
      return "the name of a C function is fixed";
    if (kind == "function" && word == "main")
      return "the name of the entry point is fixed";
    if (!s.exported(id))
      return {};
    for (auto &root : roots)
      if (StringRef(decl->file)
              .starts_with(root + sys::path::get_separator().str()))
        return {};
    return "'" + std::string(word) + "' is declared outside the open folder";
  }
  // Fills in the edits, or returns why it cannot be done. Applies them to a
  // copy first to see that every name keeps its meaning.
  std::string rename(const std::string &path, const Object &params,
                     Object &changes) {
    auto &here = session(path);
    auto word = here.nameAt(params.getObject("position"));
    if (auto reason = fixedName(here, word); !reason.empty())
      return reason;
    auto name = params.getString("newName").value_or("").str();
    if (!isIdentifier(name) || name == "_")
      return "'" + name + "' is not an identifier";
    std::string old(word);
    if (name == old)
      return {};
    auto id = here.resolve(word);
    auto decl = *here.place(id);
    auto files = here.exported(id) ? mentioning({old, name})
                                   : Documents{{path, docs.at(path)}};
    auto view = docs;
    view.insert(files.begin(), files.end());
    auto edited = view;
    struct File {
      std::vector<size_t> uses;
      unsigned errors;
    };
    std::map<std::string, File> before;
    for (auto &[file, text] : files) {
      Session s(view, file, setup);
      if (auto at = s.doubtful(old); at && here.exported(id))
        return "cannot tell what '" + old + "' means at " + describe(s, *at);
      if (auto at = s.varies(old, decl))
        return "cannot tell what '" + old + "' means in every build, see " +
               describe(s, *at);
      auto &state = before[file];
      state.errors = s.diag.errors;
      Array edits;
      auto words = s.uses(decl);
      for (auto use : words) {
        state.uses.push_back(s.offset(use));
        edits.push_back(
            Object{{"range", s.wordRange(use, 1)}, {"newText", name}});
      }
      for (auto at : llvm::reverse(state.uses))
        edited[file].replace(at, old.size(), name);
      if (!edits.empty())
        changes[fileURI(file)] = std::move(edits);
    }
    auto moved = [&](const std::string &file, size_t at) {
      auto state = before.find(file);
      if (state == before.end())
        return at;
      auto earlier = std::ranges::lower_bound(state->second.uses, at) -
                     state->second.uses.begin();
      return at + earlier * (name.size() - old.size());
    };
    decl.offset = moved(decl.file, decl.offset);
    for (auto &[file, state] : before) {
      Session s(edited, file, setup);
      if (s.diag.errors > state.errors) {
        for (auto &d : s.diagnostics)
          if (d.getAsObject()->getInteger("severity") == 1)
            return "renaming to '" + name + "' causes an error in " +
                   std::filesystem::path(file).filename().string() + ", " +
                   d.getAsObject()->getString("message")->str();
        return "renaming to '" + name + "' causes an error";
      }
      std::vector<size_t> expected, found;
      for (auto at : state.uses)
        expected.push_back(moved(file, at));
      for (auto use : s.uses(decl))
        found.push_back(s.offset(use));
      if (found != expected)
        return "'" + name + "' already means something else in " +
               std::filesystem::path(file).filename().string();
    }
    return {};
  }
  void process(const Object &request) {
    auto method = request.getString("method").value_or("");
    auto id = request.get("id");
    auto reply = [&](Value result) {
      if (id)
        send(Object{
            {"jsonrpc", "2.0"}, {"id", *id}, {"result", std::move(result)}});
    };
    auto error = [&](int code, StringRef message) {
      if (id)
        send(Object{{"jsonrpc", "2.0"},
                    {"id", *id},
                    {"error", Object{{"code", code}, {"message", message}}}});
    };
    if (stopped)
      return error(-32600, "server shut down");
    if (method == "initialize") {
      auto options = request.getObject("params");
      auto add = [&](std::optional<StringRef> uri) {
        if (auto path = uri ? pathFromURI(*uri) : ""; !path.empty())
          roots.push_back(path.size() > 1 && path.back() == '/'
                              ? path.substr(0, path.size() - 1)
                              : path);
      };
      if (auto folders =
              options ? options->getArray("workspaceFolders") : nullptr)
        for (auto &folder : *folders)
          if (auto f = folder.getAsObject())
            add(f->getString("uri"));
      if (roots.empty() && options)
        add(options->getString("rootUri"));
      Array types, modifiers;
      for (auto name : semanticTypes)
        types.push_back(name);
      for (auto name : semanticModifiers)
        modifiers.push_back(name);
      return reply(Object{
          {"capabilities",
           Object{{"textDocumentSync", 1},
                  {"hoverProvider", true},
                  {"definitionProvider", true},
                  {"documentSymbolProvider", true},
                  {"documentFormattingProvider", true},
                  {"referencesProvider", true},
                  {"renameProvider", Object{{"prepareProvider", true}}},
                  {"signatureHelpProvider",
                   Object{{"triggerCharacters", Array{"(", ","}}}},
                  {"semanticTokensProvider",
                   Object{{"legend",
                           Object{{"tokenTypes", std::move(types)},
                                  {"tokenModifiers", std::move(modifiers)}}},
                          {"full", true}}},
                  {"completionProvider",
                   Object{{"triggerCharacters", Array{"."}}}}}}});
    }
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
        if (auto at = offsetOf(docs.at(path), params->getObject("position")))
          if (auto list = completeMember(docs, path, setup, *at))
            return reply(std::move(*list));
      return reply(session(path).query(method, *params));
    }
    if (method == "textDocument/semanticTokens/full")
      return reply(Object{{"data", session(path).semanticTokens()}});
    if (method == "textDocument/references")
      return reply(references(path, *params));
    if (method == "textDocument/prepareRename") {
      auto &s = session(path);
      auto word = s.nameAt(params->getObject("position"));
      auto reason = fixedName(s, word);
      if (!reason.empty())
        return error(-32803, reason);
      return reply(s.wordRange(word, 1));
    }
    if (method == "textDocument/rename") {
      Object changes;
      auto reason = rename(path, *params, changes);
      if (!reason.empty())
        return error(-32803, reason);
      return reply(Object{{"changes", std::move(changes)}});
    }
    if (method == "textDocument/signatureHelp") {
      auto at = offsetOf(docs.at(path), params->getObject("position"));
      if (!at)
        return reply(nullptr);
      return reply(signatureHelp(
          docs.at(path), *at, [&](Text name, size_t at, bool member) {
            std::string label;
            if (member) {
              if (auto list = completeMember(docs, path, setup, at))
                for (auto &item : *list)
                  if (item.getAsObject()->getString("label") == StringRef(name))
                    label = item.getAsObject()->getString("detail")->str();
            } else {
              auto &s = session(path);
              if (auto id = s.global(name))
                if (auto k = s.tree.nodes[id].kind;
                    k == "function" || k == "prototype" || k == "meta")
                  label = s.detail(id);
            }
            // Put a signature that spans several lines on one.
            std::string line;
            for (char c : label)
              if (!isSpace(c))
                line += c;
              else if (!line.empty() && line.back() != ' ')
                line += ' ';
            return line;
          }));
    }
    error(-32601, "unsupported method");
  }
};
} // namespace
int languageServer(Target target, std::vector<std::string> cOptions) {
  platform::binaryStandardStreams();
  Server server;
  server.setup = {target, std::move(cOptions)};
  while (auto message = server.input.take())
    if (auto request = message->getAsObject()) {
      if (request->getString("method") == "exit")
        break;
      server.process(*request);
    }
  return server.stopped ? 0 : 1;
}
} // namespace alloy
