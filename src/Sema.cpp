#include "Frontend.h"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <llvm/ADT/APFloat.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/SaveAndRestore.h>
#include <map>
#include <optional>
#include <set>
#include <string>

namespace alloy {
std::string displayType(const std::vector<Shape> &shapes, Id t) {
  std::string out;
  while (shapes[t].element) {
    auto s = shapes[t];
    if (s.soa)
      out += "#soa ";
    if (s.name == "[]<fixed>")
      out += "[" + std::to_string(s.length) + "]";
    else {
      out += s.name;
      if (s.name.ends_with("mut"))
        out += " ";
    }
    t = s.element;
  }
  out += shapes[t].name;
  if (dynamicRef(shapes[t].name))
    out += " " + std::string(shapes[t].trait);
  return out;
}
static std::optional<uint64_t> magnitude(Text s) {
  bool hex = s.starts_with("0x");
  if (hex)
    s.remove_prefix(2);
  uint64_t number;
  auto [end, ec] =
      std::from_chars(s.data(), s.data() + s.size(), number, hex ? 16 : 10);
  if (ec != std::errc{} || end != s.data() + s.size())
    return {};
  return number;
}
std::optional<uint64_t>
constantLength(const std::vector<Node> &nodes, Id id,
               llvm::function_ref<std::optional<uint64_t>(Id, unsigned)> name,
               unsigned depth) {
  auto &n = nodes[id];
  if (depth >= 256)
    return {};
  if (n.kind == "literal")
    return magnitude(n.value);
  if (n.kind == "name")
    return name(id, depth + 1);
  if (n.kind != "binary")
    return {};
  auto a = constantLength(nodes, n.children[0], name, depth + 1);
  auto b = constantLength(nodes, n.children[1], name, depth + 1);
  if (!a || !b)
    return {};
  uint64_t out = 0;
  auto op = n.value;
  bool bad = false;
  if (op == "+")
    out = llvm::SaturatingAdd(*a, *b, &bad);
  else if (op == "-") {
    bad = *a < *b;
    out = *a - *b;
  } else if (op == "*")
    out = llvm::SaturatingMultiply(*a, *b, &bad);
  else if ((op == "/" || op == "%") && *b)
    out = op == "/" ? *a / *b : *a % *b;
  else if (op == "<<" && *b < 64 && (*a << *b) >> *b == *a)
    out = *a << *b;
  else if (op == ">>" && *b < 64)
    out = *a >> *b;
  else if (op == "&")
    out = *a & *b;
  else if (op == "|")
    out = *a | *b;
  else if (op == "^")
    out = *a ^ *b;
  else
    bad = true;
  return bad ? std::nullopt : std::optional(out);
}
bool endless(const std::vector<Node> &nodes, Id loop) {
  auto &n = nodes[loop];
  auto &condition = nodes[n.children[0]];
  auto breaks = [&](auto &self, Id id) -> bool {
    auto kind = nodes[id].kind;
    return kind == "break" ||
           (kind != "while" && kind != "for" &&
            std::ranges::any_of(nodes[id].children,
                                [&](Id child) { return self(self, child); }));
  };
  return n.kind == "while" && condition.kind == "literal" &&
         condition.value == "true" && !breaks(breaks, n.children[1]);
}
namespace {
// Structural types share a stable index. Zero propagates prior errors.
using Type = size_t;
struct Value {
  Type type = 0;
  bool place = false;
  bool writable = false;
  bool constant = false;
  // A shared access path cannot grant write access through an inner &mut.
  bool shared = false;
};
struct Signature {
  std::vector<Type> params;
  Type result;
  bool unsafe;
};
using Scope = std::map<Text, Id>;

bool integer(Text n) {
  constexpr Text names[] = {"i8",  "i16", "i32", "i64",   "u8",
                            "u16", "u32", "u64", "isize", "usize"};
  return std::ranges::find(names, n) != std::end(names);
}
bool floating(Text n) { return n == "f32" || n == "f64"; }
bool numeric(Text n) { return integer(n) || floating(n); }
// Comparisons and logic, whose result is a bool whatever the operands are.
bool truth(Text op) {
  return op == "&&" || op == "||" || op == "==" || op == "!=" || op == "<" ||
         op == ">" || op == "<=" || op == ">=";
}
bool pointer(Text n) { return n == "*" || n == "*mut"; }
// Wrapping and saturating arithmetic, which never overflows.
bool wraps(Text op) {
  return op == "+%" || op == "-%" || op == "*%" || op == "+|" || op == "-|" ||
         op == "*|";
}
bool reference(Text n) { return n == "&" || n == "&mut"; }
bool builtin(Text n) {
  return numeric(n) || n == "int" || n == "uint" || n == "bool" ||
         n == "void" || n == "c_long" || n == "c_ulong";
}

class Checker {
  const std::vector<Node> &nodes;
  const std::map<std::string, std::string, std::less<>> &unavailable;
  Diagnostics &diag;
  std::vector<Shape> shapes{{"<error>"}};
  std::map<Shape, Type> ids;
  std::vector<Scope> scopes{1};
  std::vector<Value> values;
  std::map<Id, Signature> functions;
  std::map<Text, Scope> records;
  std::map<Text, std::map<Text, uint64_t>> variants;
  void enumeration(Id id) {
    auto &n = nodes[id];
    if (builtin(n.value))
      error(id, "cannot redefine primitive type");
    declare(scopes.front(), id);
    auto storage = nodes[n.children.front()].value;
    unsigned width = storage == "u8"    ? 8
                     : storage == "u16" ? 16
                     : storage == "u32" ? 32
                     : storage == "u64" ? 64
                                        : 0;
    if (!width) {
      error(id, "enum storage must be u8, u16, u32 or u64");
      return;
    }
    analysis.enumWidths[n.value] = width;
    auto &members = variants[n.value];
    std::set<uint64_t> used;
    auto max = UINT64_MAX >> (64 - width);
    std::optional<uint64_t> next = 0;
    for (size_t i = 1; i < n.children.size(); ++i) {
      auto item = n.children[i];
      auto &v = nodes[item];
      if (!v.children.empty())
        next = magnitude(nodes[v.children[0]].value);
      if (!next || *next > max) {
        error(item, "enum value out of range");
        return;
      }
      analysis.discriminants[item] = *next;
      if (!members.emplace(v.value, *next).second)
        error(item, "duplicate enum member");
      if (!used.insert(*next).second)
        error(item, "duplicate enum value");
      if (*next == max)
        next.reset();
      else
        ++*next;
    }
  }
  std::map<Id, uint64_t> lengths;
  // Initializers of module constants, which types can use before they are
  // declared, and their values as far as anything asked for them.
  std::map<Text, Id> moduleConstants;
  std::map<Text, std::optional<uint64_t>> moduleLengths;
  Type result = 0;
  Analysis &analysis;
  bool inTest = false;
  bool unsafe = false;
  bool critical = false;
  bool inAsync = false;
  // Set while checking the condition of await until.
  bool waiting = false;
  // The one call that may name an async function at this moment.
  std::optional<Id> started;
  // The slice that a loop takes of its source, only for messages.
  std::optional<Id> iterated;
  unsigned depth = 0;

