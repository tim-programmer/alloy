#include "Names.h"
#include <llvm/Support/SaveAndRestore.h>

namespace alloy {
Id findMember(const std::vector<Node> &nodes, Id owner, Text name) {
  if (owner)
    for (auto id : nodes[owner].children) {
      auto kind = nodes[id].kind;
      if (nodes[id].value == name &&
          (kind == "field" || kind == "variant" || kind == "requirement" ||
           kind == "slot" || kind == "associated-decl"))
        return id;
    }
  return 0;
}

namespace {
class Resolver {
  const std::vector<Node> &nodes;
  const std::map<Text, Id> &known;
  Names &out;
  struct Local {
    Id declaration, type;
  };
  std::vector<std::map<Text, Local>> scopes;
  // The generic declaration that an #insert names.
  std::map<Text, Id> aliases;
  Id trait = 0;
  unsigned depth = 0;

  const Local *local(Text name) const {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
      if (auto found = it->find(name); found != it->end())
        return &found->second;
    return nullptr;
  }
  Id global(Text name) const {
    if (auto it = out.globals.find(name); it != out.globals.end())
      return it->second;
    if (auto it = known.find(name); it != known.end())
      return it->second;
    return 0;
  }
  Id find(Text name) const {
    auto found = local(name);
    return found ? found->declaration : global(name);
  }
  // The struct, enum, union or function that a name stands for.
  Id definition(Text name) const {
    auto alias = aliases.find(name);
    return global(alias == aliases.end() ? name : nodes[alias->second].value);
  }
  void refer(Text word, Id declaration) {
    if (declaration && nodes[declaration].value == word)
      out.targets.emplace(word.data(), declaration);
  }
  void declare(Id id, Id type = 0) {
    if (nodes[id].value != "_")
      scopes.back()[nodes[id].value] = {id, type};
  }
  Id strip(Id type) const {
    while (type && nodes[type].kind == "type" &&
           (nodes[type].value == "&" || nodes[type].value == "&mut"))
      type = nodes[type].children.front();
    return type;
  }
  // Follows type syntax, or a constructor, to what declares its members.
  Id owner(Id type) const {
    type = strip(type);
    if (!type)
      return 0;
    auto &n = nodes[type];
    if (dynamicRef(n.kind))
      return global(n.value);
    if (n.kind == "array" || n.kind == "elements" || n.kind == "repeat" ||
        (n.kind == "type" && n.value.starts_with("[]")))
      return type;
    if (n.kind == "construct-applied")
      return owner(n.children.front());
    if (n.kind != "type" && n.kind != "applied" && n.kind != "construct")
      return 0;
    auto id = definition(n.value);
    auto kind = id ? nodes[id].kind : Text{};
    return kind == "struct" || kind == "enum" || kind == "union" ? id : 0;
  }
  Id element(Id type) const {
    type = strip(type);
    if (type &&
        (nodes[type].kind == "array" ||
         (nodes[type].kind == "type" && nodes[type].value.starts_with("[]"))))
      return nodes[type].children.back();
    return 0;
  }
  // The payload of a variant. Returns the syntax of its type.
  Id payload(Id type, Text tag) const {
    type = strip(type);
    if (!type)
      return 0;
    auto &n = nodes[type];
    if (n.kind == "sum-type")
      return tag == "Some" || tag == "Ok" ? n.children.front()
             : tag == "Err"               ? n.children.back()
                                          : 0;
    auto variant = findMember(nodes, owner(type), tag);
    if (!variant || nodes[variant].kind != "variant" ||
        nodes[variant].children.empty())
      return 0;
    return nodes[variant].children.front();
  }
  Id result(Id function) const {
    if (function)
      for (auto id : nodes[function].children)
        if (nodes[id].kind == "result")
          return nodes[id].children.front();
    return 0;
  }
  // The syntax of the type an expression has, as far as it is written down.
  Id typeOf(Id id) {
    if (depth >= 256)
      return 0;
    llvm::SaveAndRestore guard(depth, depth + 1);
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "name") {
      if (auto found = local(n.value))
        return found->type;
      auto decl = global(n.value);
      auto kind = decl ? nodes[decl].kind : Text{};
      if (kind == "shared" || kind == "protected" ||
          ((kind == "constant" || kind == "binding" || kind == "mut") &&
           nodes[decl].children.size() == 2))
        return nodes[decl].children.front();
      return 0;
    }
    if (n.kind == "construct" || n.kind == "construct-applied" ||
        n.kind == "elements" || n.kind == "repeat")
      return id;
    if (n.kind == "member") {
      auto field = findMember(nodes, owner(typeOf(c[0])), n.value);
      return field && nodes[field].kind == "field"
                 ? nodes[field].children.front()
                 : 0;
    }
    if (n.kind == "index")
      return element(typeOf(c[0]));
    if (n.kind == "slice")
      return typeOf(c[0]);
    if (n.kind == "unary" && (n.value == "&" || n.value == "&mut" ||
                              n.value == "*" || n.value == "#unsafe"))
      return typeOf(c[0]);
    if (n.kind == "exchange")
      return typeOf(c[0]);
    if (n.kind == "await")
      return typeOf(c[0]);
    if (n.kind == "widen" || n.kind == "narrow")
      return c[0];
    if (n.kind == "propagate")
      return payload(typeOf(c[0]), "Some");
    if (n.kind == "call" && nodes[c[0]].kind == "name" &&
        !local(nodes[c[0]].value))
      return result(definition(nodes[c[0]].value));
    return 0;
  }
  void member(Id id) {
    auto &n = nodes[id];
    auto base = n.children.front();
    Id found = 0;
    if (nodes[base].kind == "name") {
      auto name = nodes[base].value;
      auto decl = find(name);
      auto kind = decl ? nodes[decl].kind : Text{};
      if (kind == "type-param" || kind == "enum" || kind == "union")
        found = decl;
      else if (!decl && name == "Self")
        found = trait;
    }
    if (!found)
      found = owner(typeOf(base));
    if (!found)
      return;
    out.owners[id] = found;
    if (nodes[found].kind != "type-param") {
      refer(n.value, findMember(nodes, found, n.value));
      return;
    }
    for (auto bound : nodes[found].children)
      refer(n.value, findMember(nodes, global(nodes[bound].value), n.value));
  }
  void pattern(Id id, Id type) {
    auto &n = nodes[id];
    if (n.kind == "pattern")
      return declare(id, type);
    if (n.kind == "array-pattern") {
      for (auto part : n.children)
        pattern(part, element(type));
      return;
    }
    auto record = global(n.value);
    refer(n.value, record);
    for (size_t i = 0; i < n.children.size(); ++i) {
      bool known = record && nodes[record].kind == "struct" &&
                   i < nodes[record].children.size();
      pattern(n.children[i],
              known ? nodes[nodes[record].children[i]].children.front()
                    : Id(0));
    }
  }
  void all(Id id) {
    for (auto child : nodes[id].children)
      visit(child);
  }
  void visit(Id id) {
    if (depth >= 1024)
      return;
    llvm::SaveAndRestore guard(depth, depth + 1);
    auto &n = nodes[id];
    auto &c = n.children;
    auto k = n.kind;
    if (k == "name" || k == "bound" || k == "origin" || k == "dyn" ||
        k == "&dyn" || k == "&mut dyn" || k == "project-field" ||
        k == "await-until" || k == "applied" || k == "insert" ||
        k == "construct" || (k == "type" && c.empty())) {
      refer(n.value, find(n.value));
      return all(id);
    }
    if (k == "member") {
      all(id);
      return member(id);
    }
    if (k == "associated") {
      auto base = nodes[c.front()].value;
      auto decl = find(base);
      visit(c.front());
      if (!decl && base == "Self")
        refer(n.value, findMember(nodes, trait, n.value));
      else if (decl && nodes[decl].kind == "type-param")
        for (auto bound : nodes[decl].children)
          refer(n.value,
                findMember(nodes, global(nodes[bound].value), n.value));
      return;
    }
    if (k == "query" && c.size() == 2) {
      visit(c[0]);
      return refer(nodes[c[1]].value,
                   findMember(nodes, owner(c[0]), nodes[c[1]].value));
    }
    if (k == "function" || k == "prototype" || k == "requirement" ||
        k == "meta" || k == "generic" || k == "block") {
      scopes.emplace_back();
      all(id);
      scopes.pop_back();
      return;
    }
    if (k == "param" || k == "mut-param") {
      all(id);
      return declare(id, c.front());
    }
    if (k == "type-param" || k == "size-param" || k == "meta-param") {
      all(id);
      return declare(id);
    }
    if (k == "trait") {
      llvm::SaveAndRestore inside(trait, id);
      return all(id);
    }
    if (k == "impl") {
      auto target = global(n.value);
      refer(n.value, target);
      for (auto part : c) {
        auto &p = nodes[part];
        if (p.kind == "method" || p.kind == "associated-def")
          refer(p.value, findMember(nodes, target, p.value));
        visit(part);
      }
      return;
    }
    if (k == "binding" || k == "mut" || k == "constant") {
      all(id);
      if (!scopes.empty())
        declare(id, c.size() == 2 ? c.front() : typeOf(c.front()));
      return;
    }
    if (k == "for" || k == "field-loop") {
      // In a generator and a #for the node itself declares the variable.
      bool item = c.size() == 3;
      auto source = c[c.size() - 2];
      visit(source);
      scopes.emplace_back();
      if (item)
        declare(c[0], nodes[source].kind == "slice" ? element(typeOf(source))
                                                    : Id(0));
      else
        declare(id);
      visit(c.back());
      scopes.pop_back();
      return;
    }
    if (k == "match") {
      visit(c[0]);
      auto type = typeOf(c[0]);
      for (size_t i = 1; i < c.size(); ++i) {
        auto &arm = nodes[c[i]];
        if (arm.kind == "arm")
          refer(arm.value, findMember(nodes, owner(type), arm.value));
        scopes.emplace_back();
        if (arm.children.size() == 2)
          pattern(arm.children.front(),
                  arm.kind == "arm" ? payload(type, arm.value) : type);
        visit(arm.children.back());
        scopes.pop_back();
      }
      return;
    }
    all(id);
  }
  void collect(Id parent) {
    for (auto id : nodes[parent].children) {
      auto &n = nodes[id];
      if (n.kind == "unsafe" || n.kind == "test" || n.kind == "interrupt" ||
          n.kind == "foreign")
        collect(id);
      else if (n.kind == "generic")
        out.globals.emplace(n.value, n.children.back());
      else if (n.kind == "insert") {
        out.globals.emplace(nodes[n.children.back()].value, n.children.back());
        aliases.emplace(nodes[n.children.back()].value, id);
      } else if (!n.value.empty() && n.kind != "impl" && n.kind != "import" &&
                 n.kind != "c-import" && n.kind != "executor")
        out.globals.emplace(n.value, id);
    }
  }

public:
  Resolver(const std::vector<Node> &nodes, const std::map<Text, Id> &known,
           Names &out)
      : nodes(nodes), known(known), out(out) {}
  void run(Id root) {
    collect(root);
    all(root);
  }
};
} // namespace

Names resolveNames(const std::vector<Node> &nodes, Id root,
                   const std::map<Text, Id> &known) {
  Names names;
  Resolver(nodes, known, names).run(root);
  return names;
}
} // namespace alloy
