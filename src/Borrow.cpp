#include "Frontend.h"
#include <algorithm>
#include <charconv>
#include <optional>
#include <set>

namespace alloy {
namespace {
// Each path component is a field or a half-open index range. A prefix
// overlaps all of its descendants, including an entire nested array.
struct Projection {
  Text field;
  uint64_t begin = 0, end = UINT64_MAX;
  auto operator<=>(const Projection &) const = default;
};
struct Place {
  Id root;
  std::vector<Projection> path;
  Place(Id root) : root(root) {}
  auto operator<=>(const Place &) const = default;
  // Whether all of the other place is part of this one.
  bool covers(const Place &other) const {
    if (root != other.root || path.size() > other.path.size())
      return false;
    for (size_t i = 0; i < path.size(); ++i)
      if (path[i].field != other.path[i].field ||
          path[i].begin > other.path[i].begin ||
          path[i].end < other.path[i].end)
        return false;
    return true;
  }
  bool overlaps(const Place &other) const {
    if (root != other.root)
      return false;
    for (size_t i = 0; i < std::min(path.size(), other.path.size()); ++i) {
      auto &x = path[i], &y = other.path[i];
      if (x.field.empty() != y.field.empty())
        return true;
      if (x.field != y.field || x.end <= y.begin || y.end <= x.begin)
        return false;
    }
    return true;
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
  const Tree &tree;
  const std::vector<Node> &nodes;
  const Analysis &a;
  Diagnostics &diag;

  std::map<Id, std::set<Id>> sources;
  std::set<Id> globals;
  Id function = 0;

  bool ref(Id id) const {
    return dynamicRef(a.types[id]) || a.types[id] == "&" ||
           a.types[id] == "&mut" || a.types[id] == "[]" ||
           a.types[id] == "[]mut";
  }
  // Data that nothing can change or release: immutable module values and
  // string literals. Borrows of it are always valid.
  bool permanent(Id root) const {
    auto kind = nodes[root].kind;
    return kind == "literal" || ((kind == "binding" || kind == "constant") &&
                                 globals.contains(root));
  }
  // Whether a reference that borrowed `home` at first may hold `loan` as well.
  // What it borrows never grows, so it is the same on every path and in every
  // round of a loop.
  bool returns(const Loans &loans, Id holder, const Loan &loan) const {
    if (loan.exclusive)
      return false;
    auto home = loans.find(holder);
    auto pending = loan.roots;
    while (!pending.empty()) {
      auto place = *std::prev(pending.end());
      pending.erase(std::prev(pending.end()));
      if (permanent(place.root) || place.root == holder)
        continue;
      if (home != loans.end() &&
          std::ranges::any_of(home->second.roots,
                              [&](auto &p) { return p.covers(place); }))
        continue;
      // Through another shared reference, it borrows what that one does.
      auto via = loans.find(place.root);
      if (!ref(place.root) || via == loans.end() || via->second.exclusive)
        return false;
      pending.insert(via->second.roots.begin(), via->second.roots.end());
    }
    return true;
  }
  void error(Id id, Text msg) {
    if (!inferring)
      diag.error(nodes[id].span, llvm::StringRef(msg));
  }

  // Build statement-level control flow backwards. The continuation of a
  // loop body is its condition, and returns have no successor.
  using Set = std::set<Id>;
  std::map<Id, Set> live, predecessors, callers;
  // The match statement that binds a payload. Others bind themselves.
  std::map<Id, Id> introduced;
  Set pinned, inferred;
  // Functions that return a reference or slice without reference inputs.
  Set unborrowed;
  bool inferring = false;
  void uses(Id id, Id statement) {
    auto &n = nodes[id];
    if (n.kind == "name") {
      auto decl = a.declarations[id];
      if (ref(decl) || a.records.contains(a.types[decl]))
        live[statement].insert(decl);
    }
    if (n.kind == "call" && !a.cases.contains(id) &&
        !a.pointerCalls.contains(id))
      callers[a.declarations[n.children.front()]].insert(function);
    for (auto child : n.children)
      uses(child, statement);
  }
  struct Loop {
    Id again, after;
  };
  std::vector<Loop> loops;
  // Where the block of a deferred call can continue after it, other than by
  // returning.
  std::map<Id, Set> exits;
  Id flow(Id body, Id next = 0) {
    auto &items = nodes[body].children;
    Set leaving{next};
    if (!loops.empty())
      leaving.insert({loops.back().again, loops.back().after});
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
      auto id = *it;
      auto &n = nodes[id];
      auto &c = n.children;
      auto link = [&](Id from, Id to) {
        if (to)
          predecessors[to].insert(from);
      };
      auto edge = [&](Id to) { link(id, to); };
      if (n.kind == "while") {
        uses(c[0], id);
        loops.push_back({id, next});
        edge(flow(c[1], id));
        loops.pop_back();
        edge(next);
      } else if (n.kind == "for") {
        // Every iteration starts at the loop variable, after the source.
        uses(c[1], id);
        loops.push_back({c[0], next});
        link(c[0], flow(c[2], c[0]));
        loops.pop_back();
        link(c[0], next);
        edge(c[0]);
      } else if (n.kind == "break" || n.kind == "continue") {
        edge(n.kind == "break" ? loops.back().after : loops.back().again);
      } else if (n.kind == "if") {
        uses(c[0], id);
        edge(flow(c[1], next));
        edge(c.size() == 3 ? flow(c[2], next) : next);
      } else if (n.kind == "match") {
        uses(c[0], id);
        for (size_t i = 1; i < c.size(); ++i) {
          auto &arm = nodes[c[i]].children;
          if (arm.size() == 2)
            introduced[arm.front()] = id;
          edge(flow(arm.back(), next));
        }
      } else if (n.kind == "unsafe" || n.kind == "scope" ||
                 n.kind == "critical")
        edge(flow(c[0], next));
      else {
        if (n.kind == "defer")
          exits[id] = leaving;
        uses(id, id);
        if (n.kind != "return" && n.kind != "trap")
          edge(next);
      }
      next = id;
    }
    return next;
  }
  void liveness() {
    std::vector<std::pair<Id, Id>> work;
    for (auto &[stmt, holders] : live)
      for (auto holder : holders)
        work.emplace_back(stmt, holder);
    while (!work.empty()) {
      auto [stmt, holder] = work.back();
      work.pop_back();
      auto arm = introduced.find(holder);
      auto start = arm == introduced.end() ? holder : arm->second;
      for (auto prev : predecessors[stmt])
        if (prev != start && live[prev].insert(holder).second)
          work.emplace_back(prev, holder);
    }
    predecessors.clear();
  }
  void prune(Loans &loans, Id stmt) { prune(loans, Set{stmt}); }
  // Keeps what is needed at one of the statements or later.
  void prune(Loans &loans, const Set &stmts) {
    auto alive = [&](Id holder) {
      return std::ranges::any_of(
          stmts, [&](Id stmt) { return live[stmt].contains(holder); });
    };
    // Reborrows refer to earlier bindings. Retain their parents even
    // when the original name has no further syntactic uses.
    Set needed;
    for (auto it = loans.end(); it != loans.begin();) {
      --it;
      auto holder = it->first;
      if (pinned.contains(holder) || alive(holder) || needed.contains(holder)) {
        for (auto &place : it->second.roots)
          needed.insert(place.root);
      } else
        it = loans.erase(it);
    }
  }
  // Protected state that a function can reach through its own code, the
  // functions it calls and the destructors of values it may release. Nested
  // critical sections do not exclude each other, so a call must not reach
  // state that the caller is still borrowing.
  std::map<Id, Set> reaches;
  void reach(Id id, Set &state, Set &calls, bool assigned = false) const {
    auto &n = nodes[id];
    // size_of and the like only name a type.
    if (n.kind == "query")
      return;
    if (n.kind == "name" && nodes[a.declarations[id]].kind == "protected")
      state.insert(a.declarations[id]);
    callTargets(tree, a, id, calls);
    // Nothing moves out of a field, an element or a dereference, so only
    // assigning to one destroys a value there.
    bool place = n.kind == "member" || n.kind == "index" || n.kind == "slice" ||
                 (n.kind == "unary" && n.value == "*");
    if (!place || assigned)
      dropTargets(tree, a, a.typeIds[id], calls);
    for (auto child : n.children)
      reach(child, state, calls,
            n.kind == "assign" && child == n.children.front());
  }
  void reachability() {
    if (std::ranges::none_of(nodes,
                             [](auto &n) { return n.kind == "protected"; }))
      return;
    std::map<Id, Set> calls;
    for (Id id = 0; id < nodes.size(); ++id)
      if (nodes[id].kind == "function")
        reach(id, reaches[id], calls[id]);
    for (bool changed = true; changed;) {
      changed = false;
      for (auto &[fn, targets] : calls) {
        auto before = reaches[fn].size();
        for (auto target : targets)
          if (target != fn)
            if (auto it = reaches.find(target); it != reaches.end())
              reaches[fn].insert(it->second.begin(), it->second.end());
        changed |= reaches[fn].size() != before;
      }
    }
  }
  void exclude(const Loans &loans, Id site, const Set &calls, Text message) {
    if (inferring || reaches.empty())
      return;
    for (auto target : calls)
      if (auto it = reaches.find(target); it != reaches.end())
        for (auto &[holder, loan] : loans)
          for (auto &place : loan.roots)
            if (it->second.contains(place.root)) {
              error(site, message);
              return;
            }
  }
  void owners(Id id, Set &out) const {
    dropTargets(tree, a, a.typeIds[id], out);
    for (auto child : nodes[id].children)
      owners(child, out);
  }
  void conflict(const Loans &loans, Id id, const Place &place, bool write) {
    if (inferring)
      return;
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
    auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(),
                                     value, hex ? 16 : 10);
    return ec == std::errc{} && ptr == text.data() + text.size() ? value
                                                                 : fallback;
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
        p.path.push_back({n.value});
      if (n.kind == "slice") {
        p.path.push_back(
            {{}, bound(n.children[1], 0), bound(n.children[2], UINT64_MAX)});
        // Subsequent indices are relative to this slice.
        break;
      }
      if (n.kind == "index") {
        auto index = bound(n.children[1], UINT64_MAX);
        if (index == UINT64_MAX)
          p.path.push_back({{}});
        else
          p.path.push_back({{}, index, index + 1});
      }
    }
    return p;
  }
  void checkCall(const Loans &loans, Id id) {
    if (reaches.empty())
      return;
    Set calls;
    callTargets(tree, a, id, calls);
    exclude(loans, id, calls,
            "call can reach protected state that is still "
            "borrowed");
  }
  std::optional<Loan> visit(Loans &loans, Id id, bool write = false) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (a.cases.contains(id)) {
      if (a.cases.at(id).payload)
        visit(loans, c.back());
      return {};
    }
    if (n.kind == "dyn")
      return visit(loans, c[0]);
    if (a.dynamicCalls.contains(id)) {
      Loans live = loans;
      auto receiver = nodes[c[0]].children[0];
      if (auto loan = visit(live, receiver))
        live[receiver] = *loan;
      for (size_t i = 1; i < c.size(); ++i)
        visit(live, c[i]);
      checkCall(live, id);
      return {};
    }
    if (a.pointerCalls.contains(id)) {
      Loans live = loans;
      for (auto child : c)
        if (auto loan = visit(live, child))
          live[child] = *loan;
      checkCall(live, id);
      return {};
    }
    if (n.kind == "metadata") {
      visit(loans, c[1]);
      if (ref(id))
        return Loan{{id}, false};
      return {};
    }
    // An array repeats constants, which borrow nothing.
    if (n.kind == "query" || n.kind == "repeat" || a.addresses.contains(id))
      return {};
    // The raw pointer borrows nothing. Whoever made it vouches for its use.
    if (n.kind == "raw-cast") {
      visit(loans, c[1]);
      return {};
    }
    if (n.kind == "literal" && ref(id))
      return Loan{{id}, false};
    // A copy holds no borrows. It only reads a variable, where a move writes.
    if (n.kind == "builtin" && n.value == "copy") {
      Id from = c[0];
      while (nodes[from].kind == "unary" && nodes[from].value == "#unsafe")
        from = nodes[from].children[0];
      if (nodes[from].kind == "name")
        conflict(loans, from, a.declarations[from], false);
      else
        visit(loans, from);
      return {};
    }
    if (n.kind == "name") {
      auto decl = a.declarations[id];
      auto t = a.types[id];
      bool moving = a.records.contains(t) || a.sums.contains(t) ||
                    t == "[]<fixed>" || t == "&mut dyn" || t == "&mut" ||
                    t == "[]mut";
      conflict(loans, id, decl, write || moving);
      if (loans.contains(decl))
        return loans.at(decl);
      if (ref(id)) {
        return Loan{{decl}, t == "&mut dyn" || t == "&mut" || t == "[]mut"};
      }
      return {};
    }
    if (n.kind == "unary" && n.value == "#unsafe")
      return visit(loans, c.front(), write);
    // Memory from a raw pointer belongs to nothing that Alloy knows.
    if (n.kind == "slice" &&
        (a.types[c[0]] == "*" || a.types[c[0]] == "*mut")) {
      for (auto child : c)
        visit(loans, child);
      return {};
    }
    if (n.kind == "slice" || n.kind == "member" || n.kind == "index" ||
        n.kind == "unary") {
      if (n.kind == "unary" && (n.value == "!" || n.value == "-" ||
                                n.value == "-%" || n.value == "~")) {
        visit(loans, c[0]);
        return {};
      }
      // Part of an integer is a plain value.
      bool part = a.parts.contains(id);
      bool borrow =
          (n.kind == "slice" && !part) ||
          (n.kind == "unary" && (n.value == "&" || n.value == "&mut"));
      auto place = placeOf(id);
      auto root = place.root;
      if (nodes[root].kind == "call" || nodes[root].kind == "construct" ||
          nodes[root].kind == "elements" || nodes[root].kind == "propagate" ||
          nodes[root].kind == "metadata" || nodes[root].kind == "exchange" ||
          nodes[root].kind == "raw" || nodes[root].kind == "await") {
        visit(loans, root);
        if (borrow)
          error(id, "cannot borrow a temporary");
      } else if (part) {
        // The integer can come from any expression, as in (x + 1).u8[0].
        Id whole = c[0];
        while (nodes[whole].kind == "slice" || nodes[whole].kind == "index" ||
               nodes[whole].kind == "member" || nodes[whole].kind == "unary")
          whole = nodes[whole].children[0];
        if (nodes[whole].kind != "name")
          visit(loans, whole);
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
      if (n.kind == "exchange" || n.kind == "raw")
        live[arg] = *loan;
      else if (n.kind == "call") {
        live[arg] = *loan;
        auto target = a.declarations[c[0]];
        auto param = nodes[target].children[i - 1];
        if (sources[target].contains(param)) {
          if (!result)
            result = Loan{{},
                          a.types[id] == "&mut dyn" || a.types[id] == "&mut" ||
                              a.types[id] == "[]mut"};
          result->roots.insert(loan->roots.begin(), loan->roots.end());
        }
      }
    }
    if (n.kind == "call" || n.kind == "task-op")
      checkCall(live, id);
    if (n.kind == "construct")
      return result;
    if (n.kind == "call" && unborrowed.contains(a.declarations[c[0]]))
      return {};
    if (ref(id)) {
      if (!result)
        error(id, "cannot infer reference origin");
      return result;
    }
    return {};
  }
  void block(Loans loans, Id id) {
    for (Id child : nodes[id].children) {
      if (!loans.empty())
        prune(loans, child);
      if (!loans.empty() && !reaches.empty() && !a.owning.empty()) {
        Set drops;
        owners(child, drops);
        exclude(loans, child, drops,
                "destructor can reach protected state "
                "that is still borrowed");
      }
      auto &n = nodes[child];
      auto &c = n.children;
      if (n.kind == "match") {
        auto loan = visit(loans, c[0]);
        bool borrowed = ref(c[0]);
        if (loan && !borrowed)
          error(child, "cannot match a struct containing references");
        for (size_t i = 1; i < c.size(); ++i) {
          auto inner = loans;
          auto &arm = nodes[c[i]].children;
          if (loan && borrowed && arm.size() == 2)
            inner[arm.front()] = *loan;
          block(inner, arm.back());
        }
      } else if (n.kind == "if" || n.kind == "while") {
        visit(loans, c[0]);
        block(loans, c[1]);
        if (c.size() == 3)
          block(loans, c[2]);
      } else if (n.kind == "for") {
        auto inner = loans;
        // All elements stay borrowed until the loop ends, so the parents of
        // a borrow taken from the loop variable are always known.
        if (auto loan = visit(loans, c[1])) {
          auto element = a.shapes[a.shapes[a.typeIds[c[0]]].element].name;
          if (element.starts_with("&") || element == "[]" || element == "[]mut")
            error(c[1], "nested reference borrowing is unsupported");
          inner[c[0]] = *loan;
          pinned.insert(c[0]);
        }
        block(inner, c[2]);
      } else if (n.kind == "unsafe" || n.kind == "scope" ||
                 n.kind == "critical")
        block(loans, c[0]);
      else if (n.kind == "defer") {
        auto &args = nodes[c.front()].children;
        for (size_t i = 1; i < args.size(); ++i) {
          auto arg = args[i];
          if (auto loan = visit(loans, arg)) {
            loans[arg] = *loan;
            pinned.insert(arg);
          }
        }
        // The call runs when its block ends, after everything in there.
        auto then = loans;
        prune(then, exits[child]);
        checkCall(then, c.front());
      } else if (n.kind == "assign") {
        auto value = visit(loans, c[1]);
        if (ref(c[0])) {
          auto holder = nodes[c[0]].kind == "name" ? a.declarations[c[0]] : 0;
          auto type = a.types[c[0]];
          if ((type != "&" && type != "[]") || !holder ||
              globals.contains(holder))
            error(child, "reference reassignment is unsupported");
          else if (value && !returns(loans, holder, *value))
            error(child, "a reassigned reference can only borrow immutable "
                         "module data or what it borrowed at first");
        } else if (value && !ref(c[1]))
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
            if (permanent(root))
              continue;
            if (ref(root) && loans.contains(root)) {
              const auto &parents = loans.at(root).roots;
              pending.insert(parents.begin(), parents.end());
            } else if (inferring) {
              if (ref(root) && (nodes[root].kind == "param" ||
                                nodes[root].kind == "mut-param"))
                sources[function].insert(root);
            } else if (!sources[function].contains(root)) {
              error(child,
                    unborrowed.contains(function)
                        ? "reference return needs a reference input, immutable "
                          "module data or memory from a raw pointer"
                        : "reference escapes function outside its declared "
                          "origins");
              break;
            }
          }
        } else if (origin &&
                   (ref(child) || a.records.contains(a.types[child]))) {
          loans[child] = *origin;
          // A destructor can read stored borrows even after the last
          // explicit access to the binding.
          if (a.needsDrop(a.typeIds[child]))
            pinned.insert(child);
        }
      }
    }
  }
  // The possible input origins grow monotonically. Recheck callers when
  // a callee gains an origin, including across recursive call cycles.
  void infer() {
    inferring = true;
    Set work = inferred;
    while (!work.empty()) {
      function = *work.begin();
      work.erase(work.begin());
      auto before = sources[function].size();
      block({}, nodes[function].children.back());
      if (sources[function].size() != before)
        for (auto caller : callers[function])
          if (inferred.contains(caller))
            work.insert(caller);
    }
    inferring = false;
  }

