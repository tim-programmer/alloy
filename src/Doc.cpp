#include "Files.h"
#include <algorithm>
#include <filesystem>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>

namespace alloy {
namespace {
namespace fs = std::filesystem;

std::string escape(Text text) {
  std::string out;
  for (char c : llvm::json::fixUTF8(llvm::StringRef(text))) {
    if (c == '&')
      out += "&amp;";
    else if (c == '<')
      out += "&lt;";
    else if (c == '>')
      out += "&gt;";
    else if (c == '"')
      out += "&quot;";
    else if (c == '\'')
      out += "&#39;";
    else if ((unsigned char)c >= 32 || c == '\n' || c == '\t')
      out += c;
  }
  return out;
}
std::string link(Text path) {
  std::string out;
  for (unsigned char c : path)
    if (llvm::isAlnum(c) || Text("/._~-").contains(c))
      out += char(c);
    else {
      out += '%';
      out += llvm::hexdigit(c >> 4);
      out += llvm::hexdigit(c & 15);
    }
  return out;
}

// The tokens of one buffer and the documentation written in it. Generated
// code has a buffer of its own and can be documented as well.
struct Source {
  std::vector<Token> tokens;
  std::map<const char *, std::string, std::less<>> docs;
  std::string about;

  Source(Text text, Diagnostics &diag) {
    std::string pending;
    for (auto &t : lex(text, diag, true)) {
      if (t.kind == Kind::End)
        break;
      if (t.kind != Kind::Comment) {
        if (!pending.empty())
          docs[t.text.data()] = std::move(pending);
        pending.clear();
        tokens.push_back(t);
        continue;
      }
      // Only a comment on a line of its own can document what follows.
      auto at = t.text.data();
      while (at != text.data() && (at[-1] == ' ' || at[-1] == '\t'))
        --at;
      if (at != text.data() && at[-1] != '\n')
        continue;
      auto line = t.text;
      while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.remove_suffix(1);
      bool file = line.starts_with("//!");
      if (!file && (!line.starts_with("///") || line.starts_with("////")))
        continue;
      line.remove_prefix(3);
      if (line.starts_with(' '))
        line.remove_prefix(1);
      if (!file)
        pending += std::string(line) + "\n";
      else if (tokens.empty())
        about += std::string(line) + "\n";
    }
  }
  // Tokens from the start of `span` up to `stop` or the end of the span.
  std::vector<Token> slice(Text span, const char *stop = nullptr) const {
    if (!stop)
      stop = span.data() + span.size();
    auto at = [](auto &t) { return t.text.data(); };
    return {std::ranges::lower_bound(tokens, span.data(), std::less<>{}, at),
            std::ranges::lower_bound(tokens, stop, std::less<>{}, at)};
  }
};

enum Section {
  Types,
  Traits,
  Implementations,
  Functions,
  Meta,
  Constants,
  Globals
};
constexpr const char *titles[] = {"Types",
                                  "Traits",
                                  "Implementations",
                                  "Functions",
                                  "Build-time functions",
                                  "Constants",
                                  "Variables, registers and events"};

struct Item {
  Section section;
  std::string name, anchor;
  // The whole declaration, and the function or struct inside its wrappers.
  Id id, inner;
  const Source *source;
  unsigned line;
  bool generated = false;
  bool foreign = false;
};

struct Module {
  // The name that readers see, the page, and the file itself.
  std::string name, page, file;
  llvm::SourceMgr buffers;
  Diagnostics diag{buffers};
  Tree tree;
  std::map<const char *, Source, std::less<>> sources;
  std::vector<Item> items;
  std::set<std::string> anchors;

