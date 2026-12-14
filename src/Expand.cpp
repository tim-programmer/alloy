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
  using Methods = std::map<Text, Id>;
  std::map<Text, Methods> traits;
  std::map<std::pair<Text, Text>, Methods> implementations;
  using Names = std::map<Text, Text>;
  std::map<Text, Names> dispatch;
  std::map<Text, std::set<Text>> associated;
  std::map<std::pair<Text, Text>, Methods> definitions;
  std::map<Text, Methods> projections;
  std::map<std::pair<Text, Text>, Names> targets;
  Text self;

  static Text canonical(Text type) {
    if (type == "int")
      return "i32";
    if (type == "uint")
      return "u32";
    return type;
  }
  void collectTraits(const std::vector<Id> &items) {
    // Drop's signature is checked against the implementing struct in Sema.
    traits["Drop"].emplace("drop", 0);
    for (auto id : items) {
      auto &n = nodes[id];
      if (n.kind != "trait")
        continue;
      if (n.value == "type" || n.value == "usize")
        fail(id, "reserved generic parameter kind cannot name a trait");
      auto [entry, inserted] = traits.try_emplace(n.value);
      if (!inserted)
        fail(id, "duplicate trait");
      for (auto method : n.children) {
        if (nodes[method].kind == "associated-decl") {
          if (!associated[n.value].insert(nodes[method].value).second)
            fail(method, "duplicate associated type");
          continue;
        }
        if (!entry->second.emplace(nodes[method].value, method).second)
          fail(method, "duplicate trait method");
        std::set<Text> params;
        for (auto child : nodes[method].children) {
          auto &p = nodes[child];
          if ((p.kind == "param" || p.kind == "mut-param") &&
              !params.insert(p.value).second)
            fail(child, "duplicate trait parameter");
        }
      }
    }
    for (auto id : items) {
      auto &n = nodes[id];
      if (n.kind != "impl")
        continue;
      if (!traits.contains(n.value))
        fail(id, "unknown trait");
      auto &required = traits.at(n.value);
      auto type = canonical(nodes[n.children.front()].value);
      auto [entry, inserted] =
          implementations.try_emplace(std::pair{n.value, type});
      if (!inserted)
        fail(id, "duplicate trait implementation");
      auto &methods = entry->second;
      auto &defs = definitions[entry->first];
      auto &names = targets[entry->first];
      for (size_t i = 1; i < n.children.size(); ++i) {
        auto child = n.children[i];
        auto &m = nodes[child];
        if (m.kind == "associated-def") {
          if (!associated[n.value].contains(m.value))
            fail(child, "unknown associated type");
          if (!defs.emplace(m.value, m.children.front()).second)
            fail(child, "duplicate associated type");
          continue;
        }
        names[m.value] = nodes[m.children.front()].value;
        if (!required.contains(m.value))
          fail(child, "unknown trait method");
        if (!methods.emplace(m.value, m.children.front()).second)
          fail(child, "duplicate method mapping");
      }
      if (defs.size() != associated[n.value].size())
        fail(id, "missing associated type");
      for (auto &[name, method] : required) {
        if (methods.contains(name))
          continue;
        auto &c = nodes[method].children;
        if (n.value == "Drop" || c.empty() || nodes[c.back()].kind != "block")
          fail(id, "missing trait method '" + std::string(name) + "'");
        names[name] = literal("alloy.default." + std::string(n.value) + "." +
                              std::string(type) + "." + std::string(name));
      }
    }
  }
  // Preserve signatures only for traits requested as objects. Slots and
  // concrete checks both use the sorted method map for a stable ABI.
  Id interface(Id id) {
    auto &n = nodes[id];
    Node iface{"interface", n.value, n.span, {}};
    if (!associated[n.value].empty())
      return push(std::move(iface));
    for (auto &[name, method] : traits.at(n.value)) {
      auto slot = nodes[method];
      slot.kind = "slot";
      if (!slot.children.empty() && nodes[slot.children.back()].kind == "block")
        slot.children.pop_back();
      // Keep the original type syntax so Self outside the receiver can
      // never be mistaken for a scalar in an integer implementation.
      for (auto &c : slot.children)
        c = copySignature(c);
      iface.children.push_back(push(std::move(slot)));
    }
    return push(std::move(iface));
  }
  Id copySignature(Id id) {
    Node n = nodes[id];
    for (auto &c : n.children)
      c = copySignature(c);
    return push(std::move(n));
  }
  // Keep concrete signatures for semantic and lifetime checks, even when
  // no generic has yet requested this implementation.
  Id implementation(Id id, std::vector<Id> &expanded) {
    auto &n = nodes[id];
    if (n.value == "Drop")
      return clone(id);
    auto type = n.children.front();
    std::vector<Id> checks{clone(type)};
    self = nodes[type].value;
    auto key = std::pair{n.value, canonical(self)};
    auto &methods = implementations.at(key);
    dispatch["Self"] = targets.at(key);
    projections["Self"] = definitions.at(key);
    for (auto child : n.children)
      if (nodes[child].kind == "associated-def")
        checks.push_back(clone(child));
    for (auto &[name, required] : traits.at(n.value)) {
      Node check = nodes[required];
      check.kind = "trait-check";
      check.value = dispatch.at("Self").at(name);
      if (methods.contains(name))
        check.span = nodes[methods.at(name)].span;
      else {
        auto fn = clone(required);
        out.nodes[fn].kind = "function";
        out.nodes[fn].value = check.value;
        expanded.push_back(fn);
      }
      if (!check.children.empty() &&
          nodes[check.children.back()].kind == "block")
        check.children.pop_back();
      for (auto &c : check.children)
        c = clone(c);
      checks.push_back(push(std::move(check)));
    }
    dispatch.clear();
    projections.clear();
    self = {};
    return push({"impl", n.value, n.span, std::move(checks)});
  }
  // Instantiate syntax, not text. Each expansion gets independent node IDs
  // and resolves bindings in its own function scope during semantic analysis.
  Id clone(Id id, unsigned depth = 0, bool substitute = true) {
    if (depth >= 512)
      fail(id, "expansion nesting limit exceeded");
    Node n = nodes[id];
    if (n.kind == "associated") {
      auto &defs = projections[nodes[n.children.front()].value];
      if (!substitute || !defs.contains(n.value))
        fail(id, "unknown associated type");
      return clone(defs.at(n.value), depth + 1, false);
    }
    if (!self.empty() && n.kind == "type" && n.value == "Self")
      n.value = self;
    if (substitute && !dispatch.empty() && n.kind == "member") {
      auto &base = nodes[n.children.front()];
      if (base.kind == "name" && dispatch.contains(base.value)) {
        auto &methods = dispatch.at(base.value);
        if (!methods.contains(n.value))
          fail(id, "method not in trait bounds");
        n.kind = "trait-target";
        n.value = methods.at(n.value);
        n.children.clear();
        return push(std::move(n));
      }
    }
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
        if (n.kind == "construct" || n.kind == "record-pattern") {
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
      for (auto bound : p.children) {
        auto &arg = nodes[actual[i]];
        auto trait = nodes[bound].value;
        auto impl = implementations.find({trait, canonical(arg.value)});
        if (arg.kind != "type" || !arg.children.empty() ||
            impl == implementations.end())
          fail(actual[i],
               "type does not implement '" + std::string(trait) + "'");
        for (auto &[name, ty] : definitions.at(impl->first))
          if (!projections[p.value].emplace(name, ty).second)
            fail(bound, "ambiguous associated type in trait bounds");
        for (auto &[method, fn] : targets.at(impl->first))
          if (!dispatch[p.value].emplace(method, fn).second)
            fail(bound, "ambiguous method in trait bounds");
      }
      substitutions.emplace(p.value, actual[i]);
    }
    auto generated = clone(formal.back());
    original = {};
    alias = {};
    substitutions.clear();
    dispatch.clear();
    projections.clear();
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
    collectTraits(items);
    for (auto id : items) {
      auto &n = nodes[id];
      if (n.kind != "generic")
        continue;
      auto [known, added] = templates.emplace(n.value, id);
      if (!added) {
        diag.error(n.span, "duplicate generic declaration");
        diag.previous(nodes[known->second].span);
        throw Failed{};
      }
      std::set<Text> names{n.value};
      for (auto child : n.children) {
        auto &p = nodes[child];
        if (p.kind == "function" || p.kind == "struct")
          break;
        std::set<Text> bounds;
        for (auto bound : p.children) {
          auto key = nodes[bound].value;
          if (!traits.contains(key))
            fail(bound, "unknown trait bound");
          if (!bounds.insert(key).second)
            fail(bound, "duplicate trait bound");
        }
        if (!names.insert(p.value).second)
          fail(child, "duplicate generic parameter");
      }
      // Template names and parameters cannot be shadowed by value bindings.
      for (Id i = n.children.front() + 1; i < n.children.back(); ++i) {
        auto &p = nodes[i];
        if ((p.kind == "binding" || p.kind == "mut" || p.kind == "constant" ||
             p.kind == "param" || p.kind == "mut-param" ||
             p.kind == "pattern" || p.kind == "item") &&
            names.contains(p.value))
          fail(i, "local shadows generic parameter or template name");
      }
    }
    std::set<Text> requested;
    for (auto &node : nodes)
      if (node.kind == "dyn" || dynamicRef(node.kind))
        requested.insert(node.value);
    std::vector<Id> expanded;
    for (auto id : items) {
      auto &n = nodes[id];
      if (n.kind == "trait" && requested.contains(n.value))
        expanded.push_back(interface(id));
      if (n.kind == "generic" || n.kind == "trait")
        continue;
      if (n.kind == "impl") {
        expanded.push_back(implementation(id, expanded));
        continue;
      }
      expanded.push_back(n.kind == "insert" ? insert(id) : clone(id));
    }
    out.root = out.nodes.size();
    out.nodes.push_back({"module", {}, nodes[root].span, std::move(expanded)});
    return std::move(out);
  }
};
// Infer named types and lengths from argument shapes. Generated inserts are
// appended in source order, so earlier calls keep their postorder IDs even
// when another round is needed for nested calls.
class Inference {
  Tree &source;
  Diagnostics &diag;
  std::map<Text, Id> generics;
  std::map<Id, Text> rewrites;
  std::map<std::vector<Text>, Text> instances;

