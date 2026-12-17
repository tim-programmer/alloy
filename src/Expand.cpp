#include "Names.h"
#include <algorithm>
#include <set>

namespace alloy {
namespace {
struct Failed {};
// One spelling per type, whatever names and layout the source used for it.
std::string spell(const std::vector<Node> &nodes, Id id) {
  auto &n = nodes[id];
  if (n.kind == "literal") {
    uint64_t value = 0;
    llvm::StringRef text(n.value);
    bool bad = text.consume_front("0x") ? text.getAsInteger(16, value)
                                        : text.getAsInteger(10, value);
    return bad ? std::string(n.value) : std::to_string(value);
  }
  if (n.kind == "array")
    return (n.value == "#soa" ? "#soa [" : "[") + spell(nodes, n.children[0]) +
           "]" + spell(nodes, n.children[1]);
  if (n.kind == "binary")
    return "(" + spell(nodes, n.children[0]) + " " + std::string(n.value) +
           " " + spell(nodes, n.children[1]) + ")";
  if (dynamicRef(n.kind))
    return std::string(n.kind) + " " + std::string(n.value);
  if (n.kind == "function-type") {
    std::string out = "(";
    bool result = n.value == "->";
    for (size_t i = 0; i + result < n.children.size(); ++i)
      out += (i ? ", " : "") + spell(nodes, n.children[i]);
    out += ")";
    if (result)
      out += " -> " + spell(nodes, n.children.back());
    return out;
  }
  if (n.kind == "sum-type" || n.kind == "applied") {
    std::string out(n.value);
    for (size_t i = 0; i < n.children.size(); ++i)
      out += (i ? ", " : "(") + spell(nodes, n.children[i]);
    return out + ")";
  }
  if (n.children.empty())
    return std::string(n.value == "int"    ? "i32"
                       : n.value == "uint" ? "u32"
                                           : n.value);
  return std::string(n.value) + (n.value.ends_with("mut") ? " " : "") +
         spell(nodes, n.children.front());
}
// Whether some syntax names a generic struct together with its arguments.
bool applies(const std::vector<Node> &nodes, Id id) {
  return nodes[id].kind == "applied" ||
         std::ranges::any_of(nodes[id].children,
                             [&](Id child) { return applies(nodes, child); });
}
// Replaces constants in generic arguments with their values. Instances belong
// to the module, where a local constant is unknown or hidden by another one.
class Constants {
  Tree &tree;
  Diagnostics &diag;
  std::map<Id, Id> declarations;
  std::map<Id, std::optional<uint64_t>> values;

