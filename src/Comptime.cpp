#include "Frontend.h"
#include <algorithm>
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/APSInt.h>
#include <llvm/Support/SaveAndRestore.h>
#include <optional>
#include <set>
#include <utility>

namespace alloy {
namespace {
using Float = llvm::APFloat;
using Int = llvm::APInt;
using Value = Folded;
using Frame = std::map<Id, Value>;
struct Failed {};
// Thrown by ? to return an absence or error from the enclosing function.
struct Propagated {
  Value value;
};
class Evaluator {
  const Tree &tree;
  const std::vector<Node> &nodes;
  Analysis &a;
  Diagnostics &diag;
  unsigned steps = 0, depth = 0;
  // Set while a break or continue is on its way to the enclosing loop.
  enum class Exit { None, Break, Continue } leaving = Exit::None;
  std::set<Id> active;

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
    fail(id, "#run supports numbers, booleans, enums and null, and structs, "
             "unions and "
             "arrays of them");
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
    if (op == "+%")
      return x + y;
    if (op == "-%")
      return x - y;
    if (op == "*%")
      return x * y;
    if (op == "+|")
      return sign ? x.sadd_sat(y) : x.uadd_sat(y);
    if (op == "-|")
      return sign ? x.ssub_sat(y) : x.usub_sat(y);
    if (op == "*|")
      return sign ? x.smul_sat(y) : x.umul_sat(y);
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
  static Value scalar(Int number) { return {Value::Scalar, std::move(number)}; }
  void remember(Id id, Value value) {
    if (value.form == Value::Scalar)
      a.computed[id] = value.number.getZExtValue();
    else if (value.form == Value::Aggregate && a.types[id] == "[]<fixed>" &&
             std::ranges::all_of(value.items, [](auto &item) {
               return item.form == Value::Scalar;
             })) {
      auto &bits = a.tables[id];
      bits.clear();
      for (auto &element : value.items)
        bits.push_back(element.number.getZExtValue());
    } else
      a.statics[id] = std::move(value);
  }
  Value compute(Id id) {
    if (!active.insert(id).second)
      fail(id, "cyclic compile-time dependency");
    Frame frame;
    try {
      auto value = eval(frame, nodes[id].children[0]);
      active.erase(id);
      remember(id, value);
      return value;
    } catch (Propagated &) {
      fail(id, "? cannot return through #run");
    }
  }
  void bindPattern(Frame &frame, Id id, Value value) {
    auto &n = nodes[id];
    if (n.kind == "pattern") {
      frame.insert_or_assign(id, std::move(value));
      return;
    }
    for (size_t i = 0; i < n.children.size(); ++i)
      bindPattern(frame, n.children[i], std::move(value.items.at(i)));
  }
  std::optional<Value> match(Frame &frame, Id id) {
    auto &c = nodes[id].children;
    auto value = eval(frame, c[0]);
    for (auto child : llvm::ArrayRef<Id>(c).drop_front()) {
      auto &arm = nodes[child];
      if (arm.kind == "destructure")
        bindPattern(frame, arm.children.front(), std::move(value));
      else if (arm.kind != "wildcard") {
        auto &variant = a.cases.at(child);
        if (Int(64, variant.tag).trunc(value.number.getBitWidth()) !=
            value.number)
          continue;
        if (variant.payload)
          bindPattern(frame, arm.children.front(),
                      std::move(value.items.at(0)));
      }
      return block(frame, arm.children.back());
    }
    fail(id, "no match arm for this value");
  }
  Int expr(Frame &frame, Id id) {
    auto value = eval(frame, id);
    if (value.form != Value::Scalar)
      fail(id, "expected scalar compile-time expression");
    return std::move(value.number);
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
  static size_t parts(const Value &value) {
    size_t total = 1;
    for (auto &item : value.items)
      total += item.form == Value::Scalar ? 1 : parts(item);
    return total;
  }
  Value copy(Id id, const Value &value) {
    if (value.form != Value::Scalar)
      chargeArray(id, parts(value) - 1);
    return value;
  }
  size_t field(Id id) {
    auto &n = nodes[id];
    auto record = a.records.find(a.types[n.children[0]]);
    if (record == a.records.end())
      fail(id, "expected compile-time struct");
    auto &fields = nodes[record->second].children;
    size_t i = 0;
    while (nodes[fields.at(i)].value != n.value)
      ++i;
    return i;
  }
  // Finds stored values without copying them. Null if there is none.
  Value *stored(Frame &frame, Id id) {
    auto &n = nodes[id];
    if (n.kind == "name") {
      Id decl = a.declarations[id];
      if (auto local = frame.find(decl); local != frame.end())
        return &local->second;
      if (nodes[decl].kind != "constant")
        return nullptr;
      auto value = a.statics.find(nodes[decl].children.back());
      return value == a.statics.end() ? nullptr : &value->second;
    }
    bool indexed = n.kind == "index";
    if ((!indexed && n.kind != "member") || a.computed.contains(id) ||
        a.cases.contains(id) ||
        (indexed && a.types[n.children[0]] != "[]<fixed>"))
      return nullptr;
    auto base = stored(frame, n.children[0]);
    if (!base || (!indexed && a.types[n.children[0]] == "[]<fixed>"))
      return nullptr;
    return &base->items[indexed
                            ? index(frame, n.children[1], base->items.size())
                            : field(id)];
  }
  // The integer that an expression like x.u8[i] selects part of.
  Id whole(Id id) const { return nodes[nodes[id].children[0]].children[0]; }
  unsigned firstBit(Frame &frame, Id id, unsigned width) {
    auto part = a.parts.at(id);
    if (nodes[id].kind == "slice")
      return part.first;
    return index(frame, nodes[id].children[1], width / part.width) * part.width;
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
    if (a.computed.contains(id))
      return scalar(Int(width(id, a.types[id]), a.computed.at(id)));
    if (auto table = a.tables.find(id); table != a.tables.end()) {
      chargeArray(id, table->second.size());
      Value values{Value::Aggregate, Int()};
      auto bits = width(id, a.shapes[a.shapes[a.typeIds[id]].element].name);
      for (auto item : table->second)
        values.items.push_back(scalar(Int(bits, item)));
      return values;
    }
    if (auto value = a.statics.find(id); value != a.statics.end())
      return copy(id, value->second);
    if (auto variant = a.cases.find(id); variant != a.cases.end()) {
      Value value{Value::Variant, Int(8, variant->second.tag)};
      if (variant->second.payload)
        value.items.push_back(eval(frame, c.back()));
      return value;
    }
    if (n.kind == "repeat") {
      auto count = a.shapes[a.typeIds[id]].length;
      chargeArray(id, count);
      return {Value::Aggregate, Int(), std::vector(count, eval(frame, c[0]))};
    }
    if (n.kind == "elements" || n.kind == "construct") {
      // Its destructor could never run, or would run once for each copy.
      if (a.destructors.contains(a.types[id]))
        fail(id, "a value with a destructor cannot be created at compile time");
      Value values{Value::Aggregate, Int()};
      for (auto child : c)
        values.items.push_back(eval(frame, child));
      return values;
    }
    if (auto part = a.parts.find(id); part != a.parts.end()) {
      auto value = expr(frame, whole(id));
      auto first = firstBit(frame, id, value.getBitWidth());
      return scalar(value.extractBits(part->second.width, first)
                        .zextOrTrunc(width(id, a.types[id])));
    }
    if (n.kind == "member" && op == "len" && a.types[c[0]] == "[]<fixed>")
      return scalar(
          Int(width(id, a.types[id]), a.shapes[a.typeIds[c[0]]].length));
    if (n.kind == "index" || n.kind == "member") {
      if (n.kind == "index" && a.types[c[0]] != "[]<fixed>")
        fail(id, "expected fixed compile-time array");
      if (auto value = stored(frame, id))
        return copy(id, *value);
      Id init = c[0];
      if (nodes[init].kind == "name" &&
          nodes[a.declarations[init]].kind == "constant")
        init = nodes[a.declarations[init]].children.back();
      if (auto table = a.tables.find(init); table != a.tables.end())
        return scalar(
            Int(width(id, a.types[id]),
                table->second[index(frame, c[1], table->second.size())]));
      auto base = eval(frame, c[0]);
      return std::move(
          base.items[n.kind == "index" ? index(frame, c[1], base.items.size())
                                       : field(id)]);
    }
    if (n.kind == "widen") {
      auto value = expr(frame, c[1]);
      auto bits = width(id, a.types[id]);
      bool sign = a.types[c[1]].starts_with('i');
      if (floating(id)) {
        bool exact;
        Float out =
            floating(c[1]) ? Float(format(c[1]), value) : Float(format(id));
        if (floating(c[1]))
          out.convert(format(id), Float::rmNearestTiesToEven, &exact);
        else
          out.convertFromAPInt(value, sign, Float::rmNearestTiesToEven);
        return scalar(out.bitcastToAPInt());
      }
      return scalar(sign ? value.sextOrTrunc(bits) : value.zextOrTrunc(bits));
    }
    if (n.kind == "builtin" && op == "copy")
      return eval(frame, c[0]);
    if (n.kind == "builtin" && op == "leading_zeros")
      return scalar(
          Int(width(id, a.types[id]), expr(frame, c[0]).countl_zero()));
    if (n.kind == "builtin") {
      Float value(format(id), expr(frame, c[0]));
      value.roundToIntegral(n.value == "floor"   ? Float::rmTowardNegative
                            : n.value == "ceil"  ? Float::rmTowardPositive
                            : n.value == "round" ? Float::rmNearestTiesToAway
                                                 : Float::rmTowardZero);
      return scalar(value.bitcastToAPInt());
    }
    if (n.kind == "wrap") {
      auto value = expr(frame, c[1]);
      auto bits = width(id, a.types[id]);
      return scalar(a.types[c[1]].starts_with('i') ? value.sextOrTrunc(bits)
                                                   : value.zextOrTrunc(bits));
    }
    if (n.kind == "narrow" && floating(c[1])) {
      Float value(format(c[1]), expr(frame, c[1]));
      llvm::APSInt out(width(id, a.types[id]), a.types[id].starts_with('u'));
      bool exact;
      if (value.isNaN())
        fail(id, "cannot narrow NaN to an integer");
      if (value.convertToInteger(out, Float::rmTowardZero, &exact) ==
          Float::opInvalidOp)
        fail(id, "value is out of range for " + std::string(a.types[id]));
      // Negative zero is zero, although it is not an exact conversion.
      if (!value.isInteger())
        fail(id, "value has a fraction, which trunc can drop");
      return scalar(out);
    }
    if (n.kind == "narrow") {
      auto value = expr(frame, c[1]);
      auto from = a.types[c[1]], to = a.types[id];
      auto bits = width(id, to);
      if (bits > value.getBitWidth())
        value = from.starts_with('i') ? value.sext(bits) : value.zext(bits);
      if (from.starts_with('i') && to.starts_with('i')
              ? value.getSignificantBits() > bits
              : value.ugt(narrowLimit(from, value.getBitWidth(), to, bits)))
        fail(id, "value does not fit in narrower type");
      return scalar(value.zextOrTrunc(bits));
    }
    if (n.kind == "literal" && n.value == "null")
      return scalar(Int(a.pointerBits(), 0));
    if (n.kind == "literal") {
      auto bits = width(id, a.types[id]);
      if (floating(id)) {
        if (op.ends_with('f'))
          op.remove_suffix(1);
        return scalar(Float(format(id), llvm::StringRef(op)).bitcastToAPInt());
      }
      if (bits == 1)
        return scalar(Int(1, op == "true"));
      bool hex = op.starts_with("0x");
      if (hex)
        op.remove_prefix(2);
      return scalar(Int(bits, llvm::StringRef(op), hex ? 16 : 10));
    }
    if (n.kind == "name") {
      Id decl = a.declarations[id];
      if (frame.contains(decl))
        return copy(id, frame.at(decl));
      if (fixed(decl))
        return eval(frame, nodes[decl].children.back());
      fail(id, "#run cannot capture runtime values");
    }
    if (a.addresses.contains(id))
      fail(id, "the address of a function is only known when linking");
    if (n.kind == "dyn" || a.dynamicCalls.contains(id))
      fail(id, "dynamic dispatch requires runtime execution");
    if (n.kind == "exchange")
      fail(id, "#exchange requires runtime execution");
    if (n.kind == "call") {
      auto &fn = nodes[a.declarations[c[0]]];
      if (fn.kind != "function")
        fail(id, "foreign call during #run");
      Frame args;
      for (size_t i = 1; i < c.size(); ++i)
        args.emplace(fn.children[i - 1], eval(frame, c[i]));
      try {
        if (auto result = block(args, fn.children.back()))
          return std::move(*result);
      } catch (Propagated &early) {
        return std::move(early.value);
      }
      fail(id, "missing compile-time result");
    }
    if (n.kind == "propagate") {
      auto value = eval(frame, c[0]);
      auto &cases = a.sums.at(a.types[c[0]]);
      auto &good = cases.at(cases.contains("Some") ? "Some" : "Ok");
      if (value.number != good.tag)
        throw Propagated{std::move(value)};
      return std::move(value.items.at(0));
    }
    if (n.kind == "binary") {
      auto x = expr(frame, c[0]);
      if ((op == "&&" && x.isZero()) || (op == "||" && !x.isZero()))
        return scalar(x);
      return scalar(binary(id, op, x, expr(frame, c[1])));
    }
    if (n.kind == "unary") {
      if (op == "#run")
        return compute(id);
      // The evaluator rejects what is unsafe in an #unsafe function, so such
      // a call can only break a rule of that function.
      if (op == "#unsafe" && nodes[c[0]].kind == "call" &&
          nodes[a.declarations[nodes[c[0]].children[0]]].kind == "function")
        return eval(frame, c[0]);
      if (op == "!" || op == "~")
        return scalar(~expr(frame, c[0]));
      if (op == "-%")
        return scalar(-expr(frame, c[0]));
      if (op == "-") {
        auto x = expr(frame, c[0]);
        if (floating(id)) {
          x.flipBit(x.getBitWidth() - 1);
          return scalar(x);
        }
        if (nodes[c[0]].kind != "literal" && x.isMinSignedValue())
          fail(id, "compile-time integer overflow");
        return scalar(-x);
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
        auto part = a.parts.find(c[0]);
        bool partial = part != a.parts.end();
        Id target = partial ? whole(c[0]) : c[0], root = target;
        while (nodes[root].kind == "index" || nodes[root].kind == "member")
          root = nodes[root].children[0];
        if (nodes[root].kind != "name" || !frame.contains(a.declarations[root]))
          fail(child, "#run assignment requires a local");
        auto slot = stored(frame, target);
        if (!slot)
          fail(child, "expected fixed compile-time array");
        unsigned first =
            partial ? firstBit(frame, c[0], slot->number.getBitWidth()) : 0;
        auto rhs = eval(frame, c[1]);
        if (n.value != "=") {
          auto old = partial
                         ? slot->number.extractBits(part->second.width, first)
                               .zextOrTrunc(rhs.number.getBitWidth())
                         : slot->number;
          rhs = scalar(binary(child, n.value.substr(0, n.value.size() - 1), old,
                              rhs.number));
        }
        if (partial) {
          if (rhs.number.getActiveBits() > part->second.width)
            fail(child, "value does not fit in the selected bits");
          slot->number.insertBits(rhs.number.zextOrTrunc(part->second.width),
                                  first);
        } else
          *slot = std::move(rhs);
      } else if (n.kind == "scope") {
        if (auto result = block(frame, c.front()))
          return result;
      } else if (n.kind == "if") {
        auto branch = expr(frame, c[0]).isZero() ? 2u : 1u;
        if (branch < c.size())
          if (auto result = block(frame, c[branch]))
            return result;
      } else if (n.kind == "match") {
        if (auto result = match(frame, child))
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
          frame.insert_or_assign(c[0], scalar(i));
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
  // Whether the linker fills in part of a value.
  bool linked(Id id) const {
    auto &n = nodes[id];
    if (a.addresses.contains(id))
      return true;
    if (n.kind == "name" && nodes[a.declarations[id]].kind == "constant")
      return linked(nodes[a.declarations[id]].children.back());
    if (n.kind == "elements" || n.kind == "construct" || n.kind == "repeat" ||
        a.cases.contains(id) || (n.kind == "unary" && n.value == "#unsafe"))
      return std::ranges::any_of(n.children,
                                 [&](Id child) { return linked(child); });
    return false;
  }
  bool known(Id id) const {
    return a.computed.contains(id) || a.tables.contains(id) ||
           a.statics.contains(id);
  }
  // Earlier bindings at module scope, while the initializers of others are
  // evaluated.
  std::set<Id> earlier;
  bool fixed(Id decl) const {
    return nodes[decl].kind == "constant" || earlier.contains(decl);
  }
  // Keeps calls in module storage marked as compile-time execution.
  void requireStatic(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "unary" && n.value == "#unsafe")
      return requireStatic(c[0]);
    if (n.kind == "literal" || known(id) || a.addresses.contains(id) ||
        (n.kind == "name" && fixed(a.declarations[id])) ||
        (n.kind == "unary" && n.value == "-" && nodes[c[0]].kind == "literal"))
      return;
    if (auto variant = a.cases.find(id); variant != a.cases.end()) {
      if (variant->second.payload)
        requireStatic(c.back());
    } else if (n.kind == "elements" || n.kind == "construct")
      std::ranges::for_each(c, [&](Id child) { requireStatic(child); });
    else if (n.kind == "repeat")
      requireStatic(c[0]);
    else if (a.constants.contains(id)) {
      Frame frame;
      steps = 0;
      remember(id, eval(frame, id));
    } else
      fail(id, "module storage requires constant or #run initializers");
  }
  // An exported constant repeats a macro of a C header, so both have to agree.
  void compareMacro(Id id) {
    auto &n = nodes[id];
    std::string name(n.value);
    auto type = a.types[id];
    if (type == "bool" || floating(id) || a.shapes[a.typeIds[id]].element ||
        (!type.starts_with('i') && !type.starts_with('u')) ||
        a.records.contains(type) || a.sums.contains(type) ||
        a.enumWidths.contains(type)) {
      diag.error(n.value, "#export compares integer constants only");
      return;
    }
    auto macro =
        tree.macro ? tree.macro(n.module, n.value) : Macro{Macro::Unimported};
    if (!macro.conflict.empty())
      diag.error(n.value, macro.conflict);
    else if (macro.kind == Macro::Unimported || macro.kind == Macro::Undefined)
      diag.error(n.value, "no imported header defines a macro " + name);
    else if (macro.kind == Macro::Function)
      diag.error(n.value, "C macro " + name + " takes arguments");
    else if (macro.kind == Macro::Other)
      diag.error(n.value, "C macro " + name + " is not an integer constant");
    else {
      Frame frame;
      steps = 0;
      auto value = expr(frame, n.children.back());
      Macro own{Macro::Integer};
      own.negative = type.starts_with('i') && value.isNegative();
      own.bits = own.negative ? value.getSExtValue() : value.getZExtValue();
      if (own.text() != macro.text())
        diag.error(n.value, name + " is " + own.text() + ", but its C " +
                                (macro.enumerator ? "enum member" : "macro") +
                                " is " + macro.text());
    }
  }

public:
  Evaluator(const Tree &tree, Analysis &a, Diagnostics &diag)
      : tree(tree), nodes(tree.nodes), a(a), diag(diag) {}
  void run() {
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
        if (linked(init))
          requireStatic(init);
        else if (!known(init))
          remember(init, eval(frame, init));
      }
      if (nodes[id].kind == "constant" && nodes[id].exported)
        compareMacro(id);
      if (nodes[id].kind == "protected") {
        Frame frame;
        steps = 0;
        Id init = nodes[id].children.back();
        requireStatic(init);
        if (!known(init) && !linked(init))
          remember(init, eval(frame, init));
      }
      if (nodes[id].kind == "repeat" && a.types[id] == "[]<fixed>" &&
          !linked(id) && !repeatsVariant(nodes, a, id)) {
        Frame frame;
        steps = 0;
        remember(id, eval(frame, id));
      }
      if (nodes[id].kind == "unary" && nodes[id].value == "#run" &&
          !known(id)) {
        steps = 0;
        (void)compute(id);
      }
    }
    for (Id id : nodes[tree.root].children)
      if (nodes[id].kind == "binding" || nodes[id].kind == "mut") {
        requireStatic(nodes[id].children.back());
        if (nodes[id].kind == "binding")
          earlier.insert(id);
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
