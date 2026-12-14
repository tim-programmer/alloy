#include "Frontend.h"
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APInt.h>
#include <llvm/Support/SaveAndRestore.h>
#include <optional>
#include <set>
#include <utility>
#include <variant>

namespace alloy {
namespace {
using Float = llvm::APFloat;
using Int = llvm::APInt;
using Array = std::vector<Int>;
using Value = std::variant<Int, Array>;
using Frame = std::map<Id, Value>;
struct Failed {};
class Evaluator {
  const std::vector<Node> &nodes;
  Analysis &a;
  Diagnostics &diag;
  unsigned steps = 0, depth = 0;
  // Set while a break or continue is on its way to the enclosing loop.
  enum class Exit { None, Break, Continue } leaving = Exit::None;
  std::set<Id> active, restricted;

  [[noreturn]] void fail(Id id, Text why) {
    diag.error(nodes[id].span, llvm::StringRef(why));
    throw Failed{};
  }
  unsigned width(Id id, Text t) {
    if (a.enumWidths.contains(t))
      return a.enumWidths.at(t);
    if (t == "bool")
      return 1;
    if (t == "i8" || t == "u8")
      return 8;
    if (t == "i16" || t == "u16")
      return 16;
    if (t == "i32" || t == "u32" || t == "f32")
      return 32;
    if (t == "isize" || t == "usize")
      return a.pointerBits();
    if (t == "i64" || t == "u64" || t == "f64")
      return 64;
    fail(id, "#run supports numeric and boolean values only");
  }
  bool floating(Id id) const {
    return a.types[id] == "f32" || a.types[id] == "f64";
  }
  const llvm::fltSemantics &format(Id id) const {
    return a.types[id] == "f32" ? Float::IEEEsingle() : Float::IEEEdouble();
  }
  // Keep raw bits between operations to preserve the target precision and
  // signed zero independently of the host's floating-point environment.
  Int floatBinary(Id operand, Text op, const Int &x, const Int &y) {
    Float lhs(format(operand), x), rhs(format(operand), y);
    constexpr auto round = Float::rmNearestTiesToEven;
    if (op == "+")
      lhs.add(rhs, round);
    else if (op == "-")
      lhs.subtract(rhs, round);
    else if (op == "*")
      lhs.multiply(rhs, round);
    else if (op == "/")
      lhs.divide(rhs, round);
    else if (op == "==")
      return Int(1, lhs == rhs);
    else if (op == "!=")
      return Int(1, lhs != rhs);
    else if (op == "<")
      return Int(1, lhs < rhs);
    else if (op == ">")
      return Int(1, lhs > rhs);
    else if (op == "<=")
      return Int(1, lhs <= rhs);
    else if (op == ">=")
      return Int(1, lhs >= rhs);
    else
      fail(operand, "unsupported floating-point operation");
    return lhs.bitcastToAPInt();
  }
  Int binary(Id id, Text op, Int x, Int y) {
    if (floating(nodes[id].children[0]))
      return floatBinary(nodes[id].children[0], op, x, y);
    bool sign = a.types[nodes[id].children[0]].starts_with('i');
    if (op == "&")
      return x & y;
    if (op == "|")
      return x | y;
    if (op == "^")
      return x ^ y;
    if (op == "<<<" || op == ">>>") {
      // Widths are powers of two, so negative counts wrap correctly as well.
      unsigned amount = y.getZExtValue() % x.getBitWidth();
      return op == "<<<" ? x.rotl(amount) : x.rotr(amount);
    }
    if (op == "<<" || op == ">>") {
      if (y.uge(x.getBitWidth()))
        fail(id, "shift count out of range");
      auto amount = y.getZExtValue();
      if (op == "<<")
        return x.shl(amount);
      return sign ? x.ashr(amount) : x.lshr(amount);
    }
    bool overflow = false;
    if (op == "+")
      x = sign ? x.sadd_ov(y, overflow) : x.uadd_ov(y, overflow);
    else if (op == "-")
      x = sign ? x.ssub_ov(y, overflow) : x.usub_ov(y, overflow);
    else if (op == "*")
      x = sign ? x.smul_ov(y, overflow) : x.umul_ov(y, overflow);
    else if (op == "/" || op == "%") {
      if (y.isZero() || (sign && x.isMinSignedValue() && y.isAllOnes()))
        fail(id, "invalid compile-time division or remainder");
      if (op == "/")
        return sign ? x.sdiv(y) : x.udiv(y);
      return sign ? x.srem(y) : x.urem(y);
    } else if (op == "==")
      return Int(1, x == y);
    else if (op == "!=")
      return Int(1, x != y);
    else if (op == "<")
      return Int(1, sign ? x.slt(y) : x.ult(y));
    else if (op == ">")
      return Int(1, sign ? x.sgt(y) : x.ugt(y));
    else if (op == "<=")
      return Int(1, sign ? x.sle(y) : x.ule(y));
    else if (op == ">=")
      return Int(1, sign ? x.sge(y) : x.uge(y));
    else if (op == "&&" || op == "||")
      return y;
    else
      fail(id, "unsupported #run operator");
    if (overflow)
      fail(id, "compile-time integer overflow");
    return x;
  }
  void remember(Id id, const Value &value) {
    if (auto number = std::get_if<Int>(&value))
      a.computed[id] = number->getZExtValue();
    else {
      auto &bits = a.tables[id];
      bits.clear();
      for (auto &element : std::get<Array>(value))
        bits.push_back(element.getZExtValue());
    }
  }
  Value compute(Id id) {
    if (!active.insert(id).second)
      fail(id, "cyclic compile-time dependency");
    Frame frame;
    auto value = eval(frame, nodes[id].children[0]);
    active.erase(id);
    remember(id, value);
    return value;
  }
  Int expr(Frame &frame, Id id) {
    auto value = eval(frame, id);
    if (!std::holds_alternative<Int>(value))
      fail(id, "expected scalar compile-time expression");
    return std::get<Int>(std::move(value));
  }
  size_t index(Frame &frame, Id id, size_t count) {
    auto offset = expr(frame, id).getZExtValue();
    if (offset >= count)
      fail(id, "compile-time array index out of bounds");
    return offset;
  }
  void chargeArray(Id id, size_t count) {
    if (count > 100000 - steps)
      fail(id, "#run evaluation limit exceeded");
    steps += count;
  }
  void charge(Id id) {
    if (++steps > 100000 || depth >= 256)
      fail(id, "#run evaluation limit exceeded");
  }
  Value eval(Frame &frame, Id id) {
    charge(id);
    llvm::SaveAndRestore guard(depth, depth + 1);
    auto &n = nodes[id];
    auto &c = n.children;
    auto op = n.value;
    bool array = a.types[id] == "[]<fixed>";
    auto bits = array
                    ? width(id, a.shapes[a.shapes[a.typeIds[id]].element].name)
                    : width(id, a.types[id]);
    if (a.computed.contains(id))
      return Int(bits, a.computed.at(id));
    if (a.tables.contains(id)) {
      chargeArray(id, a.tables.at(id).size());
      Array values;
      for (auto item : a.tables.at(id))
        values.emplace_back(bits, item);
      return values;
    }
    if (n.kind == "widen")
      return expr(frame, c[1]).zextOrTrunc(bits);
    if (n.kind == "repeat") {
      auto count = a.shapes[a.typeIds[id]].length;
      chargeArray(id, count);
      return Array(count, expr(frame, c[0]));
    }
    if (n.kind == "elements") {
      Array values;
      for (auto child : c)
        values.push_back(expr(frame, child));
      return values;
    }
    if (n.kind == "index" || (n.kind == "member" && op == "len")) {
      if (a.types[c[0]] != "[]<fixed>")
        fail(id, "expected fixed compile-time array");
      auto get = [&](const Value &base) {
        auto &items = std::get<Array>(base);
        if (n.kind == "member")
          return Int(bits, items.size());
        return items[index(frame, c[1], items.size())];
      };
      if (nodes[c[0]].kind == "name" && frame.contains(a.declarations[c[0]]))
        return get(frame.at(a.declarations[c[0]]));
      Id init = c[0];
      if (nodes[init].kind == "name" &&
          nodes[a.declarations[init]].kind == "constant")
        init = nodes[a.declarations[init]].children.back();
      if (auto table = a.tables.find(init); table != a.tables.end()) {
        const auto &items = table->second;
        if (n.kind == "member")
          return Int(bits, items.size());
        return Int(bits, items[index(frame, c[1], items.size())]);
      }
      return get(eval(frame, c[0]));
    }
    if (n.kind == "literal") {
      if (floating(id)) {
        if (op.ends_with('f'))
          op.remove_suffix(1);
        return Float(format(id), llvm::StringRef(op)).bitcastToAPInt();
      }
      if (bits == 1)
        return Int(1, op == "true");
      bool hex = op.starts_with("0x");
      if (hex)
        op.remove_prefix(2);
      return Int(bits, llvm::StringRef(op), hex ? 16 : 10);
    }
    if (n.kind == "name") {
      Id decl = a.declarations[id];
      if (frame.contains(decl)) {
        if (auto items = std::get_if<Array>(&frame.at(decl)))
          chargeArray(id, items->size());
        return frame.at(decl);
      }
      if (nodes[decl].kind == "constant")
        return eval(frame, nodes[decl].children.back());
      fail(id, "#run cannot capture runtime values");
    }
    if (n.kind == "dyn" || a.dynamicCalls.contains(id))
      fail(id, "dynamic dispatch requires runtime execution");
    if (n.kind == "exchange")
      fail(id, "#exchange requires runtime execution");
    if (n.kind == "call") {
      auto &fn = nodes[a.declarations[c[0]]];
      if (restricted.contains(a.declarations[c[0]]))
        fail(id, "unsafe function during #run");
      if (fn.kind != "function")
        fail(id, "foreign call during #run");
      Frame args;
      for (size_t i = 1; i < c.size(); ++i)
        args.emplace(fn.children[i - 1], eval(frame, c[i]));
      if (auto result = block(args, fn.children.back()))
        return std::move(*result);
      fail(id, "missing compile-time result");
    }
    if (n.kind == "binary") {
      auto x = expr(frame, c[0]);
      if ((op == "&&" && x.isZero()) || (op == "||" && !x.isZero()))
        return x;
      return binary(id, op, x, expr(frame, c[1]));
    }
    if (n.kind == "unary") {
      if (op == "#run")
        return compute(id);
      if (op == "!" || op == "~")
        return ~expr(frame, c[0]);
      if (op == "-") {
        auto x = expr(frame, c[0]);
        if (floating(id)) {
          x.flipBit(bits - 1);
          return x;
        }
        if (nodes[c[0]].kind != "literal" && x.isMinSignedValue())
          fail(id, "compile-time integer overflow");
        return -x;
      }
    }
    fail(id, "unsupported or unsafe #run expression");
  }
  // Runs the body of a loop once. Returns false if the loop has ended.
  bool repeat(Frame &frame, Id body, std::optional<Value> &result) {
    result = block(frame, body);
    return std::exchange(leaving, Exit::None) != Exit::Break && !result;
  }
  std::optional<Value> block(Frame &frame, Id id) {
    for (Id child : nodes[id].children) {
      if (leaving != Exit::None)
        break;
      auto &n = nodes[child];
      auto &c = n.children;
      if (n.kind == "return" && !c.empty())
        return eval(frame, c[0]);
      if (n.kind == "binding" || n.kind == "mut" || n.kind == "constant")
        frame.insert_or_assign(child, eval(frame, c.back()));
      else if (n.kind == "assign") {
        auto &lhs = nodes[c[0]];
        bool indexed = lhs.kind == "index";
        Id base = indexed ? lhs.children[0] : c[0];
        auto dest = a.declarations[base];
        if (nodes[base].kind != "name" || !frame.contains(dest))
          fail(child, "#run assignment requires a local");
        auto &storage = frame.at(dest);
        if (!indexed && n.value == "=") {
          storage = eval(frame, c[1]);
          continue;
        }
        Int *slot;
        if (indexed) {
          if (!std::holds_alternative<Array>(storage))
            fail(child, "expected fixed compile-time array");
          auto &items = std::get<Array>(storage);
          slot = &items[index(frame, lhs.children[1], items.size())];
        } else
          slot = &std::get<Int>(storage);
        auto rhs = expr(frame, c[1]);
        *slot = n.value == "="
                    ? rhs
                    : binary(child, n.value.substr(0, n.value.size() - 1),
                             *slot, rhs);
      } else if (n.kind == "scope") {
        if (auto result = block(frame, c.front()))
          return result;
      } else if (n.kind == "if") {
        auto branch = expr(frame, c[0]).isZero() ? 2u : 1u;
        if (branch < c.size())
          if (auto result = block(frame, c[branch]))
            return result;
      } else if (n.kind == "while") {
        std::optional<Value> result;
        while (!expr(frame, c[0]).isZero() && repeat(frame, c[1], result))
          ;
        if (result)
          return result;
      } else if (n.kind == "for") {
        if (nodes[c[1]].kind != "range")
          fail(child, "#run supports loops over ranges only");
        auto &range = nodes[c[1]].children;
        auto i = expr(frame, range[0]), end = expr(frame, range[1]);
        bool sign = a.types[c[0]].starts_with('i');
        std::optional<Value> result;
        for (; sign ? i.slt(end) : i.ult(end); ++i) {
          charge(child);
          frame.insert_or_assign(c[0], i);
          if (!repeat(frame, c[2], result))
            break;
        }
        if (result)
          return result;
      } else if (n.kind == "trap") {
        fail(child, decodeString(n.value));
      } else if (n.kind == "break" || n.kind == "continue") {
        leaving = n.kind == "break" ? Exit::Break : Exit::Continue;
      } else
        fail(child, "unsupported or unsafe #run statement");
    }
    return {};
  }

public:
  Evaluator(const Tree &tree, Analysis &a, Diagnostics &diag)
      : nodes(tree.nodes), a(a), diag(diag) {}
  void run() {
    for (auto &n : nodes)
      if (n.kind == "unsafe")
        restricted.insert(n.children[0]);
    for (Id id = 0; id < nodes.size(); ++id) {
      if (nodes[id].kind == "static-assert") {
        Frame frame;
        steps = 0;
        if (expr(frame, nodes[id].children.front()).isZero())
          fail(id, "compile-time assertion failed");
      }
      if (nodes[id].kind == "constant" && a.types[id] != "[]" &&
          a.types[id] != "*" && a.types[id] != "*mut") {
        Frame frame;
        steps = 0;
        Id init = nodes[id].children.back();
        if (!a.tables.contains(init) && !a.computed.contains(init))
          remember(init, eval(frame, init));
      }
      if (nodes[id].kind == "repeat" && a.types[id] == "[]<fixed>" &&
          !a.cases.contains(nodes[id].children.front())) {
        Frame frame;
        steps = 0;
        remember(id, eval(frame, id));
      }
      if (nodes[id].kind == "unary" && nodes[id].value == "#run" &&
          !a.computed.contains(id) && !a.tables.contains(id)) {
        steps = 0;
        (void)compute(id);
      }
    }
  }
};
} // namespace
void evaluate(const Tree &tree, Analysis &a, Diagnostics &diag) {
  try {
    Evaluator(tree, a, diag).run();
  } catch (Failed &) {
  }
}
} // namespace alloy