public:
  BorrowChecker(const Tree &tree, const Analysis &a, Diagnostics &diag)
      : tree(tree), nodes(tree.nodes), a(a), diag(diag) {}
  void run(Id root) {
    globals.insert(nodes[root].children.begin(), nodes[root].children.end());
    for (auto id : nodes[root].children)
      if (ref(id) && (nodes[id].kind == "binding" || nodes[id].kind == "mut") &&
          nodes[nodes[id].children.back()].kind != "literal" &&
          !a.constants.contains(nodes[id].children.back()))
        error(id, "global references are unsupported");
    for (Id id = 0; id < nodes.size(); ++id) {
      auto &n = nodes[id];
      if (n.kind != "function" && n.kind != "prototype" &&
          n.kind != "trait-check")
        continue;
      if (n.kind == "function") {
        function = id;
        flow(n.children.back());
      }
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
        // Such a function can only return what borrows nothing, which is
        // module data or memory from a raw pointer.
        if (inputs.empty() && n.kind == "function")
          unborrowed.insert(id);
        else if (inputs.empty())
          error(id, "reference return needs one reference input");
        else if (inputs.size() > 1 && n.kind == "function")
          inferred.insert(id);
        else if (inputs.size() > 1)
          error(id, "ambiguous reference result lifetime, specify from(...)");
        else
          sources[id].insert(inputs.begin()->second);
      }
    }
    if (diag.errors)
      return;
    liveness();
    reachability();
    infer();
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
      block({}, body);
      if (inferred.contains(id) && sources[id].empty() && !diag.errors)
        error(id, "cannot infer reference origins, specify from(...)");
    }
  }
};
} // namespace
void checkBorrows(const Tree &tree, const Analysis &analysis,
                  Diagnostics &diag) {
  BorrowChecker(tree, analysis, diag).run(tree.root);
}
} // namespace alloy