  Type intern(Text name, Type element = 0, uint64_t length = 0,
              bool soa = false, Text trait = {}) {
    Shape shape{name, element, length, soa, trait};
    auto [it, added] = ids.emplace(shape, shapes.size());
    if (added)
      shapes.push_back(shape);
    return it->second;
  }
  std::string display(Type t) const { return displayType(shapes, t); }
  Value error(Id id, const std::string &msg) {
    auto &n = nodes[id];
    diag.error(n.kind == "name" ? n.value : n.span, msg);
    return {};
  }
  // An unknown name, or one that a C header declares in a way that Alloy
  // cannot import.
  Value unknown(Id id, Text what, Text name) {
    if (auto it = unavailable.find(name); it != unavailable.end())
      return error(id, it->second);
    return error(id, "unknown " + std::string(what) + " '" + std::string(name) +
                         "'");
  }
  void match(Id id, Type expected, Type actual) {
    if (expected && actual && expected != actual)
      error(id, "expected " + display(expected) + ", found " + display(actual));
  }
  // Where a value is stored or passed on, a writable pointer can stand in for
  // a read-only one.
  void convert(Id id, Type expected, Type actual) {
    auto &e = shapes[expected], &a = shapes[actual];
    if (expected && actual && e.name == "*" && a.name == "*mut" &&
        e.element == a.element)
      return;
    match(id, expected, actual);
  }
  void declare(Scope &scope, Id id) {
    Text key = nodes[id].value;
    auto [it, added] = scope.emplace(key, id);
    if (added)
      return;
    error(id, "duplicate declaration of '" + std::string(key) + "'");
    diag.previous(nodes[it->second].span);
  }
  std::optional<Id> lookup(Text key) const {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
      if (auto found = it->find(key); found != it->end())
        return found->second;
    return {};
  }
  // Constants themselves are evaluated with their own types later. With
  // `global`, only module constants count.
  std::optional<uint64_t> length(Id id, bool global = false,
                                 unsigned level = 0) {
    return constantLength(
        nodes, id,
        [&](Id name, unsigned level) -> std::optional<uint64_t> {
          auto text = nodes[name].value;
          if (auto decl = global ? std::nullopt : lookup(text)) {
            auto it = lengths.find(*decl);
            return it == lengths.end() ? std::nullopt
                                       : std::optional(it->second);
          }
          auto constant = moduleConstants.find(text);
          if (constant == moduleConstants.end())
            return {};
          // A constant that depends on itself has no value.
          auto [it, fresh] = moduleLengths.try_emplace(text);
          if (fresh)
            it->second = length(constant->second, true, level);
          return it->second;
        },
        level);
  }
  std::map<Text, Id> interfaces;
  bool objectSafe(Id id) {
    if (!interfaces.contains(nodes[id].value))
      return false;
    auto &slots = nodes[interfaces.at(nodes[id].value)].children;
    if (slots.empty())
      return false;
    for (auto slot : slots) {
      auto &parts = nodes[slot].children;
      if (parts.empty() || nodes[slot].unsafe)
        return false;
      for (size_t i = 0; i < parts.size(); ++i) {
        auto &p = nodes[parts[i]];
        if (p.kind != "param" && p.kind != "mut-param" && p.kind != "result")
          return false;
        auto &t = nodes[p.children.front()];
        if (t.kind != "type")
          return false;
        if (i == 0) {
          if (p.kind == "result" || !reference(t.value))
            return false;
          auto &receiver = nodes[t.children.front()];
          if (receiver.kind != "type" || receiver.value != "Self")
            return false;
        } else if (!builtin(t.value) || !t.children.empty())
          return false;
      }
    }
    return true;
  }
  Type objectType(Id id, Text kind) {
    if (!objectSafe(id))
      return error(id, "unknown or non-object-safe trait").type;
    return intern(kind, 0, 0, false, nodes[id].value);
  }
  // What C can pass and return without conversions. Enums are left out,
  // since C could pass any number.
  bool cValue(Type t) {
    auto name = shapes[t].name;
    return t && (numeric(name) || name == "bool" || pointer(name));
  }
  Type functionType(const std::vector<Type> &params, Type result) {
    std::string key = "(";
    for (size_t i = 0; i < params.size(); ++i)
      key += (i ? ", " : "") + display(params[i]);
    key += ")";
    if (shapes[result].name != "void")
      key += " -> " + display(result);
    auto [it, fresh] = analysis.signatures.try_emplace(std::move(key));
    if (fresh) {
      it->second = params;
      it->second.push_back(result);
    }
    return intern(it->first);
  }
  Type type(Id id, bool allowVoid = false) {
    auto &n = nodes[id];
    Text name = n.value;
    if (n.kind == "function-type") {
      std::vector<Type> params;
      Type result = intern("void");
      for (size_t i = 0; i < n.children.size(); ++i) {
        bool last = n.value == "->" && i + 1 == n.children.size();
        auto t = type(n.children[i], last);
        if (!t)
          return 0;
        if (!cValue(t) && (!last || shapes[t].name != "void"))
          return error(n.children[i], "a function pointer can only take and "
                                      "return numbers, bool and raw pointers")
              .type;
        (last ? result : params.emplace_back()) = t;
      }
      return functionType(params, result);
    }
    if (dynamicRef(n.kind))
      return objectType(id, n.kind);
    if (n.kind == "applied")
      return error(id, "reflection runs before generic structs are expanded")
          .type;
    if (n.kind == "sum-type") {
      bool option = name == "Option";
      Type success = type(n.children[0]);
      Type failure = option ? 0 : type(n.children[1]);
      if (!success || (!option && !failure))
        return 0;
      auto key = std::string(name) + "(" + display(success);
      if (!option)
        key += ", " + display(failure);
      key += ")";
      auto [it, fresh] = analysis.applied.try_emplace(std::move(key), id);
      Text canonical = it->first;
      if (fresh) {
        auto &cases = analysis.sums[canonical];
        // An array of .None is all zeros, so static storage for it costs no
        // flash.
        cases[option ? "Some" : "Ok"] = {option, success};
        cases[option ? "None" : "Err"] = {!option, failure};
      }
      return intern(canonical);
    }
    if (n.children.empty()) {
      if (name == "int")
        name = "i32";
      if (name == "uint")
        name = "u32";
      name = sizedType(name, analysis.target);
      if (name == "void" && !allowVoid)
        return error(id, "void is not a value type").type;
      if (!builtin(name) && !records.contains(name) &&
          !variants.contains(name) && !analysis.sums.contains(name))
        return unknown(id, "type", name).type;
      return intern(name);
    }
    Type element = type(n.children.back(), pointer(name));
    if (!element)
      return 0;
    if (n.kind == "array") {
      auto count = length(n.children.front());
      if (!count)
        return error(id, "array length requires a constant integer expression "
                         "without calls or negative values")
            .type;
      if (analysis.pointerBits() == 32 && *count > UINT32_MAX)
        return error(id, "array length exceeds target usize").type;
      if (!name.empty() && !records.contains(shapes[element].name))
        return error(id, "array layout requires struct elements").type;
      return intern("[]<fixed>", element, *count, name == "#soa");
    }
    return intern(name, element);
  }
  // Remove records with known-size fields first. Indirect fields (pointers,
  // references and slices) do not require computing the pointee layout.
  void checkLayouts() {
    auto location = [&](Text t) {
      auto it = analysis.applied.find(t);
      return it == analysis.applied.end() ? t : nodes[it->second].span;
    };
    std::map<Text, size_t> pending;
    std::map<Text, std::vector<Text>> dependents;
    std::vector<Text> ready;
    std::map<Text, std::vector<Type>> layouts;
    for (auto &[name, fields] : records) {
      auto &items = layouts[name];
      for (auto &[key, field] : fields)
        items.push_back(values[field].type);
    }
    for (auto &[name, cases] : analysis.sums) {
      auto &items = layouts[name];
      for (auto &[key, v] : cases)
        if (v.payload)
          items.push_back(v.payload);
    }
    std::set<Text> borrowed;
    for (auto &[name, fields] : layouts) {
      auto &count = pending[name];
      for (auto field : fields) {
        auto shape = shapes[field];
        while (shape.name == "[]<fixed>")
          shape = shapes[shape.element];
        if (dynamicRef(shape.name) || reference(shape.name) ||
            shape.name == "[]" || shape.name == "[]mut")
          borrowed.insert(name);
        if (layouts.contains(shape.name)) {
          ++count;
          dependents[shape.name].push_back(name);
        }
      }
      if (!count)
        ready.push_back(name);
    }
    while (!ready.empty()) {
      auto name = ready.back();
      ready.pop_back();
      if (borrowed.contains(name) && analysis.sums.contains(name))
        diag.error(location(name), "union payload cannot contain a borrow");
      for (Text dependent : dependents[name]) {
        if (borrowed.contains(name))
          borrowed.insert(dependent);
        if (analysis.owning.contains(name))
          analysis.owning.insert(dependent);
        if (!--pending[dependent])
          ready.push_back(dependent);
      }
    }
    for (auto &[name, count] : pending)
      if (count)
        diag.error(location(name),
                   "struct has infinite size due to recursive fields");
  }

  Signature readSignature(Id id, bool restricted) {
    auto &n = nodes[id];
    Signature sig{{}, intern("void"), restricted};
    Scope params;
    for (Id child : n.children) {
      auto &p = nodes[child];
      if (p.kind == "block")
        break;
      if (p.kind == "result") {
        sig.result = type(p.children[0], true);
        break;
      }
      if (nodes[child].value != "_")
        declare(params, child);
      Type t = type(p.children[0]);
      values[child] = {t, true, p.kind == "mut-param"};
      sig.params.push_back(t);
    }
    if (n.kind == "prototype") {
      auto dyn = [&](Type t) { return dynamicRef(shapes[t].name); };
      if (dyn(sig.result) || std::ranges::any_of(sig.params, dyn))
        error(id, "trait objects cannot cross the C ABI");
    }
    values[id].type = sig.result;
    analysis.types[id] = shapes[sig.result].name;
    return sig;
  }
  void signature(Id id, bool restricted) {
    declare(scopes.front(), id);
    functions.emplace(id, readSignature(id, restricted));
  }
  // An Alloy definition of a function that a C header declares. C code calls it
  // as the header says, so the two have to agree.
  void prototypeCheck(Id id) {
    auto &n = nodes[id];
    auto expected = readSignature(n.children.front(), true);
    auto decl = scopes.front().find(n.value);
    if (decl == scopes.front().end() || !functions.contains(decl->second))
      return;
    auto &fn = nodes[decl->second];
    auto &sig = functions.at(decl->second);
    std::string name(n.value);
    auto errors = diag.errors;
    if (!fn.exported)
      diag.error(fn.value,
                 name + " needs #export, since a C header declares it");
    else if (fn.async)
      diag.error(fn.value, name + " cannot be async, since a C header declares "
                                  "it");
    else if (sig.params.size() != expected.params.size())
      diag.error(fn.value, name + " takes " +
                               std::to_string(sig.params.size()) +
                               " parameters, but its C prototype " +
                               std::to_string(expected.params.size()));
    else {
      for (size_t i = 0; i < sig.params.size(); ++i)
        if (sig.params[i] != expected.params[i])
          error(fn.children[i], "parameter " + std::to_string(i + 1) + " of " +
                                    name + " is " + display(sig.params[i]) +
                                    ", but in its C prototype " +
                                    display(expected.params[i]));
      if (sig.result != expected.result)
        diag.error(fn.value, name + " returns " + display(sig.result) +
                                 ", but its C prototype " +
                                 display(expected.result));
    }
    if (diag.errors != errors)
      diag.note(n.span.data(), "the C prototype comes from this import");
  }
  std::set<Id> dropFunctions;
  void destructor(Id id) {
    auto &n = nodes[id];
    auto name = nodes[n.children.front()].value;
    if (!analysis.records.contains(name) ||
        nodes[analysis.records.at(name)].module != n.module) {
      error(id, "Drop requires a struct defined in this module");
      return;
    }
    // The name can be one that an instance of a generic struct made up.
    auto binding = nodes[n.children.at(1)].children.front();
    auto target = lookup(nodes[binding].value);
    if (!target || !functions.contains(*target) ||
        functions.at(*target).unsafe || analysis.interrupts.contains(*target) ||
        nodes[*target].async ||
        std::ranges::binary_search(analysis.tests, *target)) {
      diag.error(nodes[binding].span, "Drop requires a safe Alloy function");
      return;
    }
    auto &sig = functions.at(*target);
    if (sig.params.size() != 1 ||
        sig.params.front() != intern("&mut", intern(name)) ||
        sig.result != intern("void")) {
      diag.error(nodes[binding].span, "expected drop function (&mut " +
                                          std::string(name) +
                                          ") returning void");
      return;
    }
    analysis.destructors[name] = *target;
    analysis.owning.insert(name);
    dropFunctions.insert(*target);
  }
  void implementation(Id id) {
    auto &parts = nodes[id].children;
    auto concrete = type(parts.front());
    for (size_t i = 1; i < parts.size(); ++i) {
      auto check = parts[i];
      if (nodes[check].kind == "associated-def") {
        type(nodes[check].children.front());
        continue;
      }
      auto target = lookup(nodes[check].value);
      bool unsafe = nodes[check].unsafe;
      if (!target || !functions.contains(*target) ||
          functions.at(*target).unsafe != unsafe ||
          nodes[*target].kind != "function" ||
          analysis.interrupts.contains(*target) || nodes[*target].async ||
          std::ranges::binary_search(analysis.tests, *target)) {
        error(check, unsafe ? "trait method requires an #unsafe Alloy function"
                            : "trait method requires a safe Alloy function");
        continue;
      }
      if (dropFunctions.contains(*target))
        error(check, "drop functions cannot implement other traits");
      auto expected = readSignature(check, false);
      auto &actual = functions.at(*target);
      if (expected.params != actual.params || expected.result != actual.result)
        error(check, "trait method signature mismatch for '" +
                         std::string(nodes[check].value) + "'");
      analysis.declarations[check] = *target;
      if (interfaces.contains(nodes[id].value))
        analysis.vtables[{nodes[id].value, shapes[concrete].name}].push_back(
            *target);
    }
  }

