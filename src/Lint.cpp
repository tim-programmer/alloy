#include "Files.h"
#include <algorithm>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <unordered_set>

namespace alloy {
namespace {
// What every checked copy of a local says about it. A generic function has
// one copy per instance, and all of them share the span of the source.
struct Local {
  Text name;
  Text kind;
  bool used = false, changed = false, owns = false;
};

class Linter {
  const std::vector<Token> &tokens;
  const std::vector<Node> &nodes;
  const Analysis &a;
  const char *begin, *end;
  std::map<const char *, Local, std::less<>> locals;
  // Names in the file that the checker resolved to some declaration.
  std::unordered_set<const char *> resolved;
  std::vector<std::pair<const char *, const char *>> functions;
  std::map<const char *, Text, std::less<>> unreachable;

  bool own(Text text) const {
    return std::less_equal<>{}(begin, text.data()) &&
           std::less<>{}(text.data(), end);
  }
  static bool local(Text kind) {
    return kind == "binding" || kind == "mut" || kind == "constant" ||
           kind == "mut-param" || kind == "item";
  }
  // Finds the variable whose own storage a place belongs to, if any.
  void change(Id id) {
    for (;;) {
      auto &n = nodes[id];
      if (n.kind == "name") {
        auto found = locals.find(nodes[a.declarations[id]].value.data());
        if (a.declarations[id] && found != locals.end())
          found->second.changed = true;
        return;
      }
      bool step = n.kind == "member" || n.kind == "index" || n.kind == "slice";
      if (!step && !(n.kind == "unary" && n.value == "#unsafe"))
        return;
      id = n.children.front();
      // Writing through a reference leaves the variable holding it alone.
      auto type = a.types[id];
      if (step && (type.starts_with("&") || type.starts_with("*") ||
                   type == "[]mut" || type == "[]"))
        return;
    }
  }
  void collect(Id id) {
    auto &n = nodes[id];
    if (local(n.kind) && own(n.value)) {
      auto &entry = locals[n.value.data()];
      entry.name = n.value;
      entry.kind = n.kind;
      entry.owns |= a.needsDrop(a.typeIds[id]);
    }
    for (auto child : n.children)
      collect(child);
  }
  void uses(Id id) {
    auto &n = nodes[id];
    if (n.kind == "name" && a.declarations[id]) {
      if (own(n.value))
        resolved.insert(n.value.data());
      auto found = locals.find(nodes[a.declarations[id]].value.data());
      if (found != locals.end())
        found->second.used = true;
    }
    if (n.kind == "assign" || (n.kind == "unary" && n.value == "&mut") ||
        (n.kind == "slice" && n.value == "[]mut"))
      change(n.children.front());
    for (auto child : n.children)
      uses(child);
  }
  // Every #if in the file, with its else. Other builds may leave out what is
  // inside, so it says nothing about the code after it.
  std::vector<std::pair<const char *, const char *>> optional;
  void regions() {
    auto close = [&](size_t i) {
      for (int depth = 0; i < tokens.size(); ++i) {
        auto text = tokens[i].text;
        depth += text == "(" || text == "{" || text == "[";
        depth -= text == ")" || text == "}" || text == "]";
        if (!depth)
          break;
      }
      return i;
    };
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
      if (tokens[i].text != "#if")
        continue;
      auto end = close(close(i + 1) + 1);
      while (end + 2 < tokens.size() && tokens[end + 1].text == "else")
        end = tokens[end + 2].text == "#if" ? close(close(end + 3) + 1)
                                            : close(end + 2);
      if (end < tokens.size())
        optional.emplace_back(tokens[i].text.data(), tokens[end].text.data());
    }
  }
  // Whether some #if holds the first place but not the second.
  bool leaves(Id from, const char *to) const {
    auto at = nodes[from].span.data();
    return std::ranges::any_of(optional, [&](auto &region) {
      auto in = [&](const char *p) {
        return std::less_equal<>{}(region.first, p) &&
               std::less<>{}(p, region.second);
      };
      return in(at) && !in(to);
    });
  }
  // The same rules decide in the checker whether a function returns.
  bool block(Id id) {
    bool returns = false, reported = false;
    Id last = 0;
    for (auto child : nodes[id].children) {
      if (returns && !leaves(last, nodes[child].span.data()) &&
          !std::exchange(reported, true) && own(nodes[child].span))
        unreachable[nodes[child].span.data()] = nodes[child].span;
      if (statement(child)) {
        returns = true;
        last = child;
      }
    }
    return returns && !leaves(last, nodes[id].span.data());
  }
  bool statement(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "return" || n.kind == "break" || n.kind == "continue" ||
        n.kind == "trap")
      return true;
    if (n.kind == "unsafe" || n.kind == "critical")
      return block(c[0]);
    // How often a #for body is repeated depends on the type.
    if (n.kind == "scope") {
      block(c[0]);
      return false;
    }
    if (n.kind == "while" || n.kind == "for") {
      block(c.back());
      return endless(nodes, id);
    }
    if (n.kind == "if") {
      bool first = block(c[1]);
      return c.size() == 3 && block(c[2]) && first;
    }
    if (n.kind == "match") {
      bool all = c.size() > 1;
      for (size_t i = 1; i < c.size(); ++i)
        all &= block(nodes[c[i]].children.back());
      return all;
    }
    return false;
  }
  // A #for over a struct without fields drops its body, so names in there
  // are never resolved. Any such mention counts as every kind of use.
  void unresolved() {
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
      auto &t = tokens[i];
      if (t.kind != Kind::Name || resolved.contains(t.text.data()) ||
          locals.contains(t.text.data()))
        continue;
      auto next = tokens[i + 1].text;
      if ((i && tokens[i - 1].text == ".") || next == ":" || next == ":=" ||
          next == "::")
        continue;
      auto at = t.text.data();
      auto fn = std::ranges::upper_bound(functions, at, {},
                                         [](auto &f) { return f.first; });
      if (fn == functions.begin() || std::less<>{}((--fn)->second, at))
        continue;
      for (auto it = locals.lower_bound(fn->first);
           it != locals.end() && std::less<>{}(it->first, fn->second); ++it)
        if (it->second.name == t.text)
          it->second.used = it->second.changed = true;
    }
  }

