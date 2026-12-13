#include "Frontend.h"
#include <algorithm>
#include <optional>
#include <set>

namespace alloy {
namespace {
// Loans are attached to the local that carries the reference. The source
// declaration is the unit of exclusion, including all its fields and indices.
struct Loan {
  std::set<Id> roots;
  bool exclusive;
};
using Loans = std::map<Id, Loan>;

class BorrowChecker {
  const std::vector<Node> &nodes;
  const Analysis &a;
  Diagnostics &diag;
  std::map<Id, Id> last;
  std::map<Id, std::set<Id>> sources;
  Id function = 0;

  bool ref(Id id) const {
    return a.types[id] == "&" || a.types[id] == "&mut" || a.types[id] == "[]" ||
           a.types[id] == "[]mut";
  }
  void error(Id id, Text msg) {
    diag.error(nodes[id].span, llvm::StringRef(msg));
  }

  // Expression nodes are allocated before their containing statement.
  // Extend uses in loops over the entire loop, including its back edge.
  void uses(Id id, Id loop = 0) {
    auto &n = nodes[id];
    if (n.kind == "while" && !loop)
      loop = id;
    if (n.kind == "name") {
      auto &end = last[a.declarations[id]];
      end = std::max(end, loop ? loop : id);
    }
    for (auto child : n.children)
      uses(child, loop);
  }
  void conflict(const Loans &loans, Id id, Id root, bool write) {
    for (auto &[holder, loan] : loans)
      if (loan.roots.contains(root) && (write || loan.exclusive)) {
        error(id, "access conflicts with an active borrow");
        return;
      }
  }
  // Borrowing through a local reference freezes that reference until the
  // reborrow ends. Preserve the chain for return-origin checks.
  Id rootOf(Id id) {
    for (;;) {
      auto &n = nodes[id];
      if (n.kind == "name")
        return a.declarations[id];
      if (n.kind != "slice" && n.kind != "member" && n.kind != "index" &&
          n.kind != "unary")
        return id;
      id = n.children[0];
    }
  }
  std::optional<Loan> visit(Loans &loans, Id id, bool write = false) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "query")
      return {};
    if (n.kind == "literal" && ref(id))
      return Loan{{id}, false};
    if (n.kind == "name") {
      auto decl = a.declarations[id];
      auto t = a.types[id];
      bool moving = a.records.contains(t) || t == "[]<fixed>" || t == "&mut" ||
                    t == "[]mut";
      conflict(loans, id, decl, write || moving);
      if (ref(id)) {
        if (loans.contains(decl))
          return loans.at(decl);
        return Loan{{decl}, t == "&mut" || t == "[]mut"};
      }
      return {};
    }
    if (n.kind == "unary" && n.value == "#unsafe")
      return visit(loans, c.front(), write);
    if (n.kind == "slice" || n.kind == "member" || n.kind == "index" ||
        n.kind == "unary") {
      if (n.kind == "unary" &&
          (n.value == "!" || n.value == "-" || n.value == "~")) {
        visit(loans, c[0]);
        return {};
      }
      bool borrow =
          n.kind == "slice" ||
          (n.kind == "unary" && (n.value == "&" || n.value == "&mut"));
      auto root = rootOf(id);
      if (nodes[root].kind == "call" || nodes[root].kind == "construct" ||
          nodes[root].kind == "elements") {
        visit(loans, root);
        if (borrow)
          error(id, "cannot borrow a temporary");
      }
      bool exclusive = n.value == "&mut" || n.value == "[]mut";
      conflict(loans, id, root, write || exclusive);
      for (Id part = id;
           nodes[part].kind == "slice" || nodes[part].kind == "index" ||
           nodes[part].kind == "member" || nodes[part].kind == "unary";
           part = nodes[part].children[0])
        if (nodes[part].kind == "index" || nodes[part].kind == "slice") {
          for (size_t i = 1; i < nodes[part].children.size(); ++i)
            visit(loans, nodes[part].children[i]);
        }
      if (borrow && n.kind != "slice" && ref(c[0]))
        error(id, "nested reference borrowing is unsupported");
      if (borrow)
        return Loan{{root}, exclusive};
      if (ref(id))
        error(id, "extracting stored references is unsupported");
      return {};
    }
    std::optional<Loan> result;
    Loans live = loans;
    for (size_t i = n.kind == "call" ? 1 : 0; i < c.size(); ++i) {
      Id arg = c[i];
      auto loan = visit(live, arg);
      if (!loan)
        continue;
      if (n.kind == "construct" || n.kind == "elements")
        error(arg, "storing references in aggregates is unsupported");
      if (n.kind == "volatile")
        live[arg] = *loan;
      if (n.kind == "call") {
        live[arg] = *loan;
        auto target = a.declarations[c[0]];
        auto param = nodes[target].children[i - 1];
        if (sources[target].contains(param)) {
          if (!result)
            result = Loan{{}, a.types[id] == "&mut" || a.types[id] == "[]mut"};
          result->roots.insert(loan->roots.begin(), loan->roots.end());
        }
      }
    }
    if (ref(id)) {
      if (!result)
        error(id, "cannot infer reference origin");
      return result;
    }
    return {};
  }
  void block(Loans loans, Id id) {
    for (Id child : nodes[id].children) {
      auto &n = nodes[child];
      auto &c = n.children;
      if (n.kind == "if" || n.kind == "while") {
        visit(loans, c[0]);
        block(loans, c[1]);
        if (c.size() == 3)
          block(loans, c[2]);
      } else if (n.kind == "unsafe")
        block(loans, c[0]);
      else if (n.kind == "defer") {
        auto &args = nodes[c.front()].children;
        for (size_t i = 1; i < args.size(); ++i) {
          auto arg = args[i];
          if (auto loan = visit(loans, arg)) {
            loans[arg] = *loan;
            last[arg] = id;
          }
        }
      } else if (n.kind == "assign") {
        if (ref(c[0]))
          error(child, "reference reassignment is unsupported");
        visit(loans, c[1]);
        visit(loans, c[0], true);
      } else if (!c.empty()) {
        auto origin = visit(loans, c.back());
        if (n.kind == "return" && origin) {
          // Reborrows always point to earlier bindings, so visit newest
          // first to avoid re-walking shared ancestors.
          auto pending = origin->roots;
          while (!pending.empty()) {
            auto root = *pending.rbegin();
            pending.erase(root);
            if (loans.contains(root)) {
              const auto &parents = loans.at(root).roots;
              pending.insert(parents.begin(), parents.end());
            } else if (!sources[function].contains(root)) {
              error(child,
                    "reference escapes function outside its declared origins");
              break;
            }
          }
        } else if (ref(child) && origin) {
          loans[child] = *origin;
        }
      }
      // Drop dead holders only once outstanding reborrows are also dead.
      for (auto it = loans.end(); it != loans.begin();) {
        --it;
        auto holder = it->first;
        if (last[holder] <= child && !std::ranges::any_of(loans, [&](auto &p) {
              return p.second.roots.contains(holder);
            }))
          it = loans.erase(it);
      }
    }
  }

public:
  BorrowChecker(const Tree &tree, const Analysis &a, Diagnostics &diag)
      : nodes(tree.nodes), a(a), diag(diag) {}
  void run(Id root) {
    for (auto id : nodes[root].children)
      if (ref(id) && (nodes[id].kind == "binding" || nodes[id].kind == "mut") &&
          nodes[nodes[id].children.back()].kind != "literal")
        error(id, "global references are unsupported");
    for (Id id = 0; id < nodes.size(); ++id) {
      auto &n = nodes[id];
      if (n.kind != "function" && n.kind != "prototype")
        continue;
      std::map<Text, Id> inputs;
      bool explicitOrigins = false;
      for (auto p : n.children) {
        if (ref(p))
          inputs.emplace(nodes[p].value, p);
        if (nodes[p].kind != "origin")
          continue;
        explicitOrigins = true;
        auto found = inputs.find(nodes[p].value);
        if (!ref(id))
          error(p, "from requires a reference or slice result");
        else if (found == inputs.end())
          error(p, "expected reference or slice parameter");
        else if (!sources[id].insert(found->second).second)
          error(p, "duplicate lifetime origin");
      }
      if (ref(id) && !explicitOrigins) {
        if (inputs.empty())
          error(id, "reference return needs one reference input");
        else if (inputs.size() > 1)
          error(id, "ambiguous reference result lifetime, specify from(...)");
        else
          sources[id].insert(inputs.begin()->second);
      }
    }
    if (diag.errors)
      return;
    for (Id id = 0; id < nodes.size(); ++id) {
      auto &n = nodes[id];
      if (n.kind != "function")
        continue;
      function = id;
      auto body = n.children.back();
      uses(body);
      block({}, body);
    }
  }
};
} // namespace
void checkBorrows(const Tree &tree, const Analysis &analysis,
                  Diagnostics &diag) {
  BorrowChecker(tree, analysis, diag).run(tree.root);
}
} // namespace alloy