  const Source &sourceOf(Text span) {
    auto id = buffers.FindBufferContainingLoc(
        llvm::SMLoc::getFromPointer(span.data()));
    Text text = buffers.getMemoryBuffer(id)->getBuffer();
    return sources.try_emplace(text.data(), text, diag).first->second;
  }
  unsigned lineOf(const char *at) {
    return buffers.getLineAndColumn(llvm::SMLoc::getFromPointer(at)).first;
  }
  void add(Section section, Id id, Id inner, std::string name,
           bool foreign = false) {
    auto &n = tree.nodes[id];
    Item item{section, name, std::move(name), id, inner, &sourceOf(n.span), 0};
    item.foreign = foreign;
    auto own = buffers.getMemoryBuffer(1);
    auto inside = [&](const char *at) {
      return std::less_equal<>{}(own->getBufferStart(), at) &&
             std::less<>{}(at, own->getBufferEnd());
    };
    item.generated = !inside(n.span.data()) || n.kind == "insert";
    if (inside(n.span.data()))
      item.line = lineOf(n.span.data());
    else if (auto next = diag.generated.upper_bound(n.span.data());
             next != diag.generated.begin()) {
      auto &code = std::prev(next)->second;
      size_t at = n.span.data() - code.text.data();
      for (auto &part : code.parts)
        if (part.at <= at && !part.sites.empty() &&
            inside(part.sites.back().data()))
          item.line = lineOf(part.sites.back().data());
    }
    // A type and a trait may share a name.
    for (auto base = item.anchor; !anchors.insert(item.anchor).second;)
      item.anchor = base + "-" + std::to_string(anchors.size());
    items.push_back(std::move(item));
  }
  void collect(Id id) {
    auto &n = tree.nodes[id];
    auto name = std::string(n.value);
    auto kind = n.kind;
    if (kind == "foreign")
      for (auto child : n.children)
        add(Functions, child, child, std::string(tree.nodes[child].value),
            true);
    else if (kind == "generic") {
      auto inner = n.children.back();
      add(tree.nodes[inner].kind == "struct" ? Types : Functions, id, inner,
          name);
    } else if (kind == "unsafe" || kind == "interrupt") {
      auto inner = n.children.front();
      add(Functions, id, inner, std::string(tree.nodes[inner].value));
    } else if (kind == "function")
      add(Functions, id, id, name);
    else if (kind == "meta")
      add(Meta, id, id, name);
    else if (kind == "struct" || kind == "enum" || kind == "union")
      add(Types, id, id, name);
    else if (kind == "trait")
      add(Traits, id, id, name);
    else if (kind == "impl")
      add(Implementations, id, id,
          name + "-for-" + std::string(tree.nodes[n.children.front()].value));
    else if (kind == "constant" || kind == "binding")
      add(Constants, id, id, name);
    else if (kind == "mut" || kind == "shared" || kind == "protected" ||
             kind == "event" || kind == "register")
      add(Globals, id, id, name);
    else if (kind == "insert") {
      auto alias = std::string(tree.nodes[n.children.back()].value);
      // What is inserted may live in another module or be a struct.
      auto type = std::ranges::any_of(tree.nodes, [&](auto &g) {
        return g.kind == "generic" && g.value == n.value &&
               tree.nodes[g.children.back()].kind == "struct";
      });
      add(type ? Types : Functions, id, id, alias);
    }
  }
  bool load(const std::string &path, Target target,
            const std::vector<std::string> &cOptions) {
    auto buffer = llvm::MemoryBuffer::getFile(path);
    if (!buffer) {
      llvm::errs() << path << ": " << buffer.getError().message() << "\n";
      return false;
    }
    std::error_code ec;
    file = fs::weakly_canonical(path, ec).string();
    Text input = (*buffer)->getBuffer();
    buffers.AddNewSourceBuffer(std::move(*buffer), {});
    auto tokens = lex(input, diag);
    if (!diag.errors)
      tree = parse(tokens, diag);
    if (!diag.errors)
      tree = loadImports(std::move(tree), path, target, diag, cOptions);
    if (diag.errors)
      return false;
    unsigned self = 0;
    for (auto &n : tree.nodes)
      self = std::max(self, n.module);
    if (std::ranges::any_of(tree.nodes[tree.root].children, [&](Id id) {
          return tree.nodes[id].kind == "generator";
        }))
      runGenerators(tree, diag, target);
    if (diag.errors)
      return false;
    for (auto id : tree.nodes[tree.root].children)
      if (tree.nodes[id].module == self)
        collect(id);
    // Generated code follows what was written by hand.
    std::ranges::stable_sort(
        items, {}, [](auto &i) { return std::pair(i.section, i.generated); });
    return true;
  }
};

constexpr const char *style =
    ":root{color-scheme:light dark;--line:#8885;--dim:#6b7280;--code:#8882}"
    "body{font:16px/1.55 system-ui,sans-serif;max-width:56rem;margin:0 auto;"
    "padding:1.5rem}"
    "h1{font-size:1.7rem}h2{margin-top:2.5rem;border-bottom:1px solid "
    "var(--line)}h3{margin:0;font-size:1.05rem}h4{margin:.8rem 0 .2rem}"
    "code,pre{font:.9em/1.5 ui-monospace,monospace}"
    "code,pre{background:var(--code);border-radius:4px}code{padding:.1em .3em}"
    "pre{padding:.7rem;white-space:pre-wrap;overflow-wrap:anywhere}"
    "pre a{text-decoration:none}pre a:hover{text-decoration:underline}"
    "article{margin:1.6rem 0}article:target{outline:2px solid var(--line);"
    "outline-offset:.6rem}"
    "dl{margin-left:1rem}dd{margin:0 0 .5rem 1.2rem}dd p,dt{margin:.2rem 0}"
    ".tag{font-size:.75rem;border:1px solid var(--line);border-radius:4px;"
    "padding:.05rem .35rem;margin-left:.4rem;font-weight:400}"
    ".dim{color:var(--dim);font-size:.85rem}"
    "ul.names{columns:14rem;list-style:none;padding:0}";

class Site {
  std::vector<std::unique_ptr<Module>> &modules;
  struct Place {
    size_t module;
    const Item *item;
  };
  std::map<std::string, std::vector<Place>, std::less<>> names;
  size_t current = 0;

