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
  bool unroll = false;
  std::map<Text, Id> records;
  struct Field {
    Text owner, name;
    size_t index;
  };
  std::map<Text, Field> active;
  Id push(Node n) {
    if (out.nodes.size() >= 1000000)
      fail(0, "expansion node limit exceeded");
    out.nodes.push_back(std::move(n));
    return out.nodes.size() - 1;
  }
  Text literal(std::string value) {
    auto buffer =
        llvm::MemoryBuffer::getMemBufferCopy(value, "<field literal>");
    auto text = buffer->getBuffer();
    diag.source.AddNewSourceBuffer(std::move(buffer), {});
    return Text(text);
  }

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
    if (unroll && n.kind == "block") {
      std::vector<Id> statements;
      for (auto child : n.children) {
        auto &loop = nodes[child];
        if (loop.kind != "field-loop") {
          statements.push_back(clone(child, depth + 1));
          continue;
        }
        auto key = nodes[loop.children[0]].value;
        if (!records.contains(key))
          fail(child, "#for requires a named struct");
        if (active.contains(loop.value))
          fail(child, "duplicate #for variable");
        size_t index = 0;
        for (auto field : nodes[records.at(key)].children) {
          active[loop.value] = {key, nodes[field].value, index++};
          auto body = clone(loop.children[1], depth + 1);
          statements.push_back(push({"scope", {}, loop.span, {body}}));
          active.erase(loop.value);
        }
      }
      n.children = std::move(statements);
      return push(std::move(n));
    }
    if (unroll && n.kind == "project-field") {
      if (!active.contains(n.value))
        fail(id, "expected active #for variable");
      auto f = active.at(n.value);
      n.kind = "member";
      n.value = f.name;
      auto base = clone(n.children.front(), depth + 1);
      n.children = {base, push({"field-owner", f.owner, n.span, {}})};
      return push(std::move(n));
    }
    if (unroll && n.kind == "member" &&
        nodes[n.children.front()].kind == "name" &&
        active.contains(nodes[n.children.front()].value)) {
      auto f = active.at(nodes[n.children.front()].value);
      if (n.value == "name")
        return push({"literal",
                     literal("\"" + std::string(f.name) + "\""),
                     n.span,
                     {}});
      if (n.value == "index")
        return push({"literal", literal(std::to_string(f.index)), n.span, {}});
      if (n.value == "offset") {
        auto ty = push({"type", f.owner, n.span, {}});
        auto key = push({"field-name", f.name, n.span, {}});
        return push({"query", "offset_of", n.span, {ty, key}});
      }
      fail(id, "unknown #for field property");
    }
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
    return push(std::move(n));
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
  Tree fields(Id root) {
    unroll = true;
    for (auto item : nodes[root].children)
      if (nodes[item].kind == "struct")
        records[nodes[item].value] = item;
    out.root = clone(root);
    return std::move(out);
  }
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
             p.kind == "param" || p.kind == "mut-param" ||
             p.kind == "pattern") &&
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
  auto hasFields = [](const Tree &t) {
    return std::ranges::any_of(t.nodes, [](const Node &n) {
      return n.kind == "field-loop" || n.kind == "project-field";
    });
  };
  if (std::ranges::none_of(items,
                           [&](Id id) {
                             auto k = tree.nodes[id].kind;
                             return k == "generic" || k == "insert" ||
                                    k == "generator" || k == "meta";
                           }) &&
      !hasFields(tree))
    return tree;
  try {
    runGenerators(tree, diag, target);
    if (diag.errors)
      return {};
    // Rebuild the reachable tree so generator locals never enter later passes.
    tree = Expander(tree, diag).run(tree.root);
    if (hasFields(tree))
      return Expander(tree, diag).fields(tree.root);
    return tree;
  } catch (Failed &) {
    return {};
  }
}
} // namespace alloy
