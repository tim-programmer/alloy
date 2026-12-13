#include "Frontend.h"
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APInt.h>
#include <llvm/Support/SaveAndRestore.h>
#include <optional>
#include <set>

namespace alloy {
namespace {
using Float = llvm::APFloat;
using Int = llvm::APInt;
using Frame = std::map<Id, Int>;
struct Failed {};
class Evaluator {
  const std::vector<Node> &nodes;
  Analysis &a;
  Diagnostics &diag;
  unsigned steps = 0, depth = 0;
  std::set<Id> active, restricted;

  [[noreturn]] void fail(Id id, Text why) {
    diag.error(nodes[id].span, llvm::StringRef(why));
    throw Failed{};
  }
  unsigned width(Id id) {
    Text t = a.types[id];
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
  Int compute(Id id) {
    if (a.computed.contains(id))
      return Int(width(id), a.computed.at(id));
    if (!active.insert(id).second)
      fail(id, "cyclic compile-time dependency");
    Frame frame;
    auto value = expr(frame, nodes[id].children.front());
    active.erase(id);
    a.computed[id] = value.getZExtValue();
    return value;
  }
  Int expr(Frame &frame, Id id) {
    if (++steps > 100000 || depth >= 256)
      fail(id, "#run evaluation limit exceeded");
    llvm::SaveAndRestore guard(depth, depth + 1);
    auto &n = nodes[id];
    auto &c = n.children;
    auto op = n.value;
    auto bits = width(id);
    if (a.computed.contains(id))
      return Int(bits, a.computed.at(id));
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
      if (frame.contains(decl))
        return frame.at(decl);
      if (nodes[decl].kind == "constant")
        return expr(frame, nodes[decl].children.back());
      fail(id, "#run cannot capture runtime values");
    }
    if (n.kind == "call") {
      auto &fn = nodes[a.declarations[c[0]]];
      if (restricted.contains(a.declarations[c[0]]))
        fail(id, "unsafe function during #run");
      if (fn.kind != "function")
        fail(id, "foreign call during #run");
      Frame args;
      for (size_t i = 1; i < c.size(); ++i)
        args.emplace(fn.children[i - 1], expr(frame, c[i]));
      if (auto result = block(args, fn.children.back()))
        return *result;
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
  std::optional<Int> block(Frame &frame, Id id) {
    for (Id child : nodes[id].children) {
      auto &n = nodes[child];
      auto &c = n.children;
      if (n.kind == "return" && !c.empty())
        return expr(frame, c[0]);
      if (n.kind == "binding" || n.kind == "mut" || n.kind == "constant")
        frame.insert_or_assign(child, expr(frame, c.back()));
      else if (n.kind == "assign") {
        auto dest = a.declarations[c[0]];
        if (nodes[c[0]].kind != "name" || !frame.contains(dest))
          fail(child, "#run assignment requires a local");
        auto rhs = expr(frame, c[1]);
        auto &slot = frame.at(dest);
        slot = n.value == "="
                   ? rhs
                   : binary(child, n.value.substr(0, n.value.size() - 1), slot,
                            rhs);
      } else if (n.kind == "if") {
        auto branch = expr(frame, c[0]).isZero() ? 2u : 1u;
        if (branch < c.size())
          if (auto result = block(frame, c[branch]))
            return result;
      } else if (n.kind == "while") {
        while (!expr(frame, c[0]).isZero())
          if (auto result = block(frame, c[1]))
            return result;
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
        a.computed[init] = expr(frame, init).getZExtValue();
      }
      if (nodes[id].kind == "unary" && nodes[id].value == "#run") {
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