  Text store(std::string s) {
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(s, "<specialization>");
    Text t(buffer->getBuffer());
    diag.source.AddNewSourceBuffer(std::move(buffer), {});
    return t;
  }
  struct Args {
    std::map<Text, Text> types;
    std::map<Text, uint64_t> sizes;
  };
  void bind(const Analysis &a, Args &args, Id formal, Id actual) {
    auto &p = source.nodes[formal];
    auto &s = a.shapes[actual];
    if (p.kind == "array" && s.name == "[]<fixed>") {
      auto &count = source.nodes[p.children.front()];
      if (count.kind == "name")
        args.sizes.emplace(count.value, s.length);
      bind(a, args, p.children.back(), s.element);
    } else if (p.kind == "type") {
      if (p.children.empty()) {
        if (actual && !dynamicRef(s.name) && !s.element &&
            !a.applied.contains(s.name))
          args.types.emplace(p.value, s.name);
      } else if (p.value == s.name && s.element)
        bind(a, args, p.children.front(), s.element);
    } else if (p.kind == "sum-type" && a.applied.contains(s.name) &&
               s.name.starts_with(p.value)) {
      auto &variants = a.sums.at(s.name);
      bind(a, args, p.children[0],
           variants.at(p.value == "Option" ? "Some" : "Ok").payload);
      if (p.children.size() == 2)
        bind(a, args, p.children[1], variants.at("Err").payload);
    }
  }
  Text specialize(Id generic, const Node &call, const Analysis &a) {
    auto &g = source.nodes[generic];
    auto &params = source.nodes[g.children.back()].children;
    Args args;
    for (size_t i = 1; i < call.children.size() && i <= params.size(); ++i) {
      auto &param = source.nodes[params[i - 1]];
      if (param.kind != "param" && param.kind != "mut-param")
        break;
      auto actual = a.typeIds[call.children[i]];
      if (!actual)
        return {};
      bind(a, args, param.children.front(), actual);
    }
    std::vector<Text> key{g.value};
    std::vector<Node> argsNodes;
    for (auto id : g.children) {
      auto &p = source.nodes[id];
      if (p.kind == "function")
        break;
      bool size = p.kind == "size-param";
      if (size ? !args.sizes.contains(p.value) : !args.types.contains(p.value))
        return {};
      auto value = size ? store(std::to_string(args.sizes.at(p.value)))
                        : args.types.at(p.value);
      key.push_back(value);
      argsNodes.push_back({size ? "literal" : "type", value, call.span, {}});
    }
    if (instances.contains(key))
      return instances.at(key);
    auto alias = store("alloy.infer." + std::string(g.value) + "." +
                       std::to_string(instances.size()));
    instances.emplace(key, alias);
    argsNodes.push_back({"alias", alias, call.span, {}});
    Node request{"insert", g.value, call.span, {}};
    for (auto &arg : argsNodes) {
      request.children.push_back(source.nodes.size());
      source.nodes.push_back(std::move(arg));
    }
    source.nodes[source.root].children.push_back(source.nodes.size());
    source.nodes.push_back(std::move(request));
    return alias;
  }

public:
  Inference(Tree &tree, Diagnostics &diag) : source(tree), diag(diag) {
    for (auto id : tree.nodes[tree.root].children) {
      auto &n = tree.nodes[id];
      if (n.kind == "generic" &&
          tree.nodes[n.children.back()].kind == "function")
        generics[n.value] = id;
    }
  }
  bool resolve(Tree &tree, Target target, unsigned round) {
    if (generics.empty())
      return false;
    std::vector<Id> calls;
    for (Id id = 0; id < tree.nodes.size(); ++id) {
      auto &n = tree.nodes[id];
      if (n.kind != "call")
        continue;
      auto &fn = tree.nodes[n.children.front()];
      if (fn.kind != "name" || !generics.contains(fn.value))
        continue;
      if (rewrites.contains(id)) {
        fn.kind = "trait-target";
        fn.value = rewrites.at(id);
      } else
        calls.push_back(id);
    }
    if (calls.empty())
      return false;
    auto a = probeCalls(tree, diag, target);
    bool changed = false;
    Text pending;
    for (auto id : calls) {
      auto &call = tree.nodes[id];
      auto callee = call.children.front();
      if (a.declarations[callee])
        continue;
      if (round >= 32 || instances.size() >= 1024) {
        diag.error(call.span, "generic inference limit exceeded");
        throw Failed{};
      }
      auto alias = specialize(generics.at(tree.nodes[callee].value), call, a);
      if (alias.empty())
        pending = call.span;
      else {
        rewrites[id] = alias;
        changed = true;
      }
    }
    if (!changed && !pending.empty()) {
      diag.error(pending, "cannot infer generic arguments, use #insert");
      throw Failed{};
    }
    return changed;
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
                             return k == "trait" || k == "impl" ||
                                    k == "generic" || k == "insert" ||
                                    k == "generator" || k == "meta";
                           }) &&
      !hasFields(tree))
    return tree;
  try {
    runGenerators(tree, diag, target);
    if (diag.errors)
      return {};
    // Rebuild the reachable tree so generator locals never enter later passes.
    Inference inference(tree, diag);
    for (unsigned round = 0;; ++round) {
      auto out = Expander(tree, diag).run(tree.root);
      if (hasFields(out))
        out = Expander(out, diag).fields(out.root);
      if (!inference.resolve(out, target, round)) {
        out.inputs = std::move(tree.inputs);
        return out;
      }
    }
  } catch (Failed &) {
    return {};
  }
}
} // namespace alloy