  unsigned bits(Text name) const {
    return name.ends_with("size") ? analysis.pointerBits()
           : name.ends_with("8")  ? 8
           : name.ends_with("16") ? 16
           : name.ends_with("32") ? 32
                                  : 64;
  }
  Value literal(Id id, Type hint, bool negative = false) {
    Text s = nodes[id].value;
    Text want = shapes[hint].name;
    Type t;
    if (s == "null") {
      if (!pointer(want))
        return error(id, "null requires a raw pointer type");
      t = hint;
    } else if (s == "true" || s == "false")
      t = intern("bool");
    else if (s.front() == '"')
      t = intern("[]", intern("u8"));
    else if (!s.starts_with("0x") && s.find_first_of(".eEf") != Text::npos) {
      bool single = s.ends_with('f') || want == "f32";
      t = intern(single ? "f32" : "f64");
      // LLVM misreads tens of thousands of digits. No value needs this many.
      if (s.size() > 2000)
        return error(id, "float literal has more than 2000 characters");
      if (s.ends_with('f'))
        s.remove_suffix(1);
      llvm::APFloat value(single ? llvm::APFloat::IEEEsingle()
                                 : llvm::APFloat::IEEEdouble());
      auto status = llvm::cantFail(value.convertFromString(
          llvm::StringRef(s), llvm::APFloat::rmNearestTiesToEven));
      // A value that rounds to zero is as wrong as one that becomes infinity.
      if (value.isInfinity() ||
          (value.isZero() && status != llvm::APFloat::opOK))
        return error(id, "float literal out of range for " +
                             std::string(single ? "f32" : "f64"));
    } else {
      Text target = integer(want) ? want : "i32";
      auto number = magnitude(s);
      unsigned size = bits(target);
      bool sign = target.front() == 'i';
      uint64_t max = UINT64_MAX >> (64 - size + sign);
      if (!number || *number > max + (negative && sign))
        return error(id,
                     "integer literal out of range for " + std::string(target));
      t = intern(target);
    }
    return {t, false, false, true};
  }
  std::set<unsigned> vectors;
  void interrupt(Id id) {
    auto &n = nodes[id];
    auto fn = n.children.front();
    signature(fn, false);
    auto slot = magnitude(n.value);
    if (analysis.target == Target::RV32IM)
      error(id, "interrupt vectors require Cortex-M");
    // ARMv6-M has at most 32 external interrupts.
    uint64_t last = analysis.target == Target::CortexM0 ? 47 : 255;
    if (!slot || *slot < 15 || *slot > last)
      error(id, "expected Cortex-M vector 15 through " + std::to_string(last));
    else if (!vectors.insert(*slot).second)
      error(id, "duplicate interrupt vector");
    else {
      analysis.interrupts[fn] = *slot;
      if (n.urgent)
        analysis.urgent.insert(fn);
    }
    if (!functions.at(fn).params.empty() || analysis.types[fn] != "void" ||
        nodes[fn].value == "main")
      error(
          fn,
          "interrupt requires a zero-argument void handler distinct from main");
  }
  void sharedWord(Id id) {
    declare(scopes.front(), id);
    auto &c = nodes[id].children;
    auto init = magnitude(nodes[c.back()].value);
    if (analysis.target == Target::RV32IM)
      error(id, "RV32IM lacks atomic word operations");
    if (shapes[type(c.front())].name != "u32" || !init || *init > UINT32_MAX)
      error(id, "shared word requires a u32 literal");
    else
      analysis.shared[id] = *init;
  }
  Value atomic(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (c.size() != (n.value == "atomic_load" ? 1u : 2u))
      return error(id, "wrong atomic argument count");
    auto decl = lookup(nodes[c.front()].value);
    if (nodes[c.front()].kind != "name" || !decl ||
        !analysis.shared.contains(*decl))
      return error(id, "expected a shared word");
    analysis.declarations[c[0]] = *decl;
    auto t = intern("u32");
    if (c.size() == 2)
      match(c[1], t, expr(c[1], t).type);
    return {n.value == "atomic_store" ? intern("void") : t};
  }
  // Why a file cannot copy values of a type. Empty if it can.
  std::string uncopyable(Type t, unsigned module) const {
    auto &s = shapes[t];
    if (borrows(t))
      return "a borrow";
    if (s.name == "[]<fixed>")
      return uncopyable(s.element, module);
    if (analysis.destructors.contains(s.name))
      return "'" + std::string(s.name) + "', which has a destructor";
    std::string why;
    if (auto it = records.find(s.name); it != records.end()) {
      // A copy of a token would prove what its module never said.
      auto &def = nodes[analysis.records.at(s.name)];
      if (def.opaque && def.module != module)
        return "'" + std::string(s.name) +
               "', which is opaque outside its module";
      for (auto &field : it->second)
        if (why.empty())
          why = uncopyable(values[field.second].type, module);
    } else if (auto it = analysis.sums.find(s.name); it != analysis.sums.end())
      for (auto &v : it->second)
        if (why.empty() && v.second.payload)
          why = uncopyable(v.second.payload, module);
    return why;
  }
  bool borrows(Type t) const {
    auto &s = shapes[t];
    if (reference(s.name) || dynamicRef(s.name) || s.name == "[]" ||
        s.name == "[]mut")
      return true;
    if (s.name == "[]<fixed>")
      return borrows(s.element);
    if (auto it = records.find(s.name); it != records.end())
      return std::ranges::any_of(it->second, [&](auto &field) {
        return borrows(values[field.second].type);
      });
    if (auto it = analysis.sums.find(s.name); it != analysis.sums.end())
      return std::ranges::any_of(it->second, [&](auto &v) {
        return v.second.payload && borrows(v.second.payload);
      });
    return false;
  }
  void protectedState(Id id) {
    auto &c = nodes[id].children;
    auto t = type(c.front());
    match(c.back(), t, expr(c.back(), t).type);
    declare(scopes.front(), id);
    values[id] = {t, true, true};
    guarded.push_back(id);
  }
  // PRIMASK on Cortex-M, and a model of it on the host.
  Value interruptOp(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    auto boolean = intern("bool"), word = intern("u32");
    size_t count = n.value == "interrupts_masked"    ? 0
                   : n.value == "simulate_interrupt" ? 2
                                                     : 1;
    if (c.size() != count)
      return error(id, "wrong interrupt argument count");
    if (analysis.target == Target::RV32IM)
      error(id, "interrupt masking requires Cortex-M");
    if (!count)
      return {boolean};
    if (!inTest)
      error(id, "interrupt simulation is only available inside #test "
                "functions");
    if (n.value == "simulate_mask") {
      match(c[0], boolean, expr(c[0], boolean).type);
      return {intern("void")};
    }
    auto handler = lookup(nodes[c[0]].value);
    if (nodes[c[0]].kind != "name" || !handler ||
        !analysis.interrupts.contains(*handler))
      return error(c[0], "expected an #interrupt handler");
    analysis.declarations[c[0]] = *handler;
    if (count == 1)
      return {boolean};
    match(c[1], word, expr(c[1], word).type);
    return {intern("void")};
  }
  std::vector<Id> guarded, exchanged, copied;
  Type optionOf(Id id, Type value) {
    auto key = "Option(" + display(value) + ")";
    auto [it, fresh] = analysis.applied.try_emplace(std::move(key), id);
    if (fresh) {
      auto &cases = analysis.sums[it->first];
      cases["Some"] = {1, value};
      cases["None"] = {0, 0};
    }
    return intern(it->first);
  }
  void asyncFunction(Id id) {
    if (analysis.target == Target::RV32IM)
      error(id, "async functions require atomic word operations");
    if (nodes[id].value == "main")
      error(id, "main cannot be async");
    auto name = shapes[functions.at(id).result].name;
    if (reference(name) || dynamicRef(name) || name == "[]" || name == "[]mut")
      error(id, "async function cannot return a borrow");
  }
  Value await(Id id) {
    auto &n = nodes[id];
    if (!inAsync)
      return error(id, "await requires an #async function");
    if (critical)
      error(id, "cannot suspend inside a critical section");
    if (waiting)
      error(id, "cannot suspend inside the condition of await until");
    if (n.kind == "await-yield")
      return {intern("void")};
    if (n.kind == "await-until") {
      auto event = lookup(n.value);
      if (!event || !analysis.events.contains(*event))
        return error(id, "await until requires an #event");
      analysis.declarations[id] = *event;
      auto boolean = intern("bool");
      llvm::SaveAndRestore guard(waiting, true);
      match(n.children[0], boolean, expr(n.children[0], boolean).type);
      return {intern("void")};
    }
    auto call = n.children.front();
    auto result = startCall(call);
    auto target = analysis.declarations[nodes[call].children.front()];
    if (analysis.pointerCalls.contains(call) ||
        (target && !nodes[target].async))
      return error(call, "await requires an async function");
    return result;
  }
  Value startCall(Id call) {
    llvm::SaveAndRestore guard(started, std::optional<Id>(call));
    return expr(call);
  }
  Value taskOp(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    auto word = intern("u32"), boolean = intern("bool");
    auto op = n.value;
    if (c.size() != (op == "task_poll" || op == "task_ready" ? 0u : 1u))
      return error(id, "wrong task argument count");
    if (analysis.target == Target::RV32IM)
      error(id, "tasks require atomic word operations");
    if (op == "event_signal") {
      auto event = lookup(nodes[c[0]].value);
      if (nodes[c[0]].kind != "name" || !event ||
          !analysis.events.contains(*event))
        return error(c[0], "expected an #event");
      analysis.declarations[c[0]] = *event;
      return {intern("void")};
    }
    if (!analysis.capacity)
      return error(id, "tasks need an #executor declaration");
    if (op == "task_poll") {
      if (critical)
        error(id, "cannot run tasks inside a critical section");
      return {boolean};
    }
    if (op == "task_ready")
      return {boolean};
    if (op != "task_spawn") {
      match(c[0], word, expr(c[0], word).type);
      return {boolean};
    }
    if (nodes[c[0]].kind != "call")
      return error(c[0], "task_spawn requires a call of an async function");
    auto result = startCall(c[0]);
    auto target = analysis.declarations[nodes[c[0]].children.front()];
    if (!target && !analysis.pointerCalls.contains(c[0]))
      return {};
    if (!target || !nodes[target].async)
      return error(c[0], "task_spawn requires a call of an async function");
    if (shapes[result.type].name != "void")
      error(c[0], "a spawned task cannot return a value");
    spawns.push_back(c[0]);
    analysis.spawned.insert(target);
    return {optionOf(id, word)};
  }
  std::vector<Id> spawns;
  void deviceRegister(Id id) {
    auto &c = nodes[id].children;
    declare(scopes.front(), id);
    auto access = nodes[c[0]].value;
    if (access != "ro" && access != "wo" && access != "rw")
      error(c[0], "expected ro, wo or rw");
    auto address = magnitude(nodes[c[1]].value);
    auto t = type(c[2]);
    auto width = shapes[t].name;
    unsigned bytes = width == "u8"    ? 1
                     : width == "u16" ? 2
                     : width == "u32" ? 4
                                      : 0;
    if (!bytes) {
      error(c[2], "register requires u8, u16 or u32");
      return;
    }
    if (!address || !*address || *address > UINT32_MAX || *address % bytes) {
      error(c[1], "expected a nonzero aligned 32-bit register address");
      return;
    }
    values[id].type = t;
    analysis.registers[id] = {*address, access};
  }
  Value hardware(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    bool store = n.value == "reg_store";
    if (c.size() != (store ? 2u : 1u))
      return error(id, "wrong register argument count");
    auto decl = lookup(nodes[c.front()].value);
    if (nodes[c.front()].kind != "name" || !decl ||
        !analysis.registers.contains(*decl))
      return error(id, "expected a register name");
    if (!unsafe)
      error(id, "register access requires #unsafe");
    auto mode = analysis.registers.at(*decl).access;
    if (store && mode == "ro")
      error(id, "cannot write a read-only register");
    if (!store && mode == "wo")
      error(id, "cannot read a write-only register");
    analysis.declarations[c[0]] = *decl;
    auto t = values[*decl].type;
    if (!store)
      return {t};
    match(c[1], t, expr(c[1], t).type);
    return {intern("void")};
  }
  // A receiver that was checked to find out what its member means.
  std::optional<std::pair<Id, Value>> receiver;
  Value memberCall(Id id) {
    auto &args = nodes[id].children;
    auto &member = nodes[args[0]];
    auto base = expr(member.children[0]);
    if (!base.type)
      return {};
    auto obj = shapes[base.type];
    if (!dynamicRef(obj.name)) {
      receiver.emplace(member.children[0], base);
      return pointerCall(id);
    }
    unsigned index = 0;
    for (auto slot : nodes[interfaces.at(obj.trait)].children) {
      auto &method = nodes[slot];
      if (method.value != member.value) {
        ++index;
        continue;
      }
      auto &params = method.children;
      if (nodes[nodes[params[0]].children[0]].value == "&mut" &&
          obj.name == "&dyn")
        return error(id, "method requires a mutable trait object");
      analysis.dynamicCalls[id] = index;
      analysis.declarations[args[0]] = slot;
      bool result = nodes[params.back()].kind == "result";
      if (args.size() != params.size() - result)
        return error(id, "wrong number of method arguments");
      for (size_t i = 1; i < args.size(); ++i) {
        auto param = type(nodes[params[i]].children[0]);
        convert(args[i], param, expr(args[i], param).type);
      }
      return {result ? type(nodes[params.back()].children[0], true)
                     : intern("void")};
    }
    return error(id, "unknown trait object method");
  }
  // Moves a new value into a place and returns the one it held. Neither is
  // dropped, so values can leave storage that must stay initialized.
  Value exchange(Id id) {
    auto &c = nodes[id].children;
    auto place = shapes[expr(c[0]).type];
    if (place.name.empty() || place.name == "<error>")
      return {};
    if (place.name != "&mut")
      return error(c[0], "#exchange requires an exclusive reference");
    match(c[1], place.element, expr(c[1], place.element).type);
    exchanged.push_back(id);
    return {place.element};
  }
  // Gives memory another type. Data and code stay apart, as calls through a
  // function pointer are expected to reach only functions of its type.
  Value rawCast(Id id) {
    auto &c = nodes[id].children;
    auto dst = type(c[0]);
    auto src = expr(c[1]).type;
    if (!dst || !src)
      return {};
    auto to = shapes[dst], from = shapes[src];
    if (!unsafe)
      error(id, "cast requires #unsafe");
    if (!pointer(to.name) || (!pointer(from.name) && !reference(from.name)))
      return error(id, "cast makes a raw pointer from a raw pointer or a "
                       "reference");
    if (analysis.signatures.contains(shapes[to.element].name) ||
        analysis.signatures.contains(shapes[from.element].name))
      return error(id, "cast cannot convert function pointers");
    if (to.name == "*mut" && !from.name.ends_with("mut"))
      return error(id, "cast cannot make read-only memory writable");
    return {dst};
  }
  // Moves a value into or out of memory that has no owner.
  Value raw(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    bool store = n.value == "store";
    if (!unsafe)
      error(id, std::string(n.value) + " requires #unsafe");
    if (c.size() != (store ? 2 : 1))
      return error(id, std::string(n.value) +
                           (store ? " takes a pointer and a value"
                                  : " takes a pointer"));
    auto from = expr(c[0]).type;
    if (!from)
      return {};
    auto place = shapes[from];
    if (!pointer(place.name) && !reference(place.name))
      return error(c[0], "expected pointer or reference");
    auto held = shapes[place.element].name;
    if (held == "void" || analysis.signatures.contains(held))
      return error(c[0], std::string(n.value) + " requires a pointer to data");
    exchanged.push_back(c[0]);
    // Another shared reference would still see the value after it moved.
    if (!store && place.name == "&" &&
        (held == "[]<fixed>" || analysis.records.contains(held) ||
         analysis.sums.contains(held)))
      return error(c[0], "load moves this value out, which requires an "
                         "exclusive reference or a raw pointer");
    if (!store)
      return {place.element};
    if (!place.name.ends_with("mut"))
      return error(c[0], "store requires writable memory");
    convert(c[1], place.element, expr(c[1], place.element).type);
    return {intern("void")};
  }
  void arguments(Id id, const Signature &sig) {
    auto &args = nodes[id].children;
    if (sig.params.size() != args.size() - 1)
      error(id, "expected " + std::to_string(sig.params.size()) +
                    (sig.params.size() == 1 ? " argument, found "
                                            : " arguments, found ") +
                    std::to_string(args.size() - 1));
    for (size_t i = 1; i < args.size(); ++i) {
      Type param = i <= sig.params.size() ? sig.params[i - 1] : 0;
      auto actual = expr(args[i], param).type;
      // Only a call to an unsafe function, such as one in C, can erase a
      // borrow to a raw pointer. Its caller vouches for what the callee does.
      auto p = shapes[param], v = shapes[actual];
      if (pointer(p.name) && reference(v.name) &&
          (p.element == v.element || shapes[p.element].name == "void") &&
          (p.name == "*" || v.name == "&mut")) {
        if (!sig.unsafe)
          error(args[i], "a reference becomes a raw pointer only in a call to "
                         "an unsafe function");
        continue;
      }
      convert(args[i], param, actual);
    }
  }
  // Calls what C code stored or passed. Nothing is known about the function
  // beyond its type, so only the caller can vouch for it.
  Value pointerCall(Id id) {
    auto callee = nodes[id].children[0];
    auto t = shapes[expr(callee).type];
    receiver.reset();
    if (t.name.empty() || t.name == "<error>")
      return {};
    auto found = pointer(t.name)
                     ? analysis.signatures.find(shapes[t.element].name)
                     : analysis.signatures.end();
    if (found == analysis.signatures.end())
      return error(callee, "value is not callable");
    if (!unsafe)
      error(callee, "call requires #unsafe");
    analysis.pointerCalls.insert(id);
    Signature sig;
    sig.params.assign(found->second.begin(), found->second.end() - 1);
    sig.result = found->second.back();
    sig.unsafe = true;
    arguments(id, sig);
    return {sig.result};
  }
  Value call(Id id) {
    auto &args = nodes[id].children;
    auto &callee = nodes[args[0]];
    if (callee.kind == "member")
      return memberCall(id);
    if (callee.kind != "name" && callee.kind != "trait-target")
      return pointerCall(id);
    // Trait mappings are module declarations. A same-named local in the
    // generic body must not change the selected function.
    std::optional<Id> decl;
    if (callee.kind == "trait-target") {
      auto &globals = scopes.front();
      if (globals.contains(callee.value))
        decl = globals.at(callee.value);
    } else
      decl = lookup(callee.value);
    if (!decl && diag.silent)
      for (size_t i = 1; i < args.size(); ++i)
        expr(args[i]);
    if (!decl)
      return unknown(args[0], "function", callee.value);
    if (!functions.contains(*decl))
      return pointerCall(id);
    analysis.declarations[args[0]] = *decl;
    if (dropFunctions.contains(*decl))
      return error(id, "drop functions are called automatically");
    if (std::ranges::binary_search(analysis.tests, *decl))
      return error(args[0], "test functions cannot be called directly");
    if (analysis.interrupts.contains(*decl))
      return error(id, "cannot call an interrupt handler");
    if (nodes[*decl].async && started != id)
      return error(id, "async function must be awaited or passed to "
                       "task_spawn");
    auto &sig = functions.at(*decl);
    if (sig.unsafe && !unsafe)
      error(args[0], "call requires #unsafe");
    arguments(id, sig);
    return {sig.result};
  }
  // The part of an integer that an expression selects, if any.
  bool part(Id id) const {
    while (nodes[id].kind == "unary" && nodes[id].value == "#unsafe")
      id = nodes[id].children[0];
    return analysis.parts.contains(id);
  }
  void writable(Id id, Value v) {
    if (!v.type)
      return;
    if (!v.place)
      error(id, "expected an assignable location");
    else if (!v.writable)
      error(id, "cannot modify an immutable location");
  }
  // The operand of the innermost & or &mut being checked.
  Id borrowed = 0;
  Value unary(Id id, Type hint) {
    auto &n = nodes[id];
    Id arg = n.children[0];
    Text op = n.value;
    if (op == "#run")
      return {expr(arg, hint).type, false, false, true};
    if (op == "#unsafe") {
      llvm::SaveAndRestore guard(unsafe, true);
      auto value = expr(arg, hint);
      if (analysis.soaRows.contains(arg))
        analysis.soaRows[id] = analysis.soaRows.at(arg);
      return value;
    }
    if ((op == "&" || op == "&mut") && nodes[arg].kind == "name")
      if (auto decl = lookup(nodes[arg].value);
          decl && functions.contains(*decl))
        return address(id, arg, *decl);
    if (op == "&" || op == "&mut")
      borrowed = arg;
    Value v = op == "-" && nodes[arg].kind == "literal"
                  ? literal(arg, hint, true)
                  : expr(arg, op == "-" || op == "-%" || op == "~" ? hint : 0);
    analysis.typeIds[arg] = v.type;
    analysis.types[arg] = shapes[v.type].name;
    if (!v.type)
      return {};
    auto s = shapes[v.type];
    if (s.name == "dyn") {
      if (op == "&mut")
        writable(arg, v);
      analysis.reborrows.insert(id);
      return {intern(op == "&" ? "&dyn" : "&mut dyn", 0, 0, false, s.trait)};
    }
    if (op == "&" || op == "&mut") {
      if (part(arg))
        return error(arg, "cannot borrow part of an integer, which has no "
                          "address");
      if (analysis.soaRows.contains(arg))
        return error(
            arg, "cannot borrow a whole #soa row; borrow an individual field");
      if (op == "&mut")
        writable(arg, v);
      else if (!v.place)
        error(arg, "expected an addressable location");
      return {intern(op, v.type)};
    }
    if (op == "*") {
      if (dynamicRef(s.name)) {
        if (borrowed != id)
          return error(id, "a trait object can only be borrowed again, as in "
                           "&mut *object");
        return {intern("dyn", 0, 0, false, s.trait), true,
                s.name == "&mut dyn" && !v.shared};
      }
      if (!pointer(s.name) && !reference(s.name))
        return error(id, "expected pointer or reference");
      if (analysis.signatures.contains(shapes[s.element].name))
        return error(id, "cannot dereference a function pointer");
      if (pointer(s.name) && !unsafe)
        error(id, "raw pointer dereference requires #unsafe");
      if (shapes[s.element].name == "void")
        return error(id, "cannot dereference void pointer");
      bool shared = reference(s.name) && (v.shared || s.name == "&");
      return {s.element, true, s.name.ends_with("mut") && !shared, false,
              shared};
    }
    if (op == "~" || op == "-%") {
      if (!integer(s.name))
        return error(id, "expected integer operand");
      return {v.type, false, false, v.constant};
    }
    if (op == "!")
      match(arg, intern("bool"), v.type);
    else if (!numeric(s.name) || s.name.starts_with('u'))
      return error(id, "expected signed number");
    return {v.type, false, false, v.constant};
  }
  // The address of a function, for C code to call.
  Value address(Id id, Id name, Id decl) {
    analysis.declarations[name] = decl;
    auto &n = nodes[decl];
    auto &sig = functions.at(decl);
    if (nodes[id].value != "&")
      return error(id, "the address of a function is taken with &");
    if (std::ranges::binary_search(analysis.tests, decl))
      return error(name, "test functions cannot be called directly");
    if (analysis.interrupts.contains(decl))
      return error(id, "cannot call an interrupt handler");
    if (dropFunctions.contains(decl))
      return error(id, "drop functions are called automatically");
    if (n.async)
      return error(id, "an async function needs an executor, not C");
    if (n.value == "main")
      return error(id, "main cannot be called");
    if (sig.unsafe && !unsafe)
      error(name, "the address of an unsafe function requires #unsafe");
    if (!std::ranges::all_of(sig.params, [&](Type t) { return cValue(t); }) ||
        (shapes[sig.result].name != "void" && !cValue(sig.result)))
      return error(id, "C can only call a function that takes and returns "
                       "numbers, bool and raw pointers");
    analysis.addresses[id] = decl;
    // A constant can hold it, as the linker fills it in.
    return {intern("*", functionType(sig.params, sig.result)), false, false,
            true};
  }
  // Literals and arithmetic on them alone adopt an expected type.
  bool adaptable(Id id, unsigned nesting = 0) const {
    auto &n = nodes[id];
    if (nesting >= 256)
      return false;
    if (n.kind == "unary")
      return (n.value == "-" || n.value == "-%" || n.value == "~") &&
             adaptable(n.children[0], nesting + 1);
    if (n.kind == "binary")
      return !truth(n.value) && adaptable(n.children[0], nesting + 1) &&
             adaptable(n.children[1], nesting + 1);
    return n.kind == "literal";
  }
  Value binary(Id id, Type hint) {
    auto &n = nodes[id];
    Text op = n.value;
    bool logic = op == "&&" || op == "||";
    bool equality = op == "==" || op == "!=";
    bool compare = truth(op) && !logic;
    Id a = n.children[0], b = n.children[1];
    // Check the typed operand first so that 1 + byte and byte + 1 agree.
    if ((adaptable(a) && !adaptable(b)) ||
        (nodes[a].kind == "literal" &&
         (nodes[b].kind != "literal" || nodes[a].value == "null")))
      std::swap(a, b);
    auto left = expr(a, compare ? 0 : hint);
    auto right = expr(b, left.type);
    if (!left.type || !right.type)
      return {};
    match(b, left.type, right.type);
    Text t = shapes[left.type].name;
    if (logic)
      match(a, intern("bool"), left.type);
    else if ((!numeric(t) && !(equality && (t == "bool" || pointer(t) ||
                                            variants.contains(t)))) ||
             ((op == "%" || op == "&" || op == "|" || op == "^" || op == "<<" ||
               op == ">>" || op == "<<<" || op == ">>>" || wraps(op)) &&
              !integer(t)))
      return error(id, "invalid operands for '" + std::string(op) + "'");
    return {compare || logic ? intern("bool") : left.type, false, false,
            left.constant && right.constant};
  }
  // Only code written in the defining file may build an opaque struct or
  // name its fields. Generic copies keep the module of their template.
  bool hidden(Id id, Text record) {
    auto it = analysis.records.find(record);
    if (it == analysis.records.end())
      return false;
    auto &def = nodes[it->second];
    if (!def.opaque || def.module == nodes[id].module)
      return false;
    error(id, "'" + std::string(record) + "' is opaque outside its module");
    return true;
  }
  // `data[lo..hi]` views memory from C. Only the code knows how long it is.
  Value pointerSlice(Id id, const Shape &pointee) {
    auto &n = nodes[id];
    if (!unsafe)
      error(id, "slicing a raw pointer requires #unsafe");
    if (nodes[n.children[2]].kind == "omitted")
      return error(id, "slicing a raw pointer requires an end");
    auto element = shapes[pointee.element].name;
    if (element == "void")
      return error(id, "cannot slice a pointer to void");
    if (analysis.signatures.contains(element))
      return error(id, "cannot slice a function pointer");
    if (n.value == "[]mut" && pointee.name != "*mut")
      return error(id, "mutable slice requires a writable pointer");
    std::optional<uint64_t> bounds[2];
    for (size_t i = 1; i <= 2; ++i) {
      auto bound = n.children[i];
      if (nodes[bound].kind == "omitted") {
        bounds[0] = 0;
        continue;
      }
      if (nodes[bound].kind == "unary" && nodes[bound].value == "-" &&
          length(nodes[bound].children.front()).value_or(0) > 0)
        error(bound, "negative slice bound");
      bounds[i - 1] = length(bound);
      auto t = expr(bound).type;
      if (t && !integer(shapes[t].name))
        error(bound, "expected integer slice bound");
    }
    if (bounds[0] && bounds[1] && *bounds[0] > *bounds[1])
      error(id, "slice range ends before it starts");
    return {intern(n.value, pointee.element)};
  }
  static bool partName(Text name) {
    return name == "u8" || name == "u16" || name == "u32" || name == "bit" ||
           name == "bits";
  }
  // Members like x.u8 that an index or range is about to select from, and
  // those found to belong to an integer.
  std::set<Id> selected, views;
  // `x.u8[i]`, `x.bit[i]` and `x.bits[lo..hi]`, where x is an integer.
  Value integerPart(Id id, const Value &base) {
    auto &n = nodes[id];
    Text name = nodes[n.children[0]].value;
    if (iterated == id)
      return error(id, "cannot iterate over parts of an integer, use an index "
                       "range");
    unsigned width = bits(shapes[base.type].name);
    // Parts of a part can be read, but not stored.
    bool place = base.place && !part(nodes[n.children[0]].children[0]);
    for (size_t i = 1; i < n.children.size(); ++i) {
      auto bound = n.children[i];
      if (nodes[bound].kind == "omitted")
        continue;
      if (nodes[bound].kind == "unary" && nodes[bound].value == "-" &&
          length(nodes[bound].children.front()).value_or(0) > 0)
        return error(bound, "negative index");
    }
    if (n.kind == "slice") {
      if (name != "bits")
        return error(id, "only bits takes a range, as in x.bits[4..12]");
      if (n.value != "[]")
        return error(id, "cannot borrow part of an integer, which has no "
                         "address");
      uint64_t ends[] = {0, width};
      for (size_t i = 0; i < 2; ++i) {
        auto bound = n.children[i + 1];
        if (nodes[bound].kind == "omitted")
          continue;
        auto t = expr(bound).type;
        if (!t)
          return {};
        if (!integer(shapes[t].name))
          return error(bound, "expected integer bit position");
        auto known = length(bound);
        if (!known)
          return error(bound, "bit ranges require constant bounds");
        if (*known > width)
          return error(bound, "bit range out of bounds");
        ends[i] = *known;
      }
      if (ends[0] >= ends[1])
        return error(id, "bit range is empty or reversed");
      analysis.parts[id] = {unsigned(ends[1] - ends[0]), unsigned(ends[0])};
      return {base.type, place, base.writable, base.constant, base.shared};
    }
    if (name == "bits")
      return error(id, "bits requires a range, use bit[n] for a single bit");
    unsigned size = name == "bit" ? 1 : bits(name);
    if (size >= width)
      return error(id, "'" + std::string(name) + "' is not narrower than " +
                           std::string(shapes[base.type].name));
    auto index = expr(n.children[1]);
    if (!index.type)
      return {};
    if (!integer(shapes[index.type].name))
      return error(n.children[1], "expected integer index");
    if (auto known = length(n.children[1]); known && *known >= width / size)
      return error(n.children[1], "integer part index out of bounds");
    analysis.parts[id] = {size};
    return {intern(name == "bit" ? "bool" : name), place, base.writable,
            base.constant && index.constant, base.shared};
  }
  Value access(Id id) {
    auto &n = nodes[id];
    auto &baseNode = nodes[n.children[0]];
    if (n.kind == "member" && n.children.size() == 1 &&
        baseNode.kind == "name" && variants.contains(baseNode.value)) {
      auto symbol = lookup(baseNode.value);
      if (symbol && nodes[*symbol].kind == "enum") {
        auto &members = variants.at(baseNode.value);
        if (!members.contains(n.value))
          return error(id, "unknown enum member");
        analysis.computed[id] = members.at(n.value);
        return {intern(baseNode.value), false, false, true};
      }
    }
    if ((n.kind == "index" || n.kind == "slice") && baseNode.kind == "member" &&
        baseNode.children.size() == 1 && partName(baseNode.value))
      selected.insert(n.children[0]);
    Value base = receiver && receiver->first == n.children[0]
                     ? receiver->second
                     : expr(n.children[0]);
    receiver.reset();
    if (!base.type)
      return {};
    if (views.contains(n.children[0]))
      return integerPart(id, base);
    auto shape = shapes[base.type];
    if (n.kind == "slice" && pointer(shape.name))
      return pointerSlice(id, shape);
    if (reference(shape.name)) {
      bool shared = base.shared || shape.name == "&";
      base = {shape.element, true, !shared, false, shared};
      shape = shapes[base.type];
    }
    if (n.children.size() == 2 && nodes[n.children[1]].kind == "field-owner" &&
        nodes[n.children[1]].value != shape.name)
      return error(id, "reflected field belongs to a different struct");
    bool array = shape.name == "[]<fixed>";
    bool slice = shape.name == "[]" || shape.name == "[]mut";
    if (n.kind == "member" && n.value == "len" && (array || slice))
      return {intern("usize")};
    if (n.kind == "slice") {
      if (!array && !slice)
        return error(id, "expected array or slice");
      if (shape.soa)
        return error(id,
                     iterated == id
                         ? "cannot borrow #soa rows, which have no address, "
                           "use an index range"
                         : "cannot slice non-contiguous #soa rows");
      if (!base.place && array)
        return error(id, iterated == id ? "cannot borrow a temporary"
                                        : "cannot slice a temporary array");
      if (n.value == "[]mut" &&
          (array ? !base.writable : shape.name != "[]mut" || base.shared))
        return error(id, iterated == id
                             ? "exclusive iteration requires writable storage"
                             : "mutable slice requires writable storage");
      // What is known of the range. The rest is checked at run time.
      std::optional<uint64_t> first = 0, last;
      if (array)
        last = shape.length;
      for (size_t i = 1; i <= 2; ++i) {
        auto bound = n.children[i];
        if (nodes[bound].kind == "omitted")
          continue;
        if (nodes[bound].kind == "unary" && nodes[bound].value == "-" &&
            length(nodes[bound].children.front()).value_or(0) > 0)
          error(bound, "negative slice bound");
        auto known = length(bound);
        if (known && array && *known > shape.length)
          error(bound, "slice range out of bounds");
        (i == 1 ? first : last) = known;
        auto t = expr(bound).type;
        if (t && !integer(shapes[t].name))
          error(bound, "expected integer slice bound");
      }
      if (first && last && *first > *last && (!array || *first <= shape.length))
        error(id, "slice range ends before it starts");
      return {intern(n.value, shape.element)};
    }
    if (n.kind == "index") {
      auto index = expr(n.children[1]);
      if (index.type && !integer(shapes[index.type].name))
        error(n.children[1], "expected integer index");
      auto &indexNode = nodes[n.children[1]];
      if (indexNode.kind == "unary" && indexNode.value == "-" &&
          length(indexNode.children.front()).value_or(0) > 0)
        error(n.children[1], "negative index");
      if (shape.name == "[]<fixed>") {
        if (shape.soa)
          analysis.soaRows[id] = id;
        auto offset = length(n.children[1]);
        if (offset && *offset >= shape.length)
          error(n.children[1], "array index out of bounds");
        return {shape.element, base.place, base.writable, false, base.shared};
      }
      if (shape.name == "[]" || shape.name == "[]mut") {
        bool shared = base.shared || shape.name == "[]";
        return {shape.element, true, !shared, false, shared};
      }
      return error(id, "expected array or slice");
    }
    if (integer(shape.name) && partName(n.value)) {
      if (shape.name.starts_with('i'))
        return error(id, "only unsigned integers have parts, found " +
                             std::string(shape.name));
      if (!selected.contains(id))
        return error(id, "'" + std::string(n.value) + "' requires " +
                             (n.value == "bits"
                                  ? "a range, as in x.bits[4..12]"
                                  : "an index, as in x." +
                                        std::string(n.value) + "[0]"));
      views.insert(id);
      return base;
    }
    if (hidden(id, shape.name))
      return {};
    auto record = records.find(shape.name);
    if (record == records.end() || !record->second.contains(n.value))
      return error(id, "unknown field '" + std::string(n.value) + "'");
    return {values[record->second.at(n.value)].type, base.place, base.writable,
            false, base.shared};
  }
  Value expr(Id id, Type hint = 0) {
    Value v = expression(id, hint);
    analysis.typeIds[id] = v.type;
    analysis.types[id] = shapes[v.type].name;
    if (v.constant)
      analysis.constants.insert(id);
    return v;
  }
  // Whether an array can repeat the value, as its parts are constants.
  bool fixed(Id id) const {
    return analysis.constants.contains(id) ||
           (nodes[id].kind == "elements" &&
            std::ranges::all_of(nodes[id].children,
                                [&](Id item) { return fixed(item); }));
  }
  Value constructor(Id id, Type hint, Text tag, Id arg) {
    auto t = shapes[hint].name;
    if (variants.contains(t) && variants.at(t).contains(tag) && !arg) {
      analysis.computed[id] = variants.at(t).at(tag);
      return {hint, false, false, true};
    }
    // Keep the expected type of a wrong variant, so that editors can list the
    // right ones.
    if (!analysis.sums.contains(t)) {
      error(id, "variant requires a union or enum context");
      return {variants.contains(t) ? hint : 0};
    }
    auto &cases = analysis.sums.at(t);
    if (!cases.contains(tag)) {
      error(id, "unknown union variant");
      return {hint};
    }
    auto variant = cases.at(tag);
    if (bool(arg) != bool(variant.payload))
      return error(id, "wrong union payload count");
    if (arg)
      match(arg, variant.payload, expr(arg, variant.payload).type);
    analysis.cases[id] = variant;
    return {hint};
  }
  Value expression(Id id, Type hint) {
    if (depth >= 256)
      return error(id, "expression nesting limit exceeded");
    llvm::SaveAndRestore guard(depth, depth + 1);
    auto &n = nodes[id];
    if (n.kind == "widen" || n.kind == "narrow" || n.kind == "wrap") {
      bool narrow = n.kind == "narrow";
      auto dst = type(n.children[0]);
      auto src = expr(n.children[1]);
      if (!dst || !src.type)
        return {};
      auto to = shapes[dst].name, from = shapes[src.type].name;
      std::string op(n.kind);
      bool sign = from.front() == 'i';
      if (op == "wrap")
        return integer(to) && integer(from)
                   ? Value{dst, false, false, src.constant}
                   : error(id, "wrap requires integers");
      if (!narrow && floating(to) && numeric(from)) {
        unsigned exact = to == "f32" ? 24 : 53;
        if (floating(from) ? bits(from) > bits(to) : bits(from) - sign > exact)
          return error(id, "widen requires a type that represents every " +
                               std::string(from) + " exactly");
        return {dst, false, false, src.constant};
      }
      if (narrow && integer(to) && floating(from))
        return {dst, false, false, src.constant};
      if (!integer(to) || !integer(from))
        return error(id, op + " requires integers");
      // The size of these depends on the target, and the code should not.
      auto written = nodes[n.children[0]].span;
      bool sized = to.ends_with("size") || from.ends_with("size") ||
                   written == "c_long" || written == "c_ulong";
      if (narrow && !sized && bits(to) > bits(from))
        return error(id, "narrow requires a type without widening");
      if (!narrow && sign && to.front() == 'u')
        return error(id, "widen cannot keep negative values in an unsigned "
                         "integer, use narrow");
      if (!narrow && bits(to) < bits(from) + (to.front() != from.front()))
        return error(id, "widen requires a type without narrowing");
      return {dst, false, false, src.constant};
    }
    if (n.kind == "builtin") {
      std::string name(n.value);
      // Only functions come before the builtin, so do not pick one silently.
      if (auto decl = lookup(n.value);
          decl && pointer(shapes[values[*decl].type].name) &&
          analysis.signatures.contains(
              shapes[shapes[values[*decl].type].element].name))
        return error(id, "to call the function pointer write (" + name +
                             ")(...), as " + name + "(x) " +
                             (name == "copy"            ? "copies a value"
                              : name == "leading_zeros" ? "counts zero bits"
                                                        : "rounds a float"));
      if (n.children.size() != 1)
        return error(id, name + " takes one argument");
      if (name == "copy") {
        auto v = expr(n.children[0], hint);
        if (!v.type)
          return {};
        if (shapes[v.type].name == "void")
          return error(id, "copy requires a value");
        if (analysis.soaRows.contains(n.children[0]))
          return error(id, "copy cannot take a whole #soa row");
        copied.push_back(id);
        return {v.type, false, false, v.constant};
      }
      if (name == "leading_zeros") {
        auto v = expr(n.children[0], intern("u32"));
        auto t = shapes[v.type].name;
        if (v.type && t != "u32" && t != "u64" && t != "usize")
          return error(id, "leading_zeros requires u32, u64 or usize");
        return {intern("u32"), false, false, v.constant};
      }
      auto v = expr(n.children[0], hint);
      if (v.type && !floating(shapes[v.type].name))
        return error(id, name + " requires f32 or f64");
      return {v.type, false, false, v.constant};
    }
    if (n.kind == "propagate") {
      auto operand = shapes[expr(n.children.front()).type].name;
      auto output = shapes[result].name;
      if (!analysis.applied.contains(operand))
        return error(id, "? requires a Result or Option operand");
      auto &cases = analysis.sums.at(operand);
      bool option = cases.contains("Some");
      if (!analysis.applied.contains(output) ||
          analysis.sums.at(output).contains("Some") != option)
        return error(id, option ? "? requires an Option return type"
                                : "? requires a Result return type");
      auto failure = option ? 0 : cases.at("Err").payload;
      if (!option && analysis.sums.at(output).at("Err").payload != failure)
        return error(id, "? requires matching error types");
      analysis.propagatedErrors[id] = failure;
      return {cases.at(option ? "Some" : "Ok").payload};
    }
    if (n.kind == "case")
      return constructor(id, hint, n.value,
                         n.children.empty() ? 0 : n.children.back());
    if (n.kind == "call" || n.kind == "member") {
      auto &member = n.kind == "member" ? n : nodes[n.children[0]];
      if (member.kind == "member" && member.children.size() == 1) {
        auto &base = nodes[member.children[0]];
        if (base.kind == "name" && analysis.sums.contains(base.value) &&
            lookup(base.value) && nodes[*lookup(base.value)].kind == "union") {
          if (n.kind == "call" && n.children.size() != 2)
            return error(id, "wrong union payload count");
          return constructor(id, intern(base.value), member.value,
                             n.kind == "call" ? n.children.back() : 0);
        }
      }
    }
    if (n.kind == "literal")
      return literal(id, hint);
    if (n.kind == "name") {
      auto decl = lookup(n.value);
      if (!decl)
        return unknown(id, "name", n.value);
      if (nodes[*decl].kind == "shared")
        return error(id, "shared words require atomic access");
      if (nodes[*decl].kind == "register")
        return error(id, "use reg_load or reg_store for a register");
      if (nodes[*decl].kind == "event")
        return error(id, "use event_signal or await until for an event");
      if (nodes[*decl].kind == "protected" && !critical)
        error(id, "protected state requires a critical section");
      if (functions.contains(*decl) || nodes[*decl].kind == "struct" ||
          nodes[*decl].kind == "enum" || nodes[*decl].kind == "union")
        return error(id, "expected a value");
      if (nodes[*decl].kind == "mut" && scopes.front().contains(n.value) &&
          scopes.front().at(n.value) == *decl && !unsafe)
        error(id, "mutable global access requires #unsafe");
      analysis.declarations[id] = *decl;
      auto v = values[*decl];
      // An earlier binding never changes, so others can start with its value.
      if (storage && nodes[*decl].kind == "binding")
        v.constant = true;
      return v;
    }
    if (n.kind == "atomic")
      return atomic(id);
    if (n.kind == "hardware")
      return hardware(id);
    if (n.kind == "interrupt-op")
      return interruptOp(id);
    if (n.kind == "task-op")
      return taskOp(id);
    if (n.kind.starts_with("await"))
      return await(id);
    if (n.kind == "volatile") {
      if (!unsafe)
        error(id, "volatile access requires #unsafe");
      bool store = n.value == "volatile_store";
      if (n.children.size() != (store ? 2 : 1))
        return error(id, "wrong volatile argument count");
      auto arg = expr(n.children[0]);
      auto addr = shapes[arg.type];
      if (!pointer(addr.name) && !reference(addr.name))
        return error(id, "expected pointer or reference");
      if (!integer(shapes[addr.element].name))
        return error(id, "volatile access requires integer storage");
      if (!store)
        return {addr.element};
      if (!addr.name.ends_with("mut"))
        return error(id, "volatile store requires writable storage");
      match(n.children[1], addr.element,
            expr(n.children[1], addr.element).type);
      return {intern("void")};
    }
    if (n.kind == "metadata") {
      auto ty = type(n.children.front());
      auto name = shapes[ty].name;
      if (!analysis.records.contains(name) ||
          !nodes[analysis.records.at(name)].reflected)
        return error(id, "runtime reflection requires a #reflect struct");
      analysis.typeIds[n.children.front()] = ty;
      auto idx = expr(n.children[1], intern("usize"));
      if (!integer(shapes[idx.type].name))
        return error(id, "expected integer field index");
      return {n.value == "field_offset" ? intern("usize")
                                        : intern("[]", intern("u8"))};
    }
    if (n.kind == "query") {
      Id arg = n.children[0];
      auto ty = type(arg);
      analysis.typeIds[arg] = ty;
      auto name = shapes[ty].name;
      if (n.value == "offset_of" || n.value == "field_count") {
        if (!records.contains(name))
          return error(id, "expected a struct type");
        if (n.value == "offset_of" &&
            !records.at(name).contains(nodes[n.children[1]].value))
          return error(n.children[1], "unknown field");
      }
      return {intern("usize"), false, false, true};
    }
    if (n.kind == "construct") {
      if (!analysis.records.contains(n.value)) {
        if (unavailable.contains(n.value))
          return unknown(id, "struct type", n.value);
        return error(id, "unknown struct type");
      }
      if (hidden(id, n.value))
        return {};
      auto &fields = nodes[analysis.records.at(n.value)].children;
      if (fields.size() != n.children.size())
        return error(id, "wrong number of struct fields");
      for (size_t i = 0; i < fields.size(); ++i) {
        auto t = values[fields[i]].type;
        convert(n.children[i], t, expr(n.children[i], t).type);
      }
      return {intern(n.value)};
    }
    if (n.kind == "repeat") {
      auto elem =
          expr(n.children[0],
               shapes[hint].name == "[]<fixed>" ? shapes[hint].element : 0);
      auto variant = analysis.cases.find(n.children[0]);
      bool empty = variant != analysis.cases.end()
                       ? !variant->second.payload
                       : repeatsVariant(nodes, analysis, n.children[0]);
      uint64_t each = 1;
      auto leaf = elem.type;
      for (; shapes[leaf].name == "[]<fixed>"; leaf = shapes[leaf].element)
        each *= shapes[leaf].length;
      auto t = shapes[leaf].name;
      if (!elem.type)
        return {};
      if (!n.value.empty() ||
          !(empty || (fixed(n.children[0]) &&
                      (numeric(t) || t == "bool" || variants.contains(t)))))
        return error(id, "array repetition needs a constant number, boolean or "
                         "enum, an array of these, or a variant without "
                         "payload");
      auto count = length(n.children[1]);
      if (!count || *count > 65536)
        return error(id, "expected a constant array count up to 65536");
      if (*count && each > 65536 / *count)
        return error(id, "array repetition is limited to 65536 values in all");
      return {intern("[]<fixed>", elem.type, *count), false, false, !empty};
    }
    if (n.kind == "elements") {
      Type element =
          shapes[hint].name == "[]<fixed>" ? shapes[hint].element : 0;
      for (auto item : n.children) {
        auto t = expr(item, element).type;
        if (!element)
          element = t;
        match(item, element, t);
      }
      if (!element || shapes[element].name == "void")
        return error(id, "array needs a non-void element type");
      if (!n.value.empty() && !records.contains(shapes[element].name))
        return error(id, "array layout requires struct elements");
      bool soa = n.value.empty() ? shapes[hint].soa : n.value == "#soa";
      return {intern("[]<fixed>", element, n.children.size(), soa)};
    }
    if (n.kind == "dyn") {
      auto input = shapes[expr(n.children[0]).type];
      if (!reference(input.name))
        return error(id, "dyn requires a borrowed value");
      auto t = objectType(id, input.name == "&" ? "&dyn" : "&mut dyn");
      if (!t)
        return {};
      Analysis::Table key{n.value, shapes[input.element].name};
      if (!analysis.vtables.contains(key))
        return error(id, "type does not implement requested trait");
      analysis.objects[id] = key;
      return {t};
    }
    if (n.kind == "trait-target")
      return error(id, "trait method must be called");
    if (n.kind == "call")
      return call(id);
    if (n.kind == "exchange")
      return exchange(id);
    if (n.kind == "raw-cast")
      return rawCast(id);
    if (n.kind == "raw")
      return raw(id);
    if (n.kind == "unary")
      return unary(id, hint);
    if (n.kind == "binary")
      return binary(id, hint);
    return access(id);
  }
  // In the initializer of a binding or variable at module scope.
  bool storage = false;
  void binding(Id id) {
    auto &n = nodes[id];
    llvm::SaveAndRestore initial(storage,
                                 scopes.size() == 1 && n.kind != "constant");
    Id init = n.children.back();
    Type expected = n.children.size() == 2 ? type(n.children[0]) : 0;
    Value v = expr(init, expected);
    convert(init, expected, v.type);
    if (shapes[v.type].name == "void")
      error(init, "cannot bind a void value");
    bool constant = n.kind == "constant";
    if (constant && v.type && !v.constant)
      error(init, "expected constant initializer");
    // Nothing can refer to `_`, so that a scope can discard several values.
    if (n.value != "_" || scopes.size() == 1)
      declare(scopes.back(), id);
    values[id] = {expected ? expected : v.type, true, n.kind == "mut", constant,
                  v.shared};
    if (constant && integer(shapes[v.type].name))
      if (auto count = length(init))
        lengths[id] = *count;
  }
  void pattern(Id id, Type t) {
    auto &n = nodes[id];
    values[id] = {t, true};
    auto shape = shapes[t];
    if (n.kind == "pattern") {
      if (n.value != "_")
        declare(scopes.back(), id);
      return;
    }
    if (n.kind == "array-pattern") {
      if (shape.name != "[]<fixed>" || shape.length != n.children.size() ||
          shape.soa) {
        error(id, "expected fixed array pattern with matching length and "
                  "contiguous rows");
        return;
      }
      for (auto part : n.children)
        pattern(part, shape.element);
      return;
    }
    if (shape.name != n.value || !analysis.records.contains(shape.name)) {
      error(id, "record pattern type mismatch");
      return;
    }
    if (hidden(id, n.value))
      return;
    if (analysis.destructors.contains(n.value)) {
      error(id, "cannot destructure a struct implementing Drop");
      return;
    }
    auto &fields = nodes[analysis.records.at(n.value)].children;
    if (fields.size() != n.children.size()) {
      error(id, "wrong field count in record pattern");
      return;
    }
    for (size_t i = 0; i < fields.size(); ++i)
      pattern(n.children[i], values[fields[i]].type);
  }
  Type range(Id id) {
    if (nodes[id].kind == "slice") {
      iterated = id;
      auto slice = shapes[expr(id).type];
      return slice.element
                 ? intern(slice.name == "[]" ? "&" : "&mut", slice.element)
                 : 0;
    }
    Id a = nodes[id].children[0], b = nodes[id].children[1];
    // As in a comparison, a literal bound takes the type of the other one.
    if (adaptable(a) && !adaptable(b))
      std::swap(a, b);
    auto type = expr(a).type;
    match(b, type, expr(b, type).type);
    if (!type || integer(shapes[type].name))
      return type;
    error(a, "range bounds must be integers, found " + display(type));
    return 0;
  }
  bool statement(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "match") {
      auto value = expr(c[0]);
      auto subject = value.type;
      auto t = shapes[subject].name;
      // Matching a borrowed union lends its payload to the arm.
      Text borrow;
      if (reference(t) &&
          analysis.sums.contains(shapes[shapes[subject].element].name)) {
        borrow = t == "&mut" && !value.shared ? "&mut" : "&";
        subject = shapes[subject].element;
        t = shapes[subject].name;
      }
      bool aggregate = analysis.records.contains(t) || t == "[]<fixed>";
      std::map<Text, Variant> remaining;
      std::set<uint64_t> seen;
      unsigned bits = 0;
      if (analysis.sums.contains(t))
        remaining = analysis.sums.at(t);
      else if (variants.contains(t)) {
        for (auto &[name, tag] : variants.at(t))
          remaining[name] = {tag};
      } else if (t == "bool")
        remaining = {{"true", {1}}, {"false", {0}}};
      else if (integer(t))
        bits = this->bits(t);
      else if (!aggregate) {
        error(
            id,
            "match requires an enum, union, boolean, integer, struct or array");
        return false;
      }
      bool complete = false, returns = true;
      if (c.size() == 1)
        error(id, "match requires at least one arm");
      for (size_t i = 1; i < c.size(); ++i) {
        auto &arm = nodes[c[i]];
        auto kind = arm.kind;
        if (complete) {
          error(c[i], "unreachable or duplicate match arm");
          continue;
        }
        Type payload = 0;
        if (kind == "wildcard")
          complete = true;
        else if (aggregate && kind == "destructure") {
          complete = true;
          payload = subject;
        } else if (bits && (kind == "literal-arm" || kind == "negative-arm")) {
          bool neg = kind == "negative-arm";
          auto mag = magnitude(arm.value);
          uint64_t max = UINT64_MAX >> (64 - bits + t.starts_with('i'));
          if (!mag || (neg && t.starts_with('u')) ||
              *mag > max + uint64_t(neg)) {
            error(c[i], "integer pattern out of range");
            continue;
          }
          uint64_t tag = neg ? 0 - *mag : *mag;
          if (!seen.insert(tag).second)
            error(c[i], "duplicate integer pattern");
          analysis.cases[c[i]] = {tag};
          complete = bits < 64 && seen.size() == (uint64_t(1) << bits);
        } else {
          auto variant = remaining.extract(arm.value);
          if (variant.empty() ||
              (t == "bool" ? kind != "literal-arm" : kind != "arm")) {
            error(c[i], "duplicate or unknown match arm");
            continue;
          }
          analysis.cases[c[i]] = variant.mapped();
          payload = variant.mapped().payload;
          complete = remaining.empty();
        }
        scopes.emplace_back();
        if (bool(payload) != (arm.children.size() == 2))
          error(c[i], "wrong match payload count");
        else if (payload && !borrow.empty() &&
                 nodes[arm.children.front()].kind != "pattern")
          error(arm.children.front(), "a borrowed payload needs a single name");
        else if (payload)
          pattern(arm.children.front(),
                  borrow.empty() ? payload : intern(borrow, payload));
        returns = block(arm.children.back(), false) && returns;
        scopes.pop_back();
      }
      if (!complete && c.size() > 1) {
        if (remaining.empty())
          error(id, "non-exhaustive match, add a final _ arm");
        else
          error(id, "non-exhaustive match, missing " +
                        std::string(t == "bool" ? "" : ".") +
                        std::string(remaining.begin()->first));
      }
      return returns;
    }
    if (n.kind == "assert") {
      if (!inTest)
        error(id, "#assert is currently only supported inside #test functions");
      Type boolean = intern("bool");
      match(c[0], boolean, expr(c[0], boolean).type);
      return false;
    }
    if (n.kind == "trap")
      return true;
    if (n.kind == "defer") {
      auto v = expr(c[0]);
      if (analysis.dynamicCalls.contains(c[0]) ||
          analysis.pointerCalls.contains(c[0]) || nodes[c[0]].kind != "call" ||
          shapes[v.type].name != "void")
        error(id, "defer requires a direct call returning void");
      return false;
    }
    if (n.kind == "return") {
      if (c.empty()) {
        if (result && shapes[result].name != "void")
          error(id, "missing return value");
      } else {
        Value v = expr(c[0], result);
        if (shapes[result].name == "void")
          error(id, "void function cannot return a value");
        else
          convert(c[0], result, v.type);
      }
      return true;
    }
    if (n.kind == "if" || n.kind == "while") {
      Type boolean = intern("bool");
      match(c[0], boolean, expr(c[0], boolean).type);
      bool thenReturns = block(c[1]);
      if (n.kind == "while")
        return endless(nodes, id);
      return c.size() == 3 && block(c[2]) && thenReturns;
    }
    if (n.kind == "for") {
      // The source cannot see the loop variable, which lives in the body.
      auto type = range(c[1]);
      scopes.emplace_back();
      values[c[0]] = {type, true};
      if (nodes[c[0]].value != "_")
        declare(scopes.back(), c[0]);
      block(c[2], false);
      scopes.pop_back();
      return false;
    }
    if (n.kind == "scope")
      return block(c[0]);
    if (n.kind == "critical") {
      if (analysis.target == Target::RV32IM)
        error(id, "critical sections require Cortex-M");
      llvm::SaveAndRestore guard(critical, true);
      return block(c[0]);
    }
    if (n.kind == "unsafe") {
      llvm::SaveAndRestore guard(unsafe, true);
      return block(c[0]);
    }
    if (n.kind == "assign") {
      Value lhs = expr(c[0]);
      writable(c[0], lhs);
      convert(c[1], lhs.type, expr(c[1], lhs.type).type);
      Id target = c[0];
      while (nodes[target].kind == "unary" && nodes[target].value == "#unsafe")
        target = nodes[target].children[0];
      if (auto it = analysis.parts.find(target);
          it != analysis.parts.end() && nodes[target].kind == "slice" &&
          n.value == "=" && it->second.width < 64)
        if (auto known = length(c[1]); known && *known >> it->second.width)
          error(c[1], "value does not fit in " +
                          std::to_string(it->second.width) +
                          (it->second.width == 1 ? " bit" : " bits"));
      if (wraps(n.value.substr(0, n.value.size() - 1)) && lhs.type &&
          !integer(shapes[lhs.type].name))
        error(id, "wrapping or saturating assignment requires integer "
                  "operands");
      else if ((n.value == "%=" || n.value == "&=" || n.value == "|=" ||
                n.value == "^=" || n.value == "<<=" || n.value == ">>=" ||
                n.value == "<<<=" || n.value == ">>>=") &&
               lhs.type && !integer(shapes[lhs.type].name))
        error(id, "bitwise or remainder assignment requires integer operands");
      else if (n.value != "=" && lhs.type && !numeric(shapes[lhs.type].name))
        error(id, "compound assignment requires numeric operands");
    } else if (n.kind == "break" || n.kind == "continue")
      return false;
    else if (n.kind == "expr")
      expr(c[0]);
    else if (n.kind == "function" || n.kind == "struct" || n.kind == "enum" ||
             n.kind == "union")
      error(id, "nested functions and types are unsupported");
    else
      binding(id);
    return false;
  }
  bool block(Id id, bool nested = true) {
    if (nested)
      scopes.emplace_back();
    bool returns = false;
    for (Id child : nodes[id].children)
      returns = statement(child) || returns;
    if (nested)
      scopes.pop_back();
    return returns;
  }

public:
  Checker(const Tree &tree, Diagnostics &diag, Analysis &analysis)
      : nodes(tree.nodes), unavailable(tree.unavailable), diag(diag),
        values(nodes.size()), analysis(analysis) {}
  void run(Id root, bool inspect = false) {
    auto &items = nodes[root].children;
    for (auto id : items)
      if (nodes[id].kind == "interface")
        interfaces[nodes[id].value] = id;
    for (Id id : items) {
      auto &n = nodes[id];
      if (n.kind == "union") {
        if (builtin(n.value))
          error(id, "cannot redefine primitive type");
        declare(scopes.front(), id);
        analysis.sums.try_emplace(n.value);
        if (n.children.size() > 256)
          error(id, "too many union variants");
      } else if (n.kind == "enum")
        enumeration(id);
      else if (n.kind == "struct") {
        if (builtin(n.value))
          error(id, "cannot redefine primitive type");
        declare(scopes.front(), id);
        records.try_emplace(n.value);
        analysis.records[n.value] = id;
      } else if (n.kind == "constant")
        moduleConstants.emplace(n.value, n.children.back());
    }
    for (Id id : items) {
      auto &n = nodes[id];
      if (n.kind == "union") {
        auto &cases = analysis.sums.at(n.value);
        for (auto item : n.children) {
          auto &v = nodes[item];
          auto payload = v.children.empty() ? 0 : type(v.children.front());
          if (!cases.emplace(v.value, Variant{cases.size(), payload}).second)
            error(item, "duplicate union variant");
        }
      } else if (n.kind == "struct") {
        auto &fields = records.at(n.value);
        for (Id field : n.children) {
          declare(fields, field);
          values[field].type = type(nodes[field].children[0]);
          if (n.reflected)
            analysis.fieldTypes[field] = display(values[field].type);
        }
      } else if (inspect)
        continue;
      else if (n.kind == "interrupt")
        interrupt(id);
      else if (n.kind == "shared")
        sharedWord(id);
      else if (n.kind == "register")
        deviceRegister(id);
      else if (n.kind == "event") {
        declare(scopes.front(), id);
        analysis.events.insert(id);
        if (analysis.target == Target::RV32IM)
          error(id, "events require atomic word operations");
      } else if (n.kind == "executor") {
        auto count = magnitude(n.value);
        if (!count || !*count || *count > 32)
          error(id, "executor capacity must be 1 through 32");
        else if (analysis.capacity) {
          error(id, "duplicate executor");
          diag.previous(nodes[analysis.executor].span);
        } else {
          analysis.capacity = *count;
          analysis.executor = id;
        }
      } else if (n.kind == "function") {
        signature(id, false);
        if (n.async)
          asyncFunction(id);
      } else if (n.kind == "test") {
        Id fn = n.children.front();
        analysis.tests.push_back(fn);
        signature(fn, false);
        if (!functions.at(fn).params.empty() || analysis.types[fn] != "void")
          error(fn, "#test requires a zero-argument function returning void");
      } else if (n.kind == "foreign" || n.kind == "unsafe")
        for (Id fn : n.children)
          signature(fn, true);
    }
    if (inspect) {
      for (Text name : {"bool", "u8", "u16", "u32", "u64", "usize", "i8", "i16",
                        "i32", "i64", "isize", "f32", "f64"})
        analysis.namedTypes[name] = intern(name);
      analysis.namedTypes["int"] = intern("i32");
      analysis.namedTypes["uint"] = intern("u32");
      for (Text name : {"c_long", "c_ulong"})
        analysis.namedTypes[name] = intern(sizedType(name, analysis.target));
      for (auto id : items) {
        auto &n = nodes[id];
        if (n.kind == "enum" || n.kind == "struct" || n.kind == "union")
          analysis.namedTypes[n.value] = intern(n.value);
      }
      analysis.layouts.resize(shapes.size());
      for (Type t = 1; t < shapes.size(); ++t)
        analysis.layouts[t].name = display(t);
    } else {
      for (Id id : items)
        if (nodes[id].kind == "prototype-check")
          prototypeCheck(id);
      for (Id id : items)
        if (nodes[id].kind == "impl" && nodes[id].value == "Drop")
          destructor(id);
      for (Id id : items)
        if (nodes[id].kind == "impl" && nodes[id].value != "Drop")
          implementation(id);
      for (Id id : items) {
        auto k = nodes[id].kind;
        if (k == "binding" || k == "mut" || k == "constant")
          binding(id);
        if (k == "protected")
          protectedState(id);
      }
      for (auto id : items)
        if (nodes[id].kind == "static-assert") {
          auto condition = nodes[id].children.front();
          auto expected = intern("bool");
          match(condition, expected, expr(condition, expected).type);
        }
      for (auto &[id, sig] : functions) {
        auto &fn = nodes[id];
        if (fn.kind == "prototype")
          continue;
        scopes.emplace_back();
        for (size_t i = 0; i < sig.params.size(); ++i) {
          Id param = fn.children[i];
          if (nodes[param].value != "_")
            scopes.back().emplace(nodes[param].value, param);
        }
        inTest = std::ranges::binary_search(analysis.tests, id);
        inAsync = fn.async;
        result = sig.result;
        if (!block(fn.children.back(), false) && result &&
            shapes[result].name != "void")
          diag.error(fn.value, "not all paths return a value");
        scopes.pop_back();
      }
    }
    checkLayouts();
    if (!diag.errors)
      for (auto id : guarded)
        if (borrows(values[id].type))
          error(id, "protected state cannot contain a borrow");
    if (!diag.errors)
      for (auto id : exchanged) {
        bool whole = nodes[id].kind == "exchange";
        auto held = analysis.typeIds[id];
        if (borrows(whole ? held : shapes[held].element))
          error(id, whole ? "#exchange cannot replace a borrow"
                          : "load and store cannot move a borrow");
      }
    if (!diag.errors)
      for (auto id : copied) {
        auto t = analysis.typeIds[id] ? analysis.typeIds[id] : values[id].type;
        if (reference(shapes[t].name))
          error(id, "copy takes the value itself, as in copy(*x)");
        else if (auto why = uncopyable(t, nodes[id].module); !why.empty())
          error(id, "cannot copy " + why);
      }
    if (!diag.errors)
      for (auto call : spawns) {
        auto &args = nodes[call].children;
        auto &params = functions.at(analysis.declarations[args[0]]).params;
        for (size_t i = 0; i < params.size(); ++i)
          if (borrows(params[i]))
            error(args[i + 1], "a spawned task cannot borrow from its caller");
      }
    for (Id id = 0; id < values.size(); ++id)
      if (values[id].type) {
        analysis.types[id] = shapes[values[id].type].name;
        analysis.typeIds[id] = values[id].type;
      }
    analysis.shapes = std::move(shapes);
    if (!inspect && !diag.errors && !analysis.owning.empty())
      for (auto id : items) {
        auto k = nodes[id].kind;
        // #run checks protected state, which can hold an empty collection.
        if ((k == "binding" || k == "mut" || k == "constant") &&
            analysis.needsDrop(analysis.typeIds[id]))
          error(id, "module storage cannot own values requiring Drop");
      }
  }
};
} // namespace
Analysis inspectTypes(const Tree &tree, Diagnostics &diag, Target target) {
  Analysis analysis;
  analysis.target = target;
  analysis.typeIds.resize(tree.nodes.size());
  analysis.types.resize(tree.nodes.size());
  Checker(tree, diag, analysis).run(tree.root, true);
  if (!diag.errors)
    measureTypes(tree, analysis, diag);
  return analysis;
}
Analysis probeCalls(const Tree &tree, Diagnostics &diag, Target target) {
  Diagnostics probe{diag.source};
  probe.silent = true;
  Analysis a;
  a.target = target;
  a.typeIds.resize(tree.nodes.size());
  a.types.resize(tree.nodes.size());
  a.declarations.resize(tree.nodes.size());
  Checker(tree, probe, a).run(tree.root);
  return a;
}
Analysis check(const Tree &tree, Diagnostics &diag, Target target) {
  Analysis analysis;
  analysis.target = target;
  analysis.typeIds.resize(tree.nodes.size());
  analysis.types.resize(tree.nodes.size());
  analysis.declarations.resize(tree.nodes.size());
  for (auto &problem : tree.problems)
    diag.error(problem.span, problem.message);
  Checker(tree, diag, analysis).run(tree.root);
  if (!diag.errors)
    checkTasks(tree, analysis, diag);
  if (!diag.errors && !tree.whole)
    checkElsewhere(tree, analysis, diag);
  if (!diag.errors)
    checkOwnership(tree, analysis, diag);
  if (!diag.errors)
    checkBorrows(tree, analysis, diag);
  if (!diag.errors)
    reflect(tree, analysis, diag);
  if (!diag.errors)
    evaluate(tree, analysis, diag);
  return analysis;
}
} // namespace alloy