public:
  Linter(const std::vector<Token> &tokens, const Tree &tree,
         const Analysis &analysis)
      : tokens(tokens), nodes(tree.nodes), a(analysis),
        begin(tokens.front().text.data()), end(tokens.back().text.data()) {}
  std::vector<Finding> run(Id root) {
    std::vector<Id> found;
    auto visit = [&](auto &self, Id id) -> void {
      for (auto child : nodes[id].children) {
        auto kind = nodes[child].kind;
        if (kind == "function")
          found.push_back(child);
        else if (kind == "test" || kind == "unsafe" || kind == "interrupt")
          self(self, child);
      }
    };
    visit(visit, root);
    regions();
    std::erase_if(found, [&](Id id) { return !own(nodes[id].span); });
    for (auto id : found) {
      auto span = nodes[id].span;
      functions.emplace_back(span.data(), span.data() + span.size());
      collect(id);
    }
    std::ranges::sort(functions);
    for (auto id : found) {
      uses(id);
      block(nodes[id].children.back());
    }
    unresolved();
    std::vector<Finding> out;
    for (auto &[at, span] : unreachable)
      out.push_back({"unreachable-code", span, "statement is never reached"});
    for (auto &[at, v] : locals) {
      auto name = "'" + std::string(v.name) + "'";
      if (v.name.starts_with('_'))
        continue;
      // A parameter is part of an interface, and an owner may exist only for
      // what happens when it is dropped.
      if (!v.used && v.kind != "mut-param" && !v.owns)
        out.push_back({"unused-local", v.name,
                       "unused local " + name +
                           ", start its name with '_' if this is intended"});
      else if (!v.changed && (v.kind == "mut" || v.kind == "mut-param"))
        out.push_back({"redundant-mut", v.name,
                       name + " is never changed, remove 'mut'"});
    }
    std::ranges::stable_sort(out, std::less<>{},
                             [](auto &f) { return f.span.data(); });
    return out;
  }
};
} // namespace

std::vector<Finding> lint(const std::vector<Token> &tokens, const Tree &tree,
                          const Analysis &analysis) {
  return Linter(tokens, tree, analysis).run(tree.root);
}
bool isBuildScript(Text path) {
  auto name = llvm::sys::path::filename(path);
  return name == "build.alloy" || name.ends_with(".build.alloy");
}

int lintFiles(const std::vector<std::string> &paths, Target target,
              const std::map<Text, Severity> &levels,
              const std::vector<std::string> &cOptions) {
  std::vector<std::string> files;
  if (paths.size() == 1 && paths.front() == "-")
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
    auto tokens = lex(input, diag);
    Tree tree;
    if (!diag.errors)
      tree = parse(tokens, diag);
    // A build script has only code for the build, which no rule looks at.
    if (!diag.errors && isBuildScript(path))
      continue;
    if (!diag.errors)
      tree = loadImports(std::move(tree), path, target, diag, cOptions);
    if (!diag.errors)
      tree = expand(std::move(tree), diag, target);
    Analysis analysis;
    if (!diag.errors)
      analysis = check(tree, diag, target);
    if (diag.errors) {
      status = 1;
      continue;
    }
    for (auto &f : lint(tokens, tree, analysis)) {
      auto found = levels.find(f.rule);
      auto level = found == levels.end() ? Severity::Warning : found->second;
      if (level == Severity::Allow)
        continue;
      bool error = level == Severity::Error;
      auto start = llvm::SMLoc::getFromPointer(f.span.data());
      auto stop = llvm::SMLoc::getFromPointer(f.span.data() + f.span.size());
      source.PrintMessage(llvm::errs(), start,
                          error ? llvm::SourceMgr::DK_Error
                                : llvm::SourceMgr::DK_Warning,
                          f.message + " [" + std::string(f.rule) + "]",
                          {llvm::SMRange(start, stop)}, {}, false);
      if (error)
        status = 1;
    }
  }
  return status;
}
} // namespace alloy
