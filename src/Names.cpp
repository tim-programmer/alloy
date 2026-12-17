#include "Names.h"
#include <algorithm>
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
  const std::map<Text, Id> &generated;
  Names &out;
  struct Local {
    Id declaration, type;
    // Declared in an #if that other builds may leave out.
    bool loose = false;
  };
  std::vector<std::map<Text, Local>> scopes;
  // The generic declaration that an #insert names.
  std::map<Text, Id> aliases;
  Id trait = 0;
  // Set to check the code. Parameters of generic structs can have the name of
  // an unrelated type, so types with such a name count as unknown.
  std::vector<Tree::Problem> *problems = nullptr;
  std::set<Text> parameters;
  void report(Text span, const llvm::Twine &message) {
    if (problems)
      problems->push_back({span, message.str()});
  }
  static std::string quoted(Text name) { return "'" + std::string(name) + "'"; }
  // Code that runs while compiling has functions of its own.
  bool generating = false;
  void known(Id id) {
    auto &n = nodes[id];
    if (find(n.value) || (trait && n.value == "Self"))
      return;
    if (!generating && n.value != "Self" && !primitive(n.value))
      out.uses.emplace(n.value.data(), 0);
    if (n.kind == "name")
      report(n.value, "unknown name " + quoted(n.value));
    else if (n.kind == "type" && !primitive(n.value))
      report(n.span, "unknown type " + quoted(n.value));
    else if (n.kind == "construct")
      report(n.span, "unknown struct type");
    else if (n.kind == "applied")
      report(n.span, "unknown generic struct");
  }
  static bool primitive(Text name) {
    constexpr Text names[] = {"i8",   "i16",    "i32",    "i64",  "u8",
                              "u16",  "u32",    "u64",    "f32",  "f64",
                              "int",  "usize",  "isize",  "uint", "bool",
                              "void", "c_long", "c_ulong"};
    return std::ranges::find(names, name) != std::end(names);
  }
  void count(Id id, size_t expected, size_t actual) {
    if (expected != actual)
      report(nodes[id].span, "expected " + std::to_string(expected) +
                                 (expected == 1 ? " argument" : " arguments") +
                                 ", found " + std::to_string(actual));
  }
  size_t arity(Id function) const {
    return std::ranges::count_if(nodes[function].children, [&](Id p) {
      return nodes[p].kind == "param" || nodes[p].kind == "mut-param";
    });
  }
  void call(Id id) {
    auto &c = nodes[id].children;
    auto &callee = nodes[c.front()];
    Id target = 0;
    if (callee.kind == "name" && !local(callee.value))
      target = definition(callee.value);
    else if (auto it = owners.find(c.front()); it != owners.end())
      target = it->second;
    if (!target)
      return;
    auto kind = nodes[target].kind;
    if (kind == "function" || kind == "prototype" || kind == "requirement")
      count(id, arity(target), c.size() - 1);
  }
  // The methods that members of a type parameter stand for.
  std::map<Id, Id> owners;
  void construct(Id id, Id record, size_t values) {
    if (record && nodes[record].kind == "struct" &&
        nodes[record].children.size() != values)
      report(nodes[id].span, "wrong number of struct fields");
  }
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
    if (auto it = generated.find(name); it != generated.end())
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
  // Declares the names of every branch, as the block around it takes it in.
  void branches(Id id) {
    auto &c = nodes[id].children;
    {
      llvm::SaveAndRestore inside(generating, true);
      visit(c[0]);
    }
    auto before = scopes.back(), after = before;
    std::map<Text, size_t> sure;
    for (size_t i = 1; i < c.size(); ++i) {
      scopes.back() = before;
      if (nodes[c[i]].kind == "static-if")
        visit(c[i]);
      else
        all(c[i]);
      for (auto &[name, local] : scopes.back()) {
        auto old = before.find(name);
        if (old != before.end() && old->second.declaration == local.declaration)
          continue;
        sure[name] += !local.loose;
        after[name] = local;
        after[name].loose = old == before.end() || old->second.loose;
      }
    }
    for (auto &[name, count] : sure)
      if (count == 2)
        after[name].loose = false;
    scopes.back() = std::move(after);
  }
  void clear(Text name) {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
      if (auto found = it->find(name);
          found != it->end() && !found->second.loose)
        return;
    if (local(name) && global(name))
      out.unclear.push_back(name);
  }
  void refer(Text word, Id declaration) {
    if (declaration)
      out.uses.emplace(word.data(), declaration);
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
    if (problems && parameters.contains(n.value))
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
    if (n.kind == "exchange" || (n.kind == "raw" && !c.empty()))
      return typeOf(c[0]);
    if (n.kind == "await" ||
        (n.kind == "builtin" && n.value != "leading_zeros"))
      return typeOf(c[0]);
    if (n.kind == "widen" || n.kind == "narrow" || n.kind == "wrap" ||
        n.kind == "raw-cast")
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
    // T.read(x) names the receiver, unlike object.read().
    bool fixed = found;
    if (!found)
      found = owner(typeOf(base));
    if (!found)
      return;
    out.owners[id] = found;
    auto kind = nodes[found].kind;
    Id item = 0;
    if (kind != "type-param")
      item = findMember(nodes, found, n.value);
    else
      for (auto bound : nodes[found].children)
        if (!item)
          item = findMember(nodes, global(nodes[bound].value), n.value);
    refer(n.value, item);
    if (item && fixed && (kind == "type-param" || kind == "trait"))
      owners[id] = item;
    if (item)
      return;
    if (kind == "struct")
      report(n.span, "unknown field " + quoted(n.value));
    else if (kind == "enum")
      report(n.span, "unknown enum member");
    else if (kind == "union")
      report(n.span, "unknown union variant");
    else if (kind == "type-param")
      report(n.span, "method not in trait bounds");
    else if (kind == "trait")
      report(n.span, "unknown trait method");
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
    llvm::SaveAndRestore inside(generating,
                                generating || k == "generator" || k == "meta");
    if (k == "name" || k == "bound" || k == "origin" || k == "dyn" ||
        k == "&dyn" || k == "&mut dyn" || k == "project-field" ||
        k == "await-until" || k == "applied" || k == "insert" ||
        k == "construct" || (k == "type" && c.empty())) {
      refer(n.value, find(n.value));
      clear(n.value);
      known(id);
      if (k == "construct")
        construct(id, global(n.value), c.size());
      return all(id);
    }
    if (k == "call") {
      all(id);
      return call(id);
    }
    if (k == "construct-applied") {
      all(id);
      return construct(id, global(nodes[c.front()].value), c.size() - 1);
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
    if (k == "static-if")
      return branches(id);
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
  Resolver(const std::vector<Node> &nodes, const std::map<Text, Id> &generated,
           Names &out)
      : nodes(nodes), generated(generated), out(out) {}
  void check(Id root, const std::vector<Id> &unused,
             std::vector<Tree::Problem> &found) {
    collect(root);
    problems = &found;
    for (auto &n : nodes)
      if (n.kind == "type-param" || n.kind == "size-param")
        parameters.insert(n.value);
    for (auto id : unused)
      visit(id);
  }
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
// Node zero means nothing found, so move the first one out of the way.
static std::vector<Node> shift(const std::vector<Node> &nodes) {
  std::vector<Node> shifted(1);
  shifted.insert(shifted.end(), nodes.begin(), nodes.end());
  for (auto &n : shifted)
    for (auto &child : n.children)
      ++child;
  return shifted;
}
bool leftOut(const Node &item) {
  return item.kind == "test" || item.kind == "interrupt";
}
std::map<Text, Id> declaredNames(const std::vector<Node> &nodes, Id root) {
  auto shifted = shift(nodes);
  std::map<Text, Id> out;
  std::set<Id> hidden;
  for (auto item : nodes[root].children)
    if (leftOut(nodes[item]))
      hidden.insert(nodes[item].children.begin(), nodes[item].children.end());
  for (auto &[name, id] : resolveNames(shifted, root + 1, {}).globals)
    if (!hidden.contains(id - 1))
      out.emplace(name, id - 1);
  return out;
}
void applyScope(std::vector<Node> &nodes, Id root, const Scope &scope,
                Diagnostics &diag) {
  // Every name from outside stands for this one node, as only `scope` knows
  // more about it.
  auto shifted = shift(nodes);
  std::map<Text, Id> known;
  for (auto &[name, meaning] : scope.names)
    known.emplace(name, shifted.size());
  shifted.push_back({"outside", {}, {}, {}});
  Names names = resolveNames(shifted, root + 1, known);
  for (auto word : names.unclear)
    diag.error(word, "'" + std::string(word) +
                         "' is a local here only if the build keeps the #if "
                         "branch that declares it, and the module has "
                         "another '" +
                         std::string(word) + "'. Rename one of them");
  std::set<Id> own;
  std::map<const char *, Id, std::less<>> declared;
  for (auto &[name, id] : names.globals) {
    // C code and other Alloy code have to agree on these names.
    if (nodes[id - 1].kind == "prototype")
      continue;
    own.insert(id);
    declared.emplace(nodes[id - 1].value.data(), id);
  }
  auto meaning = [&](Text word) -> std::optional<std::string> {
    if (auto it = declared.find(word.data()); it != declared.end())
      return scope.prefix + std::string(word);
    auto it = names.uses.find(word.data());
    if (it == names.uses.end())
      return {};
    if (own.contains(it->second))
      return scope.prefix + std::string(word);
    if (it->second == shifted.size() - 1)
      return scope.names.find(word)->second;
    if (auto dot = word.find('.'); !it->second && dot != Text::npos) {
      auto module = scope.open.find(word.substr(0, dot));
      if (module == scope.open.end())
        return {};
      return module->second + std::string(word.substr(dot + 1));
    }
    if (!it->second && scope.generated)
      return *scope.generated + std::string(word);
    return {};
  };
  std::set<Text> functions;
  for (auto id : own)
    if (auto kind = nodes[id - 1].kind; kind == "function" || kind == "generic")
      functions.insert(nodes[id - 1].value);
  for (Id id = 0, end = nodes.size(); id < end; ++id) {
    auto &n = nodes[id];
    n.elsewhere = scope.elsewhere;
    static constexpr Text declares[] = {
        "binding", "mut",       "constant", "param",   "mut-param", "pattern",
        "item",    "function",  "struct",   "union",   "enum",      "trait",
        "meta",    "prototype", "shared",   "event",   "protected", "register",
        "alias",   "field",     "variant",  "generic", "field-loop"};
    if (n.value.contains('.') && std::ranges::contains(declares, n.kind)) {
      diag.error(n.value, "cannot declare a name in an imported module");
      continue;
    }
    if (n.kind == "builtin" && !scope.prefix.empty() &&
        functions.contains(n.value)) {
      // The module has a function of this name, see preferDeclared.
      Node callee{"name", {}, n.value, {}};
      callee.value = diag.rename(n.value, scope.prefix + std::string(n.value));
      callee.elsewhere = n.elsewhere;
      callee.module = n.module;
      n.kind = "call";
      n.value = {};
      n.children.insert(n.children.begin(), nodes.size());
      nodes.push_back(std::move(callee));
      continue;
    }
    if (n.exported && scope.elsewhere) {
      n.symbol = n.value;
      // Building that object compares the constants with C.
      n.exported = n.kind == "function";
    }
    if (n.value.empty() || n.kind == "literal" || n.kind == "member")
      continue;
    if (auto name = meaning(n.value); name && *name != n.value)
      n.value = diag.rename(n.value, std::move(*name));
  }
}
std::map<Id, Id> declarationsOf(const std::vector<Node> &nodes, Id root) {
  std::map<Id, Id> found;
  auto shifted = shift(nodes);
  Names names = resolveNames(shifted, root + 1, {});
  for (Id id = 0; id < nodes.size(); ++id) {
    auto &n = nodes[id];
    if (n.children.empty() && (n.kind == "name" || n.kind == "type"))
      if (auto it = names.targets.find(n.value.data());
          it != names.targets.end())
        found.emplace(id, it->second - 1);
  }
  return found;
}
std::vector<Tree::Problem> checkTemplates(const std::vector<Node> &nodes,
                                          Id root, std::vector<Id> unused) {
  Names names;
  std::vector<Tree::Problem> found;
  if (unused.empty())
    return found;
  auto shifted = shift(nodes);
  for (auto &id : unused)
    ++id;
  Resolver(shifted, {}, names).check(root + 1, unused, found);
  return found;
}
} // namespace alloy
