#include "Frontend.h"
#include <set>

namespace alloy {
namespace {
using Set = std::set<Id>;
struct State {
  Set moved;
  bool returns = false;
};

class Ownership {
  const std::vector<Node> &nodes;
  Analysis &a;
  Diagnostics &diag;
  Set reported;
  // Paths that left the body of each enclosing loop early.
  struct Loop {
    State broken{{}, true}, continued{{}, true};
  };
  std::vector<Loop> loops;

  void error(Id id, Text message) {
    if (reported.insert(id).second)
      diag.error(nodes[id].span, llvm::StringRef(message));
  }
  bool affine(Id id) const {
    Text t = a.types[id];
    return a.records.contains(t) || a.sums.contains(t) || t == "[]<fixed>" ||
           t == "&mut dyn" || t == "&mut" || t == "[]mut";
  }
  enum Use { Read, Consume, Replace };
  void use(State &s, Id id, Use mode = Consume) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (a.cases.contains(id)) {
      if (a.cases.at(id).payload)
        use(s, c.back());
      return;
    }
    if (a.dynamicCalls.contains(id))
      use(s, nodes[c[0]].children.front(), Read);
    if (a.pointerCalls.contains(id))
      use(s, c[0], Read);
    if (n.kind == "query")
      return;
    if (n.kind == "name") {
      Id decl = a.declarations[id];
      if (mode == Replace)
        s.moved.erase(decl);
      else if (s.moved.contains(decl))
        error(id, "use of moved value");
      else if (mode == Consume && affine(id) && nodes[decl].kind == "protected")
        error(id, "cannot move out of protected state");
      else if (mode == Consume && affine(id)) {
        s.moved.insert(decl);
        if (a.needsDrop(a.typeIds[id]))
          a.moves.insert(id);
      }
      return;
    }
    if (n.kind == "slice") {
      use(s, c[0], Read);
      use(s, c[1]);
      use(s, c[2]);
      return;
    }
    if (n.kind == "member" || n.kind == "index" ||
        (n.kind == "unary" && n.value == "*")) {
      if (mode == Consume && affine(id))
        error(id, "cannot move out of a field, index or dereference");
      use(s, c[0], Read);
      if (n.kind == "index")
        use(s, c[1]);
      return;
    }
    if (n.kind == "raw-cast")
      return use(s, c[1]);
    // An array repeats constants, which stay usable.
    if (n.kind == "repeat" || (n.kind == "builtin" && n.value == "copy"))
      return use(s, c[0], Read);
    // The condition runs again after every wakeup.
    if (n.kind == "await-until")
      use(s, c[0]);
    if (n.kind == "unary") {
      use(s, c[0], n.value == "#unsafe" ? mode : Read);
      return;
    }
    for (size_t i = n.kind == "call" ? 1 : 0; i < c.size(); ++i)
      use(s, c[i]);
  }
  static State join(State left, const State &right) {
    if (left.returns)
      return right;
    if (!right.returns)
      left.moved.insert(right.moved.begin(), right.moved.end());
    return left;
  }
  void bindPattern(State &s, Id id) {
    s.moved.erase(id);
    for (auto part : nodes[id].children)
      bindPattern(s, part);
  }
  // Join the zero-trip path with every way back to the start until stable.
  void repeat(State &s, Id body, Id condition = 0, Id item = 0) {
    for (;;) {
      auto before = s;
      if (condition)
        use(s, condition);
      auto end = s;
      end.moved.erase(item);
      loops.emplace_back();
      block(end, body);
      auto left = std::move(loops.back());
      loops.pop_back();
      s = join(s, join(end, left.continued));
      if (s.moved == before.moved) {
        s = join(s, left.broken);
        break;
      }
    }
  }
  void block(State &s, Id id) {
    for (Id child : nodes[id].children) {
      if (s.returns)
        break;
      auto &n = nodes[child];
      auto &c = n.children;
      if (n.kind == "match") {
        use(s, c[0]);
        State merged{{}, true};
        for (size_t i = 1; i < c.size(); ++i) {
          auto branch = s;
          auto &arm = nodes[c[i]].children;
          if (arm.size() == 2)
            bindPattern(branch, arm.front());
          block(branch, arm.back());
          merged = join(merged, branch);
        }
        s = std::move(merged);
      } else if (n.kind == "if") {
        use(s, c[0]);
        auto other = s;
        block(s, c[1]);
        if (c.size() == 3)
          block(other, c[2]);
        s = join(s, other);
      } else if (n.kind == "while") {
        repeat(s, c[1], c[0]);
        if (endless(nodes, child))
          s.returns = true;
      } else if (n.kind == "for") {
        use(s, c[1]);
        repeat(s, c[2], 0, c[0]);
      } else if (n.kind == "unsafe" || n.kind == "scope" ||
                 n.kind == "critical")
        block(s, c[0]);
      else if (n.kind == "assign") {
        use(s, c[1]);
        use(s, c[0], n.value == "=" ? Replace : Read);
      } else if (n.kind == "break" || n.kind == "continue") {
        auto &path =
            n.kind == "break" ? loops.back().broken : loops.back().continued;
        path = join(path, s);
        s.returns = true;
      } else {
        if (!c.empty())
          use(s, c.back());
        s.moved.erase(child);
        s.returns = n.kind == "return" || n.kind == "trap";
      }
    }
  }

public:
  Ownership(const Tree &tree, Analysis &a, Diagnostics &diag)
      : nodes(tree.nodes), a(a), diag(diag) {}
  void run() {
    for (auto &n : nodes)
      if (n.kind == "function") {
        State state;
        block(state, n.children.back());
      }
  }
};
} // namespace
void checkOwnership(const Tree &tree, Analysis &analysis, Diagnostics &diag) {
  Ownership(tree, analysis, diag).run();
}
} // namespace alloy
