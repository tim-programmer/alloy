#include "Frontend.h"
#include <algorithm>
#include <charconv>
#include <optional>
#include <set>

namespace alloy {
namespace {
// A projection covers a field path and optionally an interval in its
// first array. Unknown indices conservatively cover the entire array.
struct Place {
  Id root;
  std::vector<Text> fields;
  uint64_t begin = 0, end = UINT64_MAX;
  Place(Id root) : root(root) {}
  auto operator<=>(const Place &) const = default;
  bool overlaps(const Place &other) const {
    if (root != other.root)
      return false;
    auto common = std::min(fields.size(), other.fields.size());
    if (!std::equal(fields.begin(), fields.begin() + common,
                    other.fields.begin()))
      return false;
    return fields.size() != other.fields.size() ||
           (begin < other.end && other.begin < end);
  }
};
struct Loan {
  std::set<Place> roots;
  bool keeps(Id holder) const {
    return std::ranges::any_of(roots,
                               [&](auto &p) { return p.root == holder; });
  }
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
  void conflict(const Loans &loans, Id id, const Place &place, bool write) {
    for (auto &[holder, loan] : loans)
      if ((write || loan.exclusive) &&
          std::ranges::any_of(loan.roots,
                              [&](auto &p) { return p.overlaps(place); })) {
        error(id, "access conflicts with an active borrow");
        return;
      }
  }
  uint64_t bound(Id id, uint64_t fallback) const {
    auto &n = nodes[id];
    if (n.kind != "literal")
      return fallback;
    auto text = n.value;
    bool hex = text.starts_with("0x");
    if (hex)
      text.remove_prefix(2);
    uint64_t value;
    auto [ptr, ec] =
        std::from_chars(text.begin(), text.end(), value, hex ? 16 : 10);
    return ec == std::errc{} && ptr == text.end() ? value : fallback;
  }
  Place placeOf(Id id) const {
    std::vector<Id> path;
    while (true) {
      auto &n = nodes[id];
      if (n.kind != "slice" && n.kind != "member" && n.kind != "index" &&
          n.kind != "unary")
        break;
      path.push_back(id);
      id = n.children.front();
    }
    Place p(nodes[id].kind == "name" ? a.declarations[id] : id);
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
      auto &n = nodes[*it];
      if (n.kind == "member")
        p.fields.push_back(n.value);
      if (n.kind == "index" || n.kind == "slice") {
        p.begin = bound(n.children[1], 0);
        if (n.kind == "slice")
          p.end = bound(n.children[2], UINT64_MAX);
        else {
          auto index = bound(n.children[1], UINT64_MAX);
          if (index != UINT64_MAX)
            p.end = index + 1;
        }
        break;
      }
    }
    return p;
  }
  std::optional<Loan> visit(Loans &loans, Id id, bool write = false) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (a.cases.contains(id)) {
      if (a.cases.at(id).payload)
        visit(loans, c.back());
      return {};
    }
    if (n.kind == "metadata") {
      visit(loans, c[1]);
      if (ref(id))
        return Loan{{id}, false};
      return {};
    }
    if (n.kind == "query")
      return {};
    if (n.kind == "literal" && ref(id))
      return Loan{{id}, false};
    if (n.kind == "name") {
      auto decl = a.declarations[id];
      auto t = a.types[id];
      bool moving = a.records.contains(t) || a.sums.contains(t) ||
                    t == "[]<fixed>" || t == "&mut" || t == "[]mut";
      conflict(loans, id, decl, write || moving);
      if (loans.contains(decl))
        return loans.at(decl);
      if (ref(id)) {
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
      auto place = placeOf(id);
      auto root = place.root;
      if (nodes[root].kind == "call" || nodes[root].kind == "construct" ||
          nodes[root].kind == "elements" || nodes[root].kind == "propagate" ||
          nodes[root].kind == "metadata") {
        visit(loans, root);
        if (borrow)
          error(id, "cannot borrow a temporary");
      }
      bool exclusive = n.value == "&mut" || n.value == "[]mut";
      conflict(loans, id, place, write || exclusive);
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
        return Loan{{place}, exclusive};
      if (ref(id)) {
        if (n.kind == "member" && loans.contains(root) &&
            a.records.contains(a.types[root]) && !loans.at(root).exclusive)
          return loans.at(root);
        error(id, "extracting stored references is unsupported");
      }
      return {};
    }
    std::optional<Loan> result;
    Loans live = loans;
    for (size_t i = n.kind == "call" ? 1 : 0; i < c.size(); ++i) {
      Id arg = c[i];
      auto loan = visit(live, arg);
      if (!loan)
        continue;
      if (n.kind == "construct" || n.kind == "elements") {
        if (n.kind != "construct" || !ref(arg) || loan->exclusive)
          error(arg, "only shared references in local structs are supported");
        if (!result)
          result = Loan{{}, false};
        result->roots.insert(loan->roots.begin(), loan->roots.end());
        live[arg] = *loan;
      }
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
    if (n.kind == "construct")
      return result;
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
      if (n.kind == "match") {
        visit(loans, c[0]);
        for (size_t i = 1; i < c.size(); ++i)
          block(loans, nodes[c[i]].children.back());
      } else if (n.kind == "if" || n.kind == "while") {
        visit(loans, c[0]);
        block(loans, c[1]);
        if (c.size() == 3)
          block(loans, c[2]);
      } else if (n.kind == "unsafe" || n.kind == "scope")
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
        if (visit(loans, c[1]) && !ref(c[1]))
          error(child, "cannot assign a struct containing references");
        visit(loans, c[0], true);
      } else if (!c.empty()) {
        auto origin = visit(loans, c.back());
        if (n.kind == "return" && origin) {
          if (!ref(c.back()))
            error(child, "cannot return a struct containing references");
          // Reborrows always point to earlier bindings, so visit newest
          // first to avoid re-walking shared ancestors.
          auto pending = origin->roots;
          while (!pending.empty()) {
            // Erase the visited projection itself, not just a whole-root place.
            auto newest = std::prev(pending.end());
            auto root = newest->root;
            pending.erase(newest);
            if (ref(root) && loans.contains(root)) {
              const auto &parents = loans.at(root).roots;
              pending.insert(parents.begin(), parents.end());
            } else if (!sources[function].contains(root)) {
              error(child,
                    "reference escapes function outside its declared origins");
              break;
            }
          }
        } else if (origin &&
                   (ref(child) || a.records.contains(a.types[child]))) {
          loans[child] = *origin;
        }
      }
      // Drop dead holders only once outstanding reborrows are also dead.
      for (auto it = loans.end(); it != loans.begin();) {
        --it;
        auto holder = it->first;
        if (last[holder] <= child && !std::ranges::any_of(loans, [&](auto &p) {
              return p.second.keeps(holder);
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
      if (n.kind != "function" && n.kind != "prototype" &&
          n.kind != "trait-check")
        continue;
      std::map<Text, Id> inputs;
      bool explicitOrigins = false;
      for (auto p : n.children) {
        if ((nodes[p].kind == "param" || nodes[p].kind == "mut-param") &&
            a.records.contains(a.types[p]) &&
            std::ranges::any_of(nodes[a.records.at(a.types[p])].children,
                                [&](Id field) { return ref(field); }))
          error(p, "structs containing references are local only");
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
      if (n.kind == "trait-check") {
        auto target = a.declarations[id];
        for (size_t i = 0; i < n.children.size(); ++i) {
          auto param = n.children[i];
          if (nodes[param].kind != "param" && nodes[param].kind != "mut-param")
            break;
          if (sources[id].contains(param) !=
              sources[target].contains(nodes[target].children[i])) {
            error(id, "trait method lifetime origins do not match");
            break;
          }
        }
      }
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