  std::string up() const {
    std::string out;
    for (char c : modules[current]->page)
      if (c == '/')
        out += "../";
    return out;
  }
  // A name means the same as in the code: first the module itself, then
  // whatever it imports. Names outside the documented files are not linked.
  const Place *find(Text name) const {
    auto found = names.find(name);
    if (found == names.end())
      return nullptr;
    for (auto &place : found->second)
      if (place.module == current)
        return &place;
    auto &inputs = modules[current]->tree.inputs;
    for (auto &place : found->second)
      if (std::ranges::find(inputs, modules[place.module]->file) !=
          inputs.end())
        return &place;
    return nullptr;
  }
  std::string reference(const Place &to, const std::string &label) const {
    auto page = to.module == current ? "" : up() + modules[to.module]->page;
    return "<a href=\"" + link(page) + "#" + link(to.item->anchor) + "\">" +
           label + "</a>";
  }
  std::string named(Text name) const {
    auto place = find(name);
    return place ? reference(*place, escape(name)) : escape(name);
  }
  std::string code(std::vector<Token> tokens, const Item &item) const {
    bool cut = tokens.size() > 160;
    if (cut)
      tokens.resize(160);
    while (!tokens.empty() && tokens.back().text == ";")
      tokens.pop_back();
    std::set<Text> parameters;
    auto &nodes = modules[current]->tree.nodes;
    for (auto child : nodes[item.id].children)
      if (nodes[child].kind.ends_with("-param"))
        parameters.insert(nodes[child].value);
    auto text = joinTokens(tokens, [&](const Token &t, size_t i) {
      bool label = t.text == item.name ||
                   (i + 1 < tokens.size() &&
                    (tokens[i + 1].text == ":" || tokens[i + 1].text == "::"));
      bool member = i && tokens[i - 1].text == ".";
      return t.kind == Kind::Name && !label && !member &&
                     !parameters.contains(t.text)
                 ? named(t.text)
                 : escape(t.text);
    });
    return cut ? text + " ..." : text;
  }
  std::string words(Text line) const {
    std::string out;
    while (!line.empty()) {
      auto open = line.find('`');
      auto close = open == Text::npos ? open : line.find('`', open + 1);
      if (close == Text::npos)
        return out + escape(line);
      auto quoted = line.substr(open + 1, close - open - 1);
      out +=
          escape(line.substr(0, open)) + "<code>" + named(quoted) + "</code>";
      line.remove_prefix(close + 1);
    }
    return out;
  }
  // Paragraphs, lists, headings and code blocks. Everything else is text.
  std::string prose(Text docs) const {
    std::string out, open;
    auto close = [&] {
      if (!open.empty())
        out += open == "ul" ? "</li></ul>\n" : "</" + open + ">\n";
      open.clear();
    };
    while (!docs.empty()) {
      auto end = docs.find('\n');
      auto line = docs.substr(0, end);
      docs.remove_prefix(end == Text::npos ? docs.size() : end + 1);
      if (line.starts_with("```")) {
        if (open == "pre")
          close();
        else {
          close();
          out += "<pre>";
          open = "pre";
        }
      } else if (open == "pre")
        out += escape(line) + "\n";
      else if (line.find_first_not_of(" \t") == Text::npos)
        close();
      else if (line.starts_with("# ")) {
        close();
        out += "<h4>" + words(line.substr(2)) + "</h4>\n";
      } else if (line.starts_with("- ")) {
        if (open == "ul")
          out += "</li>\n<li>";
        else {
          close();
          out += "<ul><li>";
          open = "ul";
        }
        out += words(line.substr(2));
      } else if (open.empty()) {
        out += "<p>" + words(line);
        open = "p";
      } else
        out += "\n" + words(line);
    }
    close();
    return out;
  }
  static std::string docs(const Source &source, Text span) {
    auto found = source.docs.find(span.data());
    return found == source.docs.end() ? "" : found->second;
  }
  static std::string summary(Text docs) {
    auto end = docs.find("\n\n");
    auto first = docs.substr(0, end);
    while (!first.empty() && first.back() == '\n')
      first.remove_suffix(1);
    return std::string(first);
  }
  static std::string head(const std::string &title, const std::string &root) {
    return "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta "
           "charset=\"utf-8\">\n<meta name=\"viewport\" "
           "content=\"width=device-width\">\n<title>" +
           title + "</title>\n<style>" + style + "</style>\n</head>\n<body>\n" +
           (root.empty() ? ""
                         : "<nav><a href=\"" + root +
                               "index.html\">All modules</a></nav>\n");
  }
  std::string member(Text span, const char *stop, const Item &item,
                     const char *tag = "") const {
    return "<dt><code>" + code(item.source->slice(span, stop), item) +
           "</code>" + tag + "</dt>\n<dd>" + prose(docs(*item.source, span)) +
           "</dd>\n";
  }
  const char *body(const Node &n) const {
    auto &nodes = modules[current]->tree.nodes;
    if (n.children.empty() || nodes[n.children.back()].kind != "block")
      return nullptr;
    return nodes[n.children.back()].span.data();
  }
  std::string implementations(const Item &item) const {
    // Both sides of an implementation may live in other modules.
    std::string out;
    auto self = const_cast<Site *>(this);
    auto here = current;
    for (size_t i = 0; i < modules.size(); ++i)
      for (auto &impl : modules[i]->items) {
        if (impl.section != Implementations)
          continue;
        auto &nodes = modules[i]->tree.nodes;
        auto &n = nodes[impl.id];
        auto trait = n.value, type = nodes[n.children.front()].value;
        self->current = i;
        auto side = find(item.section == Traits ? trait : type);
        self->current = here;
        if (!side || side->item != &item)
          continue;
        Place to{i, &impl};
        out += "<li><code>" +
               reference(to, escape(trait) + " for " + escape(type)) +
               "</code></li>\n";
      }
    return out.empty() ? out
                       : "<h4>Implementations</h4>\n<ul>" + out + "</ul>\n";
  }
  std::string entry(const Item &item) const {
    auto &nodes = modules[current]->tree.nodes;
    auto &n = nodes[item.id];
    auto &inner = nodes[item.inner];
    auto tag = [](Text name) {
      return "<span class=\"tag\">" + std::string(name) + "</span>";
    };
    std::string title = item.name, tags, details;
    auto stop = body(inner);
    auto heading = [&](Text name) {
      details += "<h4>" + std::string(name) + "</h4>\n";
    };
    bool unsafe = n.kind == "unsafe" || inner.unsafe || item.foreign;
    if (item.generated)
      tags += tag("generated");
    if (unsafe)
      tags += tag("unsafe");
    if (item.foreign)
      tags += tag("C");
    if (inner.async)
      tags += tag("async");
    if (inner.exported)
      tags += tag("exported");
    if (n.kind == "interrupt")
      tags += tag("interrupt " + std::string(n.value) +
                  (n.urgent ? ", urgent" : ""));
    if (inner.opaque)
      tags += tag("opaque");

    if (inner.kind == "struct" || inner.kind == "enum" ||
        inner.kind == "union") {
      // The fields follow below with their documentation.
      for (auto &t : item.source->slice(inner.span))
        if (t.text == "{") {
          stop = t.text.data();
          break;
        }
      std::string members;
      for (auto child : inner.children)
        if (nodes[child].kind != "storage")
          members += member(nodes[child].span, nullptr, item);
      if (inner.opaque)
        details += "<p class=\"dim\">Only its own module can construct it or "
                   "use its fields.</p>\n";
      else if (!members.empty()) {
        heading(inner.kind == "struct" ? "Fields" : "Variants");
        details += "<dl>\n" + members + "</dl>\n";
      }
    } else if (n.kind == "trait") {
      stop = n.value.data() + n.value.size();
      std::string types, methods;
      for (auto child : n.children) {
        auto &m = nodes[child];
        if (m.kind == "associated-decl")
          types += member(m.span, nullptr, item);
        else
          methods +=
              member(m.span, body(m), item,
                     body(m) ? "<span class=\"tag\">default</span>" : "");
      }
      if (!types.empty()) {
        heading("Associated types");
        details += "<dl>\n" + types + "</dl>\n";
      }
      if (!methods.empty()) {
        heading("Methods");
        details += "<dl>\n" + methods + "</dl>\n";
      }
    } else if (n.kind == "impl") {
      auto type = nodes[n.children.front()].span;
      title = std::string(n.value) + " for " + std::string(type);
      stop = type.data() + type.size();
      details += "<dl>\n";
      for (size_t i = 1; i < n.children.size(); ++i) {
        auto &m = nodes[n.children[i]];
        details +=
            "<dt><code>" + escape(m.value) + " = " +
            code(item.source->slice(nodes[m.children.front()].span), item) +
            "</code></dt>\n";
      }
      details += "</dl>\n";
    }
    auto text = docs(*item.source, n.span);
    if (text.empty())
      text = docs(*item.source, inner.span);
    if (unsafe && !("\n" + text).contains("\n# Safety\n"))
      details += "<h4>Safety</h4>\n<p>Calls need <code>#unsafe</code>. What "
                 "callers must guarantee is not documented.</p>\n";
    if (item.section == Types || item.section == Traits)
      details += implementations(item);

    std::string signature;
    if (n.kind == "generic")
      signature = code(item.source->slice(n.span, inner.span.data()), item) +
                  "\n" + code(item.source->slice(inner.span, stop), item);
    else
      signature = code(item.source->slice(n.span, stop), item);
    std::string out = "<article id=\"" + escape(item.anchor) + "\">\n<h3>" +
                      escape(title) + tags + "</h3>\n<pre>" + signature +
                      "</pre>\n" + prose(text) + details;
    if (item.line)
      out += "<p class=\"dim\">" +
             std::string(!item.generated      ? "Line "
                         : n.kind == "insert" ? "Instance inserted on line "
                                              : "Generated by line ") +
             std::to_string(item.line) + "</p>\n";
    return out + "</article>\n";
  }

public:
  explicit Site(std::vector<std::unique_ptr<Module>> &modules)
      : modules(modules) {
    for (size_t i = 0; i < modules.size(); ++i)
      for (auto &item : modules[i]->items)
        if (item.section != Implementations)
          names[item.name].push_back({i, &item});
  }
  std::string page(size_t index) {
    current = index;
    auto &m = *modules[index];
    auto out =
        head(escape(m.name), up()) + "<h1>" + escape(m.name) + "</h1>\n" +
        prose(m.sourceOf(m.buffers.getMemoryBuffer(1)->getBuffer()).about);
    if (m.items.empty())
      out += "<p>This module declares nothing to document.</p>\n";
    std::optional<Section> section;
    for (auto &item : m.items) {
      if (section != item.section)
        out += "<h2>" + std::string(titles[item.section]) + "</h2>\n";
      section = item.section;
      out += entry(item);
    }
    return out + "</body>\n</html>\n";
  }
  std::string index() {
    auto out = head("Alloy API", "") + "<h1>Alloy API</h1>\n<dl>\n";
    for (current = 0; current < modules.size(); ++current) {
      auto &m = *modules[current];
      auto about =
          summary(m.sourceOf(m.buffers.getMemoryBuffer(1)->getBuffer()).about);
      out += "<dt><a href=\"" + link(m.page) + "\">" + escape(m.name) +
             "</a></dt>\n<dd>" + escape(about) + "</dd>\n";
    }
    out += "</dl>\n<h2>All declarations</h2>\n<ul class=\"names\">\n";
    for (auto &[name, places] : names)
      for (auto &place : places)
        out += "<li><a href=\"" + link(modules[place.module]->page) + "#" +
               link(place.item->anchor) + "\"><code>" + escape(name) +
               "</code></a></li>\n";
    return out + "</ul>\n</body>\n</html>\n";
  }
};

// Names a module by its path below the working directory, or else below the
// folder that was asked for, so that pages never show where a checkout is.
std::string moduleName(const std::string &path,
                       const std::vector<std::string> &arguments) {
  auto inside = [](const fs::path &p) {
    return p.is_relative() && !p.empty() && *p.begin() != "..";
  };
  auto plain = fs::path(path).lexically_normal();
  if (inside(plain))
    return plain.generic_string();
  std::error_code ec;
  auto real = fs::canonical(path, ec);
  for (auto &argument : arguments) {
    auto folder = fs::canonical(argument, ec);
    if (ec || !fs::is_directory(folder, ec))
      continue;
    auto relative = real.lexically_relative(folder.parent_path());
    if (inside(relative))
      return relative.generic_string();
  }
  return real.filename().string();
}
constexpr Text marker = ".alloydoc";
} // namespace

int documentFiles(const std::vector<std::string> &paths, Target target,
                  const std::string &output,
                  const std::vector<std::string> &cOptions) {
  std::vector<std::string> files;
  if (!collectFiles(paths, files))
    return 2;
  std::erase_if(files, [](auto &path) { return isBuildScript(path); });
  if (files.empty()) {
    llvm::errs() << "no modules to document\n";
    return 2;
  }
  fs::path root = output;
  std::error_code ec;
  // Remember what was written, to remove pages of deleted modules later.
  std::vector<std::string> old;
  if (auto list = llvm::MemoryBuffer::getFile((root / marker).string())) {
    auto [first, rest] = (*list)->getBuffer().split('\n');
    while (first == "alloydoc 1" && !rest.empty()) {
      auto [name, more] = rest.split('\n');
      fs::path page = name.str();
      if (page.is_relative() && page == page.lexically_normal() &&
          *page.begin() != ".." && page.extension() == ".html")
        old.push_back(page.generic_string());
      rest = more;
    }
  } else if (fs::exists(root, ec) &&
             (!fs::is_directory(root, ec) || !fs::is_empty(root, ec))) {
    llvm::errs() << output
                 << " holds other files, expected a new or empty directory\n";
    return 2;
  }
  std::vector<std::unique_ptr<Module>> modules;
  std::set<std::string> pages;
  bool failed = false;
  for (auto &path : files) {
    auto m = std::make_unique<Module>();
    m->name = moduleName(path, paths);
    // Links have forward slashes on every system.
    m->page = "modules/" +
              fs::path(m->name).replace_extension(".html").generic_string();
    if (!pages.insert(m->page).second) {
      llvm::errs() << "two modules are named " << m->name << "\n";
      return 2;
    }
    if (m->load(path, target, cOptions))
      modules.push_back(std::move(m));
    else
      failed = true;
  }
  if (failed)
    return 1;
  std::ranges::sort(modules, {}, [](auto &m) { return m->name; });
  Site site(modules);
  std::map<std::string, std::string> contents;
  for (size_t i = 0; i < modules.size(); ++i)
    contents[modules[i]->page] = site.page(i);
  contents["index.html"] = site.index();
  std::string list = "alloydoc 1\n";
  for (auto &[name, _] : contents)
    list += name + "\n";
  for (auto &name : old)
    if (!contents.contains(name))
      fs::remove(root / name, ec);
  // The list goes first, so an interrupted run can be repeated.
  contents[std::string(marker)] = list;
  for (auto &[name, text] : contents) {
    auto file = (root / name).string();
    auto before = llvm::MemoryBuffer::getFile(file);
    if (before && (*before)->getBuffer() == text)
      continue;
    fs::create_directories(fs::path(file).parent_path(), ec);
    std::error_code error;
    llvm::raw_fd_ostream out(file, error);
    if (!error) {
      out << text;
      out.close();
      error = out.error();
      out.clear_error();
    }
    if (error) {
      llvm::errs() << file << ": " << error.message() << "\n";
      return 2;
    }
  }
  llvm::outs() << "documented " << modules.size() << " modules in "
               << (root / "index.html").string() << "\n";
  return 0;
}
} // namespace alloy
