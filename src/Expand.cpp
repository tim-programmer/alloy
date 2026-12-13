#include "Frontend.h"
#include <algorithm>
#include <set>

namespace alloy {
namespace {
struct Failed {};
class Expander {
  const std::vector<Node> &nodes;
  Diagnostics &diag;
  Tree out;
  std::map<Text, Id> templates;
  std::map<Text, Id> substitutions;
  Text original, alias;

  [[noreturn]] void fail(Id id, Text message) {
    diag.error(nodes[id].span, llvm::StringRef(message));
    throw Failed{};
  }
  // Instantiate syntax, not text. Each expansion gets independent node IDs
  // and resolves bindings in its own function scope during semantic analysis.
  Id clone(Id id, unsigned depth = 0, bool substitute = true) {
    if (depth >= 512)
      fail(id, "expansion nesting limit exceeded");
    Node n = nodes[id];
    if (substitute && !original.empty()) {
      if (n.value == original &&
          (n.kind == "function" || n.kind == "struct" || n.kind == "type" ||
           n.kind == "construct" || n.kind == "name"))
        n.value = alias;
      else if (auto it = substitutions.find(n.value);
               it != substitutions.end()) {
        Id actual = it->second;
        bool size = nodes[actual].kind == "literal";
        if (n.kind == "type" || n.kind == "name") {
          if (size != (n.kind == "name"))
            fail(id, "incorrect use of generic parameter");
          return clone(actual, depth + 1, false);
        }
        if (n.kind == "construct") {
          if (size || !nodes[actual].children.empty())
            fail(id, "constructor needs a named type");
          n.value = nodes[actual].value;
        }
      }
    }
    for (auto &child : n.children)
      child = clone(child, depth + 1, substitute);
    if (out.nodes.size() >= 1000000)
      fail(id, "expansion node limit exceeded");
    out.nodes.push_back(std::move(n));
    return out.nodes.size() - 1;
  }
  Id insert(Id id) {
    auto &request = nodes[id];
    auto found = templates.find(request.value);
    if (found == templates.end())
      fail(id, "unknown generic declaration");
    auto &formal = nodes[found->second].children;
    auto &actual = request.children;
    if (actual.size() != formal.size())
      fail(id, "wrong number of generic arguments");
    original = request.value;
    alias = nodes[actual.back()].value;
    for (size_t i = 0; i + 1 < formal.size(); ++i) {
      auto &p = nodes[formal[i]];
      if ((p.kind == "size-param") != (nodes[actual[i]].kind == "literal"))
        fail(actual[i], "expected matching type or integer generic argument");
      substitutions.emplace(p.value, actual[i]);
    }
    auto generated = clone(formal.back());
    original = {};
    alias = {};
    substitutions.clear();
    return generated;
  }

public:
  Expander(const Tree &tree, Diagnostics &diag)
      : nodes(tree.nodes), diag(diag) {}
  Tree run(Id root) {
    auto &items = nodes[root].children;
    for (auto id : items) {
      auto &n = nodes[id];
      if (n.kind != "generic")
        continue;
      if (!templates.emplace(n.value, id).second)
        fail(id, "duplicate generic declaration");
      std::set<Text> names{n.value};
      for (auto child : n.children) {
        auto &p = nodes[child];
        if (p.kind == "function" || p.kind == "struct")
          break;
        if (!names.insert(p.value).second)
          fail(child, "duplicate generic parameter");
      }
      // Template names and parameters cannot be shadowed by value bindings.
      for (Id i = n.children.front() + 1; i < n.children.back(); ++i) {
        auto &p = nodes[i];
        if ((p.kind == "binding" || p.kind == "mut" || p.kind == "constant" ||
             p.kind == "param" || p.kind == "mut-param") &&
            names.contains(p.value))
          fail(i, "local shadows generic parameter or template name");
      }
    }
    std::vector<Id> expanded;
    for (auto id : items) {
      auto &n = nodes[id];
      if (n.kind == "generic")
        continue;
      expanded.push_back(n.kind == "insert" ? insert(id) : clone(id));
    }
    out.root = out.nodes.size();
    out.nodes.push_back({"module", {}, nodes[root].span, std::move(expanded)});
    return std::move(out);
  }
};
} // namespace
Tree expand(Tree tree, Diagnostics &diag, Target target) {
  auto &items = tree.nodes[tree.root].children;
  if (std::ranges::none_of(items, [&](Id id) {
        auto k = tree.nodes[id].kind;
        return k == "generic" || k == "insert" || k == "generator" ||
               k == "meta";
      }))
    return tree;
  try {
    runGenerators(tree, diag, target);
    if (diag.errors)
      return {};
    // Rebuild the reachable tree so generator locals never enter later passes.
    return Expander(tree, diag).run(tree.root);
  } catch (Failed &) {
    return {};
  }
}
} // namespace alloy