  std::optional<uint64_t> value(Id name, unsigned depth) {
    auto &nodes = tree.nodes;
    auto found = declarations.find(name);
    if (found == declarations.end() || nodes[found->second].kind != "constant")
      return {};
    // A constant that depends on itself has no value.
    auto [it, fresh] = values.try_emplace(found->second);
    if (fresh)
      it->second = constantLength(
          nodes, nodes[found->second].children.back(),
          [&](Id id, unsigned level) { return value(id, level); }, depth);
    return it->second;
  }
  // Parameters of generics stay until there is an instance.
  void replace(Id id, bool count) {
    auto &n = tree.nodes[id];
    auto found = declarations.find(id);
    if (found != declarations.end()) {
      auto kind = tree.nodes[found->second].kind;
      if (auto size = value(id, 0)) {
        auto buffer = llvm::MemoryBuffer::getMemBufferCopy(
            std::to_string(*size), "<constant>");
        n.kind = "literal";
        n.value = Text(buffer->getBuffer());
        diag.source.AddNewSourceBuffer(std::move(buffer), {});
      } else if (kind == "constant" || (count && kind != "size-param")) {
        diag.error(n.span, "generic argument requires a constant integer "
                           "expression without calls or negative values");
        throw Failed{};
      }
      return;
    }
    for (size_t i = 0; i < n.children.size(); ++i)
      replace(n.children[i], n.kind == "array" ? i == 0 : count);
  }

public:
  Constants(Tree &tree, Diagnostics &diag) : tree(tree), diag(diag) {
    std::vector<Id> places;
    std::vector<Id> pending{tree.root};
    while (!pending.empty()) {
      auto id = pending.back();
      pending.pop_back();
      auto &n = tree.nodes[id];
      if (n.kind == "applied" || n.kind == "insert")
        places.push_back(id);
      pending.insert(pending.end(), n.children.begin(), n.children.end());
    }
    if (places.empty())
      return;
    declarations = declarationsOf(tree.nodes, tree.root);
    for (auto id : places) {
      llvm::ArrayRef<Id> args(tree.nodes[id].children);
      for (auto arg : tree.nodes[id].kind == "insert" ? args.drop_back() : args)
        replace(arg, false);
    }
  }
};
// A specialized struct, with its arguments in the expanded tree.
struct Instance {
  Text generic;
  std::vector<Id> arguments;
};
class Expander {
  const std::vector<Node> &nodes;
  Diagnostics &diag;
  Tree out;
  std::map<Text, Id> templates;
  std::set<Text> used;
  // Arguments in the expanded tree.
  std::map<Text, Id> substitutions;
  // Names of specialized structs by their spelling, such as Pair(u8, 4). An
  // empty name stands for several #insert declarations with one spelling.
  std::map<std::string, Text> names;
  std::map<Text, Instance> instances;
  // Specializations that no #insert has named.
  struct Request {
    Text generic, name;
    Id site;
  };
  std::vector<Request> requests;
  // Drop functions that apply to every instance of a generic struct.
  std::map<Text, Id> destructors;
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
  Id copyBuilt(Id id, unsigned depth) {
    Node n = out.nodes[id];
    if (depth >= 512) {
      diag.error(n.span, "expansion nesting limit exceeded");
      throw Failed{};
    }
    for (auto &child : n.children)
      child = copyBuilt(child, depth + 1);
    return push(std::move(n));
  }
  // Equal lengths have to give one spelling and so one instance.
  void fold(Id id) {
    auto &n = out.nodes[id];
    if (n.kind == "array") {
      auto &count = out.nodes[n.children.front()];
      if (count.kind == "binary")
        if (auto size =
                constantLength(out.nodes, n.children.front(), [](Id, unsigned) {
                  return std::optional<uint64_t>();
                }))
          count = {"literal", literal(std::to_string(*size)), count.span, {}};
    }
    for (auto child : n.children)
      fold(child);
  }
  std::vector<Id> arguments(llvm::ArrayRef<Id> actual, unsigned depth) {
    std::vector<Id> args;
    for (auto id : actual) {
      auto &n = nodes[id];
      // Only the template knows whether a lone name is a type or a size.
      auto size = n.kind == "type" && n.children.empty()
                      ? substitutions.find(n.value)
                      : substitutions.end();
      args.push_back(size != substitutions.end()
                         ? copyBuilt(size->second, depth)
                         : clone(id, depth + 1));
      fold(args.back());
    }
    return args;
  }
  std::string spelling(Text generic, const std::vector<Id> &args) {
    std::string text(generic);
    for (size_t i = 0; i < args.size(); ++i)
      text += (i ? ", " : "(") + spell(out.nodes, args[i]);
    return text + ")";
  }
  Text apply(Id id, unsigned depth) {
    auto &n = nodes[id];
    auto found = templates.find(n.value);
    if (found == templates.end() ||
        nodes[nodes[found->second].children.back()].kind != "struct")
      fail(id, "unknown generic struct");
    auto args = arguments(n.children, depth);
    auto text = spelling(n.value, args);
    if (auto known = names.find(text); known != names.end()) {
      if (known->second.empty())
        fail(id, "several #insert declarations name this type, use one of "
                 "their names");
      return known->second;
    }
    if (instances.size() >= 1024)
      fail(id, "generic instance limit exceeded");
    auto name = literal(text);
    names.emplace(std::move(text), name);
    instances[name] = {n.value, std::move(args)};
    requests.push_back({n.value, name, id});
    return name;
  }
  // Inserted names come first, so that every use of a type finds its name.
  void nameInstances(const std::vector<Id> &items) {
    for (bool nested : {false, true})
      for (auto id : items) {
        auto &n = nodes[id];
        auto found = templates.find(n.value);
        if (n.kind != "insert" || found == templates.end() ||
            nodes[nodes[found->second].children.back()].kind != "struct")
          continue;
        llvm::ArrayRef<Id> actual(n.children);
        actual = actual.drop_back();
        if (std::ranges::any_of(
                actual, [&](Id arg) { return applies(nodes, arg); }) != nested)
          continue;
        auto args = arguments(actual, 0);
        auto alias = nodes[n.children.back()].value;
        auto [it, fresh] = names.emplace(spelling(n.value, args), alias);
        if (!fresh)
          it->second = {};
        instances[alias] = {n.value, std::move(args)};
      }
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
        out.nodes[fn].unsafe = false;
        if (check.unsafe)
          fn = push({"unsafe", {}, check.span, {fn}});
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
    if (n.kind == "applied")
      return push({"type", apply(id, depth), n.span, {}});
    if (n.kind == "construct-applied") {
      n.kind = "construct";
      n.value = apply(n.children.front(), depth);
      n.children.erase(n.children.begin());
      for (auto &child : n.children)
        child = clone(child, depth + 1, substitute);
      return push(std::move(n));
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
        auto &argument = out.nodes[actual];
        bool size = argument.kind == "literal";
        if (n.kind == "type" || n.kind == "name") {
          if (size != (n.kind == "name"))
            fail(id, "incorrect use of generic parameter");
          return copyBuilt(actual, depth + 1);
        }
        if (n.kind == "construct" || n.kind == "record-pattern") {
          if (size || argument.kind != "type" || !argument.children.empty())
            fail(id, "constructor needs a named type");
          n.value = argument.value;
        }
      }
    }
    for (auto &child : n.children)
      child = clone(child, depth + 1, substitute);
    return push(std::move(n));
  }
  // `#impl Drop for Box` covers each Box(...). Inference requests the function
  // and the implementation for every instance, see `destroy`.
  bool genericDrop(Id id) {
    auto &n = nodes[id];
    auto found = templates.find(nodes[n.children.front()].value);
    if (n.kind != "impl" || n.value != "Drop" || found == templates.end())
      return false;
    auto &item = nodes[found->second];
    if (nodes[item.children.back()].kind != "struct" || item.module != n.module)
      fail(id, "Drop requires a struct defined in this module");
    auto name = nodes[n.children.at(1)].children.front();
    auto target = templates.find(nodes[name].value);
    auto kinds = [&](Id generic) {
      std::vector<Text> out;
      for (auto part : nodes[generic].children)
        out.push_back(nodes[part].kind);
      out.pop_back();
      return out;
    };
    if (target == templates.end() ||
        nodes[nodes[target->second].children.back()].kind != "function" ||
        nodes[nodes[target->second].children.back()].unsafe ||
        kinds(target->second) != kinds(found->second))
      fail(name,
           "Drop for a generic struct requires a safe generic function with "
           "the same parameters");
    destructors[item.value] = id;
    return true;
  }
  Id insert(Id id) {
    auto &request = nodes[id];
    if (!request.value.empty() &&
        !nodes[request.children.back()].value.starts_with("alloy.destroy."))
      for (auto &[name, impl] : destructors)
        if (nodes[nodes[nodes[impl].children[1]].children[0]].value ==
            request.value)
          fail(id, "drop functions are called automatically");
    llvm::ArrayRef<Id> actual(request.children);
    return specialize(id, request.value, arguments(actual.drop_back(), 0),
                      nodes[actual.back()].value);
  }
  Id specialize(Id id, Text generic, const std::vector<Id> &actual, Text name) {
    auto found = templates.find(generic);
    if (found == templates.end())
      fail(id, "unknown generic declaration");
    used.insert(generic);
    auto &formal = nodes[found->second].children;
    if (actual.size() + 1 != formal.size())
      fail(id, "wrong number of generic arguments");
    original = generic;
    alias = name;
    auto fail = [&](Id arg, Text message) {
      diag.error(out.nodes[arg].span, llvm::StringRef(message));
      throw Failed{};
    };
    for (size_t i = 0; i + 1 < formal.size(); ++i) {
      auto &p = nodes[formal[i]];
      if ((p.kind == "size-param") != (out.nodes[actual[i]].kind == "literal"))
        fail(actual[i], "expected matching type or integer generic argument");
      for (auto bound : p.children) {
        auto &arg = out.nodes[actual[i]];
        auto trait = nodes[bound].value;
        auto impl = implementations.find({trait, canonical(arg.value)});
        if (arg.kind != "type" || !arg.children.empty() ||
            impl == implementations.end())
          fail(actual[i],
               "type does not implement '" + std::string(trait) + "'");
        for (auto &[name, ty] : definitions.at(impl->first))
          if (!projections[p.value].emplace(name, ty).second)
            this->fail(bound, "ambiguous associated type in trait bounds");
        for (auto &[method, fn] : targets.at(impl->first))
          if (!dispatch[p.value].emplace(method, fn).second)
            this->fail(bound, "ambiguous method in trait bounds");
      }
      substitutions.emplace(p.value, actual[i]);
    }
    auto generated = clone(formal.back());
    original = {};
    alias = {};
    substitutions.clear();
    dispatch.clear();
    projections.clear();
    if (std::exchange(out.nodes[generated].unsafe, false))
      return push({"unsafe", {}, out.nodes[generated].span, {generated}});
    return generated;
  }

public:
  Expander(const Tree &tree, Diagnostics &diag)
      : nodes(tree.nodes), diag(diag) {}
  const std::map<Text, Instance> &specialized() const { return instances; }
  const std::map<Text, Id> &dropped() const { return destructors; }
  // Generic declarations without an instance and traits nothing implements.
  std::vector<Id> unused(Id root) const {
    std::vector<Id> out;
    for (auto id : nodes[root].children) {
      auto &n = nodes[id];
      if (n.kind == "generic" && !used.contains(n.value))
        out.push_back(id);
      if (n.kind == "trait" &&
          std::ranges::none_of(implementations, [&](auto &entry) {
            return entry.first.first == n.value;
          }))
        out.push_back(id);
    }
    return out;
  }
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
    for (auto id : items)
      if (nodes[id].kind == "impl")
        genericDrop(id);
    nameInstances(items);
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
        if (n.value != "Drop" ||
            !templates.contains(nodes[n.children.front()].value))
          expanded.push_back(implementation(id, expanded));
        continue;
      }
      expanded.push_back(n.kind == "insert" ? insert(id) : clone(id));
    }
    // Specializing a struct can request further ones. They follow everything
    // else, which keeps the IDs of calls stable between rounds of inference.
    for (size_t i = 0; i < requests.size(); ++i) {
      auto [generic, name, site] = requests[i];
      auto args = instances.at(name).arguments;
      expanded.push_back(specialize(site, generic, args, name));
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
  std::set<Text> destroyed;

  Text store(std::string s) {
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(s, "<specialization>");
    Text t(buffer->getBuffer());
    diag.source.AddNewSourceBuffer(std::move(buffer), {});
    return t;
  }
  struct Args {
    // The canonical spelling and, unless that is a plain name, the syntax.
    std::map<Text, std::pair<Text, Id>> types;
    std::map<Text, uint64_t> sizes;
  };
  // Specialized structs, with their arguments copied to the source tree.
  std::map<Text, Instance> known;
  Id import(const std::vector<Node> &from, Id id) {
    Node n = from[id];
    for (auto &child : n.children)
      child = import(from, child);
    source.nodes.push_back(std::move(n));
    return source.nodes.size() - 1;
  }
  void bindApplied(Args &args, Id formal, Text actual) {
    auto &parts = source.nodes[formal].children;
    auto found = known.find(actual);
    if (found == known.end() ||
        found->second.generic != source.nodes[formal].value)
      return;
    auto &given = found->second.arguments;
    for (size_t i = 0; i < std::min(parts.size(), given.size()); ++i)
      bindSyntax(args, parts[i], given[i]);
  }
  void bindSyntax(Args &args, Id formal, Id actual) {
    auto &p = source.nodes[formal];
    auto &x = source.nodes[actual];
    if (p.kind == "applied")
      bindApplied(args, formal, x.value);
    else if (p.children.empty() && (p.kind == "type" || p.kind == "name")) {
      auto text = spell(source.nodes, actual);
      uint64_t size;
      if (x.kind != "literal")
        args.types.emplace(p.value, std::pair{store(text), actual});
      else if (!llvm::StringRef(text).getAsInteger(10, size))
        args.sizes.emplace(p.value, size);
    } else if (p.kind == x.kind && p.value == x.value &&
               p.children.size() == x.children.size())
      for (size_t i = 0; i < p.children.size(); ++i)
        bindSyntax(args, p.children[i], x.children[i]);
  }
  void bind(const Analysis &a, Args &args, Id formal, Id actual) {
    auto &p = source.nodes[formal];
    auto &s = a.shapes[actual];
    if (p.kind == "applied")
      bindApplied(args, formal, s.name);
    else if (p.kind == "array" && s.name == "[]<fixed>") {
      auto &count = source.nodes[p.children.front()];
      if (count.kind == "name")
        args.sizes.emplace(count.value, s.length);
      bind(a, args, p.children.back(), s.element);
    } else if (p.kind == "type") {
      if (p.children.empty()) {
        if (actual && !dynamicRef(s.name) && !s.element &&
            !a.applied.contains(s.name) && !a.signatures.contains(s.name))
          args.types.emplace(p.value, std::pair{s.name, Id(0)});
      } else if (p.value == "&" || p.value == "&mut") {
        // A missing or different borrow is reported when the call is checked.
        bool borrowed = s.name == "&" || s.name == "&mut";
        bind(a, args, p.children.front(), borrowed ? s.element : actual);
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
    auto complete = [&] {
      return std::ranges::all_of(g.children, [&](Id id) {
        auto &p = source.nodes[id];
        return p.kind == "size-param"
                   ? args.sizes.contains(p.value)
                   : p.kind != "type-param" || args.types.contains(p.value);
      });
    };
    // The arguments of a specialized struct decide first. A literal passed
    // along with it, or a call that is not resolved yet, then adapts to them.
    for (bool decisive : {true, false}) {
      if (!decisive && complete())
        break;
      for (size_t i = 1; i < call.children.size() && i <= params.size(); ++i) {
        auto &param = source.nodes[params[i - 1]];
        if (param.kind != "param" && param.kind != "mut-param")
          break;
        auto formal = param.children.front();
        auto actual = a.typeIds[call.children[i]];
        if (decisive && (!actual || !applies(source.nodes, formal)))
          continue;
        if (!actual)
          return {};
        bind(a, args, formal, actual);
      }
    }
    std::vector<Text> key{g.value};
    struct Argument {
      Text kind, value;
      Id syntax;
    };
    std::vector<Argument> wanted;
    for (auto id : g.children) {
      auto &p = source.nodes[id];
      if (p.kind == "function")
        break;
      bool size = p.kind == "size-param";
      if (size ? !args.sizes.contains(p.value) : !args.types.contains(p.value))
        return {};
      auto [value, syntax] =
          size ? std::pair{store(std::to_string(args.sizes.at(p.value))), Id(0)}
               : args.types.at(p.value);
      key.push_back(value);
      wanted.push_back({size ? "literal" : "type", value, syntax});
    }
    if (instances.contains(key))
      return instances.at(key);
    auto alias = store("alloy.infer." + std::string(g.value) + "." +
                       std::to_string(instances.size()));
    instances.emplace(key, alias);
    Node request{"insert", g.value, call.span, {}};
    wanted.push_back({"alias", alias, 0});
    for (auto &[kind, value, syntax] : wanted) {
      request.children.push_back(syntax ? syntax : source.nodes.size());
      if (!syntax)
        source.nodes.push_back({kind, value, call.span, {}});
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
  void learn(const Tree &tree, const std::map<Text, Instance> &instances) {
    for (auto &[name, instance] : instances) {
      auto [it, fresh] = known.try_emplace(name, instance);
      if (fresh)
        for (auto &arg : it->second.arguments)
          arg = import(tree.nodes, arg);
    }
  }
  // Gives each instance of a generic struct its Drop. The requests join the
  // source, like those of calls, so that later rounds keep their order.
  bool destroy(const std::map<Text, Instance> &instances,
               const std::map<Text, Id> &destructors, unsigned round) {
    bool changed = false;
    for (auto &[name, instance] : instances) {
      auto found = destructors.find(instance.generic);
      if (found == destructors.end() || !destroyed.insert(name).second)
        continue;
      auto impl = source.nodes[found->second];
      auto method = source.nodes[impl.children.at(1)];
      auto target = source.nodes[method.children.front()];
      if (round >= 32 || destroyed.size() > 1024) {
        diag.error(impl.span, "generic instance limit exceeded");
        throw Failed{};
      }
      auto add = [&](Node n) {
        source.nodes.push_back(std::move(n));
        return Id(source.nodes.size() - 1);
      };
      auto alias = store("alloy.destroy." + std::string(name));
      Node request{"insert", target.value, target.span, {}};
      request.module = impl.module;
      request.children = known.at(name).arguments;
      request.children.push_back(add({"alias", alias, target.span, {}}));
      target.value = alias;
      method.children = {add(target)};
      auto type = source.nodes[impl.children.front()];
      type.value = name;
      impl.children = {add(type), add(method)};
      auto wanted = add(std::move(request));
      auto made = add(std::move(impl));
      source.nodes[source.root].children.push_back(wanted);
      source.nodes[source.root].children.push_back(made);
      changed = true;
    }
    return changed;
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
void resolveAliases(Tree &tree) {
  if (tree.aliases.empty())
    return;
  for (auto &n : tree.nodes)
    if ((n.kind == "type" && n.children.empty()) || n.kind == "construct" ||
        n.kind == "record-pattern")
      if (auto it = tree.aliases.find(n.value); it != tree.aliases.end())
        n.value = it->second;
}
bool isBuiltin(Text name) {
  return name == "trunc" || name == "floor" || name == "ceil" ||
         name == "round" || name == "copy" || name == "leading_zeros";
}
void preferDeclared(Tree &tree) {
  // The functions of math.h, double to double, do what the builtins do. A
  // header that declares them must not change code in other modules.
  auto standard = [&](const Node &n) {
    auto real = [&](Id id, Text kind) {
      auto &part = tree.nodes[id];
      return part.kind == kind &&
             tree.nodes[part.children.front()].value == "f64";
    };
    return n.kind == "prototype" && n.children.size() == 2 &&
           real(n.children[0], "param") && real(n.children[1], "result");
  };
  std::set<Text> own;
  for (auto &n : tree.nodes)
    if ((n.kind == "function" || n.kind == "prototype" ||
         n.kind == "generic") &&
        isBuiltin(n.value) && !standard(n))
      own.insert(n.value);
  for (Id id = 0, end = tree.nodes.size(); id < end; ++id)
    if (tree.nodes[id].kind == "builtin" &&
        own.contains(tree.nodes[id].value)) {
      auto callee = tree.nodes[id];
      callee.kind = "name";
      callee.span = callee.value;
      callee.children.clear();
      auto &call = tree.nodes[id];
      call.kind = "call";
      call.value = {};
      call.children.insert(call.children.begin(), tree.nodes.size());
      tree.nodes.push_back(std::move(callee));
    }
}
Tree expand(Tree tree, Diagnostics &diag, Target target) {
  // Instances and implementations are found by the names of their types.
  for (auto &n : tree.nodes)
    if (n.kind == "type" && n.children.empty())
      n.value = sizedType(n.value, target);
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
      !hasFields(tree) && std::ranges::none_of(tree.nodes, [](auto &n) {
        return n.kind == "applied" || n.kind == "static-if";
      }))
    return tree;
  try {
    runGenerators(tree, diag, target);
    if (diag.errors)
      return {};
    // Rebuild the reachable tree so generator locals never enter later passes.
    Constants constants(tree, diag);
    Inference inference(tree, diag);
    for (unsigned round = 0;; ++round) {
      Expander expander(tree, diag);
      auto out = expander.run(tree.root);
      inference.learn(out, expander.specialized());
      if (inference.destroy(expander.specialized(), expander.dropped(), round))
        continue;
      if (hasFields(out))
        out = Expander(out, diag).fields(out.root);
      if (!inference.resolve(out, target, round)) {
        out.problems =
            checkTemplates(tree.nodes, tree.root, expander.unused(tree.root));
        out.whole = tree.whole;
        out.inputs = std::move(tree.inputs);
        out.consulted = std::move(tree.consulted);
        out.untracked = std::move(tree.untracked);
        out.aliases = std::move(tree.aliases);
        out.unavailable = std::move(tree.unavailable);
        out.macro = std::move(tree.macro);
        // Generated code can name a struct by its typedef too.
        resolveAliases(out);
        preferDeclared(out);
        return out;
      }
    }
  } catch (Failed &) {
    return {};
  }
}
} // namespace alloy
