#include "Frontend.h"
#include <functional>

namespace alloy {
// Destructors that run when a value of this type is released.
void dropTargets(const Tree &tree, const Analysis &a, Id type,
                 std::set<Id> &out) {
  if (!a.needsDrop(type))
    return;
  auto &shape = a.shapes[type];
  if (auto it = a.destructors.find(shape.name); it != a.destructors.end())
    out.insert(it->second);
  if (shape.element)
    dropTargets(tree, a, shape.element, out);
  if (auto it = a.records.find(shape.name); it != a.records.end())
    for (auto field : tree.nodes[it->second].children)
      dropTargets(tree, a, a.typeIds[field], out);
  if (auto it = a.sums.find(shape.name); it != a.sums.end())
    for (auto &[name, v] : it->second)
      if (v.payload)
        dropTargets(tree, a, v.payload, out);
}
// Functions that one expression can call directly. Polling or cancelling
// can enter every spawned task.
void callTargets(const Tree &tree, const Analysis &a, Id id,
                 std::set<Id> &out) {
  auto &n = tree.nodes[id];
  if (auto it = a.dynamicCalls.find(id); it != a.dynamicCalls.end()) {
    auto receiver = tree.nodes[n.children[0]].children[0];
    auto trait = a.shapes[a.typeIds[receiver]].trait;
    for (auto &[key, methods] : a.vtables)
      if (key.first == trait)
        out.insert(methods[it->second]);
  } else if (a.pointerCalls.contains(id)) {
    // Any function of this type whose address Alloy code takes, or that C code
    // can name.
    auto type = a.shapes[a.typeIds[n.children.front()]].element;
    for (auto &[site, target] : a.addresses)
      if (a.shapes[a.typeIds[site]].element == type)
        out.insert(target);
    auto &types = a.signatures.find(a.shapes[type].name)->second;
    for (Id item : tree.nodes[tree.root].children) {
      Id fn = tree.nodes[item].kind == "unsafe"
                  ? tree.nodes[item].children.front()
                  : item;
      auto &def = tree.nodes[fn];
      if (def.kind != "function" || !def.exported ||
          a.typeIds[fn] != types.back())
        continue;
      size_t count = 0;
      bool same = true;
      for (Id param : def.children)
        if (tree.nodes[param].kind == "param" ||
            tree.nodes[param].kind == "mut-param") {
          same &= count + 1 < types.size() && a.typeIds[param] == types[count];
          ++count;
        }
      if (same && count + 1 == types.size())
        out.insert(fn);
    }
  } else if (n.kind == "call" && !a.cases.contains(id))
    out.insert(a.declarations[n.children.front()]);
  else if (n.kind == "task-op" &&
           (n.value == "task_poll" || n.value == "task_cancel"))
    out.insert(a.spawned.begin(), a.spawned.end());
}

// The variables and tasks of a module whose object is linked separately are in
// that object. Code compiled here would get its own copies.
void checkElsewhere(const Tree &tree, const Analysis &a, Diagnostics &diag) {
  auto &nodes = tree.nodes;
  if (std::ranges::none_of(nodes, [](auto &n) { return n.elsewhere; }))
    return;
  std::set<Id> seen;
  // Declarations to look into, and where this program first reaches them.
  std::vector<std::pair<Id, Id>> work;
  std::function<void(Id, Id)> visit = [&](Id id, Id site) {
    auto enter = [&](Id target) {
      auto &n = nodes[target];
      if (!n.elsewhere || (n.kind == "function" && n.exported))
        return;
      auto from = site ? site : id;
      if (n.kind == "mut" || n.kind == "shared" || n.kind == "protected" ||
          n.kind == "event") {
        if (!seen.insert(target).second)
          return;
        diag.error(nodes[from].span,
                   "'" + std::string(n.value) +
                       "' belongs to another object, so only functions that "
                       "its module exports can use it");
        if (site)
          diag.note(nodes[id].span.data(), "used here");
      } else if ((n.kind == "function" || n.kind == "constant" ||
                  n.kind == "binding") &&
                 seen.insert(target).second)
        work.emplace_back(target, from);
    };
    if (nodes[id].kind == "task-op" && nodes[id].value != "event_signal" &&
        a.capacity && nodes[a.executor].elsewhere &&
        seen.insert(a.executor).second) {
      diag.error(nodes[site ? site : id].span,
                 "the executor belongs to another object, so only functions "
                 "that its module exports can use tasks");
      if (site)
        diag.note(nodes[id].span.data(), "used here");
      diag.note(nodes[a.executor].span.data(), "declared here");
    }
    std::set<Id> targets;
    if (nodes[id].kind != "call" || a.declarations[nodes[id].children[0]])
      callTargets(tree, a, id, targets);
    dropTargets(tree, a, a.typeIds[id], targets);
    if (a.declarations[id])
      targets.insert(a.declarations[id]);
    if (auto it = a.addresses.find(id); it != a.addresses.end())
      targets.insert(it->second);
    if (auto it = a.objects.find(id); it != a.objects.end())
      targets.insert(a.vtables.at(it->second).begin(),
                     a.vtables.at(it->second).end());
    for (auto target : targets)
      enter(target);
    for (auto child : nodes[id].children)
      visit(child, site);
  };
  for (auto item : nodes[tree.root].children)
    if (auto kind = nodes[item].kind; !nodes[item].elsewhere &&
                                      kind != "generic" && kind != "trait" &&
                                      kind != "impl" && kind != "insert")
      visit(item, 0);
  while (!work.empty()) {
    auto [id, site] = work.back();
    work.pop_back();
    visit(id, site);
  }
}

// Rules that depend on who can call whom.
void checkTasks(const Tree &tree, Analysis &a, Diagnostics &diag) {
  auto &nodes = tree.nodes;
  std::map<Id, std::set<Id>> calls, operations, sections;
  std::map<Id, std::vector<Id>> awaited;
  std::function<void(Id, Id)> collect = [&](Id id, Id fn) {
    callTargets(tree, a, id, calls[fn]);
    dropTargets(tree, a, a.typeIds[id], calls[fn]);
    if (nodes[id].kind == "task-op")
      operations[fn].insert(id);
    if (nodes[id].kind == "critical")
      sections[fn].insert(id);
    if (nodes[id].kind == "await")
      awaited[fn].push_back(nodes[id].children.front());
    for (auto child : nodes[id].children)
      collect(child, fn);
  };
  bool used = !a.interrupts.empty();
  for (auto &n : nodes)
    used |= n.async;
  if (!used)
    return;
  for (Id id = 0; id < nodes.size(); ++id)
    if (nodes[id].kind == "function")
      collect(id, id);

  // An awaited frame is stored inside the frame of its caller.
  std::map<Id, unsigned> state;
  std::function<void(Id)> layout = [&](Id fn) {
    state[fn] = 1;
    for (auto call : awaited[fn]) {
      auto target = a.declarations[nodes[call].children.front()];
      if (state[target] == 1)
        diag.error(nodes[call].span,
                   "recursive await needs an unbounded task frame");
      else if (!state[target])
        layout(target);
    }
    state[fn] = 2;
  };
  for (auto &[fn, sites] : awaited)
    if (!state[fn])
      layout(fn);

  // Calls `visit` for every function that can run because of `root`.
  auto reach = [&](Id root, auto visit) {
    std::set<Id> seen{root};
    std::vector<Id> work{root};
    while (!work.empty()) {
      auto fn = work.back();
      work.pop_back();
      visit(fn);
      for (auto target : calls[fn])
        if (seen.insert(target).second)
          work.push_back(target);
    }
  };
  std::set<Id> reported;
  auto restrict = [&](Id root, auto forbidden, llvm::StringRef reason) {
    reach(root, [&](Id fn) {
      for (auto op : operations[fn])
        if (forbidden(nodes[op].value) && reported.insert(op).second) {
          diag.error(nodes[op].span, llvm::StringRef(nodes[op].value) + reason);
          diag.note(nodes[root].value.data(), "reached from here");
        }
    });
  };
  // C code that a handler calls can call back any function it knows.
  bool callback = false;
  auto visible = [&](Id root) {
    reach(root, [&](Id fn) { callback |= !sections[fn].empty(); });
  };
  for (Id id = 0; id < nodes.size(); ++id)
    if (nodes[id].kind == "function" && nodes[id].exported)
      visible(id);
  for (auto &[site, target] : a.addresses)
    visible(target);
  for (auto &[handler, vector] : a.interrupts) {
    bool urgent = a.urgent.contains(handler);
    reach(handler, [&](Id fn) {
      if (!urgent && callback && nodes[fn].kind == "prototype")
        a.sectioned.insert(handler);
      for (auto section : sections[fn]) {
        if (!urgent)
          a.sectioned.insert(handler);
        else if (reported.insert(section).second) {
          diag.error(nodes[section].span,
                     "a critical section cannot keep out an urgent interrupt "
                     "handler");
          diag.note(nodes[handler].value.data(), "reached from here");
        }
      }
    });
    restrict(
        handler,
        [](Text op) { return op != "event_signal" && op != "task_ready"; },
        " cannot run in an interrupt handler");
  }
  for (Id id = 0; id < nodes.size(); ++id)
    if (nodes[id].async && nodes[id].kind == "function")
      restrict(
          id, [](Text op) { return op == "task_poll"; },
          " cannot run inside a task");
}
} // namespace alloy
