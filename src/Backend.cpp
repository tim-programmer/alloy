#include "Frontend.h"
#include <algorithm>
#include <filesystem>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Local.h>
#include <map>

namespace alloy {
namespace {
using namespace llvm;
struct Unsupported {};
class Backend {
  LLVMContext context;
  Module module{"alloy", context};
  IRBuilder<> b{context};
  const std::vector<Node> &nodes;
  const Analysis &a;
  Diagnostics &diag;
  std::map<Id, Function *> functions;
  std::map<Id, Value *> locals;
  std::map<Id, GlobalVariable *> arrays;
  std::vector<Id> pending;
  Function *fn = nullptr;
  // Caller-provided storage when the current function returns a large value.
  Value *resultSlot = nullptr;
  Type *resultType = nullptr;
  AllocaInst *returnSlot = nullptr;
  BasicBlock *returnBlock = nullptr;
  bool testing = false;
  bool entry = false;
  // Tests on the host simulate registers and interrupts.
  bool simulating() const { return testing && a.target == Target::Host; }
  struct HostOnly {};
  // C code in a board test can call functions of the program by name.
  bool calledByC() const {
    return testing && !simulating() && !a.linkInputs.empty();
  }
  // What went wrong at each check of a test on a board.
  std::vector<std::string> messages;
  // An async function becomes one function that runs until its next
  // suspension. It receives its frame and whether to abandon the call, and
  // returns true once the frame is no longer in use.
  struct Task {
    Function *poll = nullptr;
    // The state, arguments and result have fixed places, so that a caller
    // can use them before the rest of the frame is known.
    StructType *header = nullptr;
    std::vector<AllocaInst *> fixed = {};
    AllocaInst *child = nullptr;
    std::set<Id> awaited = {};
    SwitchInst *dispatch = nullptr;
    std::vector<std::pair<BasicBlock *, BasicBlock *>> suspensions = {};
    uint64_t size = 0;
  };
  std::map<Id, Task> tasks;
  Task *task = nullptr;

  [[noreturn]] void fail(Id id, Text message) {
    diag.error(nodes[id].span, StringRef(message));
    throw Unsupported{};
  }
  std::map<Text, StructType *> records;
  Type *type(Id id) { return lowerType(id, a.typeIds[id]); }
  // LLVM measures types in 64-bit bit counts that wrap silently. Parts are
  // checked before any type containing them, so only this level can overflow.
  Type *sized(Id id, Type *t) {
    constexpr uint64_t measurable = uint64_t(1) << 60;
    auto &layout = module.getDataLayout();
    uint64_t total = 0;
    if (auto array = dyn_cast<ArrayType>(t)) {
      uint64_t element = layout.getTypeAllocSize(array->getElementType());
      // Saturates at UINT64_MAX.
      total = SaturatingMultiply(element, array->getNumElements());
    } else
      for (auto field : cast<StructType>(t)->elements()) {
        total += layout.getTypeAllocSize(field);
        if (total > measurable)
          break;
      }
    if (total > measurable ||
        (a.pointerBits() == 32 && layout.getTypeAllocSize(t) > UINT32_MAX))
      fail(id, "layout exceeds target usize");
    return t;
  }
  Type *lowerType(Id id, Id index) {
    auto shape = a.shapes[index];
    Text n = shape.name;
    if (a.enumWidths.contains(n))
      return b.getIntNTy(a.enumWidths.at(n));
    if (dynamicRef(n))
      return StructType::get(context, {b.getPtrTy(), b.getPtrTy()});
    if (n == "&" || n == "&mut" || n == "*" || n == "*mut")
      return b.getPtrTy();
    if (n == "[]" || n == "[]mut")
      return StructType::get(context,
                             {b.getPtrTy(), b.getIntNTy(a.pointerBits())});
    if (shape.soa) {
      auto row = cast<StructType>(lowerType(id, shape.element));
      SmallVector<Type *> columns;
      for (auto field : row->elements())
        columns.push_back(sized(id, ArrayType::get(field, shape.length)));
      return sized(id, StructType::get(context, columns));
    }
    if (n == "[]<fixed>")
      return sized(id,
                   ArrayType::get(lowerType(id, shape.element), shape.length));
    if (a.sums.contains(n)) {
      if (records.contains(n))
        return records.at(n);
      // The cases share integers as wide as the alignment of all payloads. LLVM
      // moves a union field by field, so bytes would be read one at a time.
      auto &layout = module.getDataLayout();
      uint64_t size = 0, unit = 1;
      for (auto &[name, v] : a.sums.at(n)) {
        if (!v.payload)
          continue;
        auto t = lowerType(id, v.payload);
        size = std::max<uint64_t>(size, layout.getTypeAllocSize(t));
        unit = std::max(unit, layout.getABITypeAlign(t).value());
      }
      auto record = StructType::create(
          context,
          {b.getInt8Ty(),
           ArrayType::get(b.getIntNTy(unit * 8), divideCeil(size, unit))},
          StringRef(n));
      records[n] = record;
      return sized(id, record);
    }
    if (a.records.contains(n)) {
      if (records.contains(n))
        return records.at(n);
      auto record = StructType::create(context, StringRef(n));
      records[n] = record;
      std::vector<Type *> fields;
      for (Id field : nodes[a.records.at(n)].children)
        fields.push_back(type(field));
      record->setBody(fields);
      return sized(id, record);
    }
    if (n == "void")
      return b.getVoidTy();
    if (n == "bool")
      return b.getInt1Ty();
    if (n == "f32")
      return b.getFloatTy();
    if (n == "f64")
      return b.getDoubleTy();
    if (n == "i8" || n == "u8")
      return b.getInt8Ty();
    if (n == "i16" || n == "u16")
      return b.getInt16Ty();
    if (n == "i32" || n == "u32")
      return b.getInt32Ty();
    if (n == "usize" || n == "isize")
      return b.getIntNTy(a.pointerBits());
    if (n == "i64" || n == "u64")
      return b.getInt64Ty();
    fail(id, "unsupported LLVM type");
  }
  static Attribute::AttrKind extension(Text t) {
    return (t == "i8" || t == "i16") ? Attribute::SExt : Attribute::ZExt;
  }
  Function *declare(Id id) {
    if (functions.contains(id))
      return functions.at(id);
    auto &n = nodes[id];
    std::vector<Type *> params;
    for (auto p : n.children) {
      if (nodes[p].kind != "param" && nodes[p].kind != "mut-param")
        break;
      params.push_back(type(p));
    }
    if (n.async)
      return declareTask(id);
    bool test =
        nodes[id].kind == "function" && std::ranges::binary_search(a.tests, id);
    bool main = a.target == Target::Host && !testing && n.value == "main" &&
                n.kind == "function";
    if (main &&
        (!params.empty() || (a.types[id] != "i32" && a.types[id] != "void")))
      fail(id, "host main must take no arguments and return i32 or void");
    Type *ret = test || main ? b.getInt32Ty() : type(id);
    // Another object has the code.
    bool external = n.elsewhere && n.exported && !testing;
    bool foreign = n.kind == "prototype" || external;
    if (foreign && !external &&
        (ret->isAggregateType() || std::ranges::any_of(params, [](Type *t) {
           return t->isAggregateType();
         })))
      fail(id, "aggregate C ABI is not supported");
    // Large values travel through hidden pointers. Arguments point to storage
    // that the callee owns, and results go to storage nothing else can reach.
    Type *indirect = large(ret) ? ret : nullptr;
    for (auto &param : params)
      if (large(param))
        param = b.getPtrTy();
    if (indirect) {
      params.insert(params.begin(), b.getPtrTy());
      ret = b.getVoidTy();
    }
    auto signature = FunctionType::get(ret, params, false);
    std::string name =
        test ? "main" : std::string(n.symbol.empty() ? n.value : n.symbol);
    if (testing && !foreign && !test && (!calledByC() || name == "main"))
      name = "alloy." + name;
    if (testing && foreign && name == "main")
      fail(id, "foreign main conflicts with test entry point");
    auto existing = foreign ? module.getFunction(name) : nullptr;
    // A C header and the module that implements it can both declare it.
    if (existing)
      for (auto &[other, function] : functions)
        if (function == existing) {
          if (existing->getFunctionType() != signature)
            fail(id, "'" + name + "' has another signature elsewhere");
          return functions[id] = existing;
        }
    // Only what code outside Alloy calls gets a global symbol: C functions,
    // #export, main, interrupt handlers and the entry of tests.
    bool global = foreign || n.exported || n.value == "main" || test ||
                  a.interrupts.contains(id);
    auto f = Function::Create(signature,
                              global ? Function::ExternalLinkage
                                     : Function::InternalLinkage,
                              name, module);
    // The test runtime may already have declared this C symbol. Keep its exact
    // name, since a renamed declaration would not resolve.
    if (existing) {
      f->takeName(existing);
      existing->replaceAllUsesWith(f);
      existing->eraseFromParent();
    }
    functions[id] = f;
    // Embedded ABI boundaries never unwind, including foreign drivers.
    if (a.target != Target::Host)
      f->setDoesNotThrow();
    // Prevent loop idiom recognition from introducing a hosted memset.
    if (!foreign && a.target != Target::Host)
      f->addFnAttr("no-builtins");
    // All currently supported ABIs extend smaller-than-int arguments.

    if (ret->isIntegerTy() && ret->getIntegerBitWidth() < 32)
      f->addRetAttr(extension(a.types[id]));
    unsigned hidden = indirect ? 1 : 0;
    if (indirect) {
      f->addParamAttr(0, Attribute::getWithStructRetType(context, indirect));
      f->addParamAttr(0, Attribute::NoAlias);
    }
    for (unsigned i = hidden; i < params.size(); ++i)
      if (params[i]->isIntegerTy() && params[i]->getIntegerBitWidth() < 32)
        f->addParamAttr(i, extension(a.types[n.children[i - hidden]]));
    if (!foreign)
      pending.push_back(id);
    return f;
  }
  Function *declareTask(Id id) {
    auto &t = tasks[id];
    SmallVector<Type *> fields{b.getInt32Ty()};
    for (auto p : nodes[id].children) {
      if (nodes[p].kind != "param" && nodes[p].kind != "mut-param")
        break;
      fields.push_back(type(p));
    }
    if (a.types[id] != "void")
      fields.push_back(type(id));
    t.header = StructType::get(context, fields);
    auto name =
        std::string(testing ? "alloy." : "") + std::string(nodes[id].value);
    t.poll = Function::Create(
        FunctionType::get(b.getInt1Ty(), {b.getPtrTy(), b.getInt1Ty()}, false),
        Function::InternalLinkage, name, module);
    t.poll->addRetAttr(Attribute::ZExt);
    t.poll->addParamAttr(1, Attribute::ZExt);
    if (a.target != Target::Host) {
      t.poll->setDoesNotThrow();
      t.poll->addFnAttr("no-builtins");
    }
    functions[id] = t.poll;
    pending.push_back(id);
    return t.poll;
  }
  BasicBlock *label(StringRef name) {
    return BasicBlock::Create(context, name, fn);
  }
  // Only test modules contain this failure path. Render the
  // diagnostic here while the compiler still owns the original source.
  void testFailure(Id id, StringRef reason) {
    auto span = nodes[id].span;
    auto start = SMLoc::getFromPointer(span.data());
    auto end = SMLoc::getFromPointer(span.data() + span.size());
    std::string text;
    raw_string_ostream message(text);
    diag.source.PrintMessage(message, start, SourceMgr::DK_Error, reason,
                             {SMRange(start, end)}, {}, false);
    if (!simulating()) {
      auto report = module.getOrInsertFunction("alloy_test_failed",
                                               b.getVoidTy(), b.getInt32Ty());
      b.CreateCall(report, {b.getInt32(messages.size())});
      b.CreateUnreachable();
      messages.push_back(std::move(text));
      return;
    }
    // Windows programs, and lli there, may have the C library linked in
    // without exporting it, while every process has kernel32.
    if (module.getTargetTriple().isOSWindows()) {
      auto handle = module.getOrInsertFunction("GetStdHandle", b.getPtrTy(),
                                               b.getInt32Ty());
      auto write = module.getOrInsertFunction(
          "WriteFile", b.getInt32Ty(), b.getPtrTy(), b.getPtrTy(),
          b.getInt32Ty(), b.getPtrTy(), b.getPtrTy());
      auto written = b.CreateAlloca(b.getInt32Ty());
      // STD_ERROR_HANDLE
      auto error = b.CreateCall(handle, {b.getInt32(-12)});
      b.CreateCall(write,
                   {error, b.CreateGlobalString(text), b.getInt32(text.size()),
                    written, ConstantPointerNull::get(b.getPtrTy())});
      auto stop = module.getOrInsertFunction("ExitProcess", b.getVoidTy(),
                                             b.getInt32Ty());
      b.CreateCall(stop, {b.getInt32(1)});
      b.CreateUnreachable();
      return;
    }
    auto write = module.getOrInsertFunction(
        "write", b.getInt64Ty(), b.getInt32Ty(), b.getPtrTy(), b.getInt64Ty());
    b.CreateCall(write, {b.getInt32(2), b.CreateGlobalString(text),
                         b.getInt64(text.size())});
    auto stop =
        module.getOrInsertFunction("_Exit", b.getVoidTy(), b.getInt32Ty());
    b.CreateCall(stop, {b.getInt32(1)});
    b.CreateUnreachable();
  }
  void guard(Id id, Value *bad, StringRef reason) {
    auto trap = label("trap"), next = label("ok");
    b.CreateCondBr(bad, trap, next);
    b.SetInsertPoint(trap);
    if (testing)
      testFailure(id, reason);
    else {
      b.CreateIntrinsic(Intrinsic::trap, ArrayRef<Type *>{}, {});
      b.CreateUnreachable();
    }
    b.SetInsertPoint(next);
  }
  // Whether an addition or subtraction overflows, as a comparison if there is
  // a single one. The optimizer can tell from earlier conditions that it never
  // holds, which it cannot for an overflow flag. See tune().
  Value *overflow(Text op, Value *x, Value *y, bool sign) {
    if (op != "+" && op != "-")
      return nullptr;
    if (op == "-" && !sign)
      return b.CreateICmpULT(x, y);
    if (op == "+" && isa<ConstantInt>(x))
      std::swap(x, y);
    auto constant = dyn_cast<ConstantInt>(y);
    if (!constant || isa<Constant>(x))
      return nullptr;
    auto step = constant->getValue();
    auto bits = step.getBitWidth();
    if (!sign)
      return b.CreateICmpUGT(x, b.getInt(~step));
    auto least = APInt::getSignedMinValue(bits);
    auto most = APInt::getSignedMaxValue(bits);
    if ((op == "+") != step.isNegative())
      return b.CreateICmpSGT(x,
                             b.getInt(op == "+" ? most - step : most + step));
    return b.CreateICmpSLT(x,
                           b.getInt(op == "+" ? least - step : least + step));
  }
  Value *binary(Id id, Text op, Value *x, Value *y, bool sign) {
    if (x->getType()->isFloatingPointTy()) {
      if (op == "+")
        return b.CreateFAdd(x, y);
      if (op == "-")
        return b.CreateFSub(x, y);
      if (op == "*")
        return b.CreateFMul(x, y);
      if (op == "/")
        return b.CreateFDiv(x, y);
      if (op == "==")
        return b.CreateFCmpOEQ(x, y);
      if (op == "!=")
        return b.CreateFCmpUNE(x, y);
      if (op == "<")
        return b.CreateFCmpOLT(x, y);
      if (op == ">")
        return b.CreateFCmpOGT(x, y);
      if (op == "<=")
        return b.CreateFCmpOLE(x, y);
      return b.CreateFCmpOGE(x, y);
    }
    if (op == "&")
      return b.CreateAnd(x, y);
    if (op == "|")
      return b.CreateOr(x, y);
    if (op == "^")
      return b.CreateXor(x, y);
    // Funnel shifts take the count modulo the width, so no guard is needed.
    if (op == "<<<" || op == ">>>")
      return b.CreateIntrinsic(op == "<<<" ? Intrinsic::fshl : Intrinsic::fshr,
                               {x->getType()}, {x, x, y});
    if (op == "<<" || op == ">>") {
      auto width =
          ConstantInt::get(y->getType(), x->getType()->getIntegerBitWidth());
      guard(id, b.CreateICmpUGE(y, width), "shift count out of range");
      if (op == "<<")
        return b.CreateShl(x, y);
      return sign ? b.CreateAShr(x, y) : b.CreateLShr(x, y);
    }
    if (op == "+%")
      return b.CreateAdd(x, y);
    if (op == "-%")
      return b.CreateSub(x, y);
    if (op == "*%")
      return b.CreateMul(x, y);
    if (op == "+|" || op == "-|")
      return b.CreateIntrinsic(
          op == "+|" ? (sign ? Intrinsic::sadd_sat : Intrinsic::uadd_sat)
                     : (sign ? Intrinsic::ssub_sat : Intrinsic::usub_sat),
          {x->getType()}, {x, y});
    // A fixed-point product without fraction bits.
    if (op == "*|")
      return b.CreateIntrinsic(sign ? Intrinsic::smul_fix_sat
                                    : Intrinsic::umul_fix_sat,
                               {x->getType()}, {x, y, b.getInt32(0)});
    if (auto bad = cortexM(a.target) ? overflow(op, x, y, sign) : nullptr) {
      auto result = op == "+" ? b.CreateAdd(x, y) : b.CreateSub(x, y);
      guard(id, bad, "integer overflow");
      return result;
    }
    if (op == "+" || op == "-" || op == "*") {
      auto intr = op == "+"   ? (sign ? Intrinsic::sadd_with_overflow
                                      : Intrinsic::uadd_with_overflow)
                  : op == "-" ? (sign ? Intrinsic::ssub_with_overflow
                                      : Intrinsic::usub_with_overflow)
                              : (sign ? Intrinsic::smul_with_overflow
                                      : Intrinsic::umul_with_overflow);
      auto pair = b.CreateIntrinsic(intr, {x->getType()}, {x, y});
      guard(id, b.CreateExtractValue(pair, 1), "integer overflow");
      return b.CreateExtractValue(pair, 0);
    }
    if (op == "/" || op == "%") {
      auto bad = b.CreateICmpEQ(y, Constant::getNullValue(y->getType()));
      if (sign) {
        auto min = ConstantInt::get(
            context,
            APInt::getSignedMinValue(x->getType()->getIntegerBitWidth()));
        bad = b.CreateOr(
            bad, b.CreateAnd(b.CreateICmpEQ(x, min),
                             b.CreateICmpEQ(y, ConstantInt::getAllOnesValue(
                                                   y->getType()))));
      }
      guard(id, bad, "invalid integer division or remainder");
      if (op == "/")
        return sign ? b.CreateSDiv(x, y) : b.CreateUDiv(x, y);
      return sign ? b.CreateSRem(x, y) : b.CreateURem(x, y);
    }
    if (op == "==")
      return b.CreateICmpEQ(x, y);
    if (op == "!=")
      return b.CreateICmpNE(x, y);
    if (op == "<")
      return sign ? b.CreateICmpSLT(x, y) : b.CreateICmpULT(x, y);
    if (op == ">")
      return sign ? b.CreateICmpSGT(x, y) : b.CreateICmpUGT(x, y);
    if (op == "<=")
      return sign ? b.CreateICmpSLE(x, y) : b.CreateICmpULE(x, y);
    return sign ? b.CreateICmpSGE(x, y) : b.CreateICmpUGE(x, y);
  }
  // The bytes of a payload in a union. It never contains pointers.
  void encode(Constant *value, size_t at, SmallVectorImpl<uint8_t> &bytes) {
    auto &layout = module.getDataLayout();
    auto t = value->getType();
    if (value->isNullValue())
      return;
    if (auto record = dyn_cast<StructType>(t))
      for (unsigned i = 0; i < record->getNumElements(); ++i)
        encode(value->getAggregateElement(i),
               at + layout.getStructLayout(record)->getElementOffset(i), bytes);
    else if (auto array = dyn_cast<ArrayType>(t))
      for (uint64_t i = 0; i < array->getNumElements(); ++i)
        encode(value->getAggregateElement(i),
               at + i * layout.getTypeAllocSize(array->getElementType()),
               bytes);
    else {
      auto bits = t->isFloatingPointTy()
                      ? cast<ConstantFP>(value)->getValueAPF().bitcastToAPInt()
                      : cast<ConstantInt>(value)->getValue();
      for (unsigned i = 0; i < bits.getBitWidth(); i += 8)
        bytes[at + i / 8] = bits.extractBitsAsZExtValue(
            std::min(8u, bits.getBitWidth() - i), i);
    }
  }
  Constant *tagged(Type *t, uint64_t tag, Constant *payload) {
    auto sum = cast<StructType>(t);
    auto storage = cast<ArrayType>(sum->getElementType(1));
    auto unit = cast<IntegerType>(storage->getElementType());
    auto width = unit->getBitWidth() / 8;
    SmallVector<uint8_t> bytes(storage->getNumElements() * width);
    if (payload)
      encode(payload, 0, bytes);
    SmallVector<Constant *> units;
    for (size_t at = 0; at < bytes.size(); at += width) {
      uint64_t value = 0;
      for (unsigned i = 0; i < width; ++i)
        value |= uint64_t{bytes[at + i]} << (8 * i);
      units.push_back(ConstantInt::get(unit, value));
    }
    return ConstantStruct::get(
        sum, {b.getInt8(tag), ConstantArray::get(storage, units)});
  }
  Constant *folded(Id site, Id index, const Folded &value) {
    auto t = lowerType(site, index);
    auto &shape = a.shapes[index];
    if (value.form == Folded::Scalar)
      return scalar(t, value.number.getZExtValue());
    SmallVector<Constant *> items;
    if (value.form == Folded::Variant) {
      for (auto &[name, variant] : a.sums.at(shape.name))
        if (variant.tag == value.number.getZExtValue() && variant.payload)
          items.push_back(folded(site, variant.payload, value.items[0]));
      return tagged(t, value.number.getZExtValue(),
                    items.empty() ? nullptr : items[0]);
    }
    for (size_t i = 0; i < value.items.size(); ++i)
      items.push_back(
          folded(site,
                 shape.name == "[]<fixed>"
                     ? shape.element
                     : a.typeIds[nodes[a.records.at(shape.name)].children[i]],
                 value.items[i]));
    return assemble(site, index, items);
  }
  // Static aggregate storage needs a constant initializer, including the
  // transposition of rows into a struct of homogeneous columns.
  Constant *initializer(Id id) {
    auto &n = nodes[id];
    if (n.kind == "literal" || a.computed.contains(id) ||
        a.tables.contains(id) || a.statics.contains(id) ||
        (n.kind == "unary" && n.value == "-" &&
         nodes[n.children[0]].kind == "literal"))
      return cast<Constant>(expr(id));
    if (n.kind == "name" && (nodes[a.declarations[id]].kind == "constant" ||
                             (nodes[a.declarations[id]].kind == "binding" &&
                              globals.contains(a.declarations[id]))))
      return initializer(nodes[a.declarations[id]].children.back());
    if (auto it = a.addresses.find(id); it != a.addresses.end())
      return declare(it->second);
    if (n.kind == "unary" && n.value == "#unsafe")
      return initializer(n.children[0]);
    if (auto it = a.cases.find(id); it != a.cases.end())
      return tagged(type(id), it->second.tag,
                    it->second.payload ? initializer(n.children.back())
                                       : nullptr);
    if (n.kind == "repeat")
      return ConstantArray::get(
          cast<ArrayType>(type(id)),
          SmallVector<Constant *>(type(id)->getArrayNumElements(),
                                  initializer(n.children[0])));
    if (n.kind != "elements" && n.kind != "construct")
      fail(id, "module storage requires constant or #run initializers");
    SmallVector<Constant *> items;
    for (auto child : n.children)
      items.push_back(initializer(child));
    return assemble(id, a.typeIds[id], items);
  }
  Constant *assemble(Id site, Id index, ArrayRef<Constant *> items) {
    auto layout = lowerType(site, index);
    if (layout->isArrayTy())
      return ConstantArray::get(cast<ArrayType>(layout), items);
    auto record = cast<StructType>(layout);
    if (!a.shapes[index].soa)
      return ConstantStruct::get(record, items);
    SmallVector<Constant *> columns;
    for (unsigned f = 0; f < record->getNumElements(); ++f) {
      SmallVector<Constant *> column;
      for (auto row : items)
        column.push_back(row->getAggregateElement(f));
      columns.push_back(ConstantArray::get(
          cast<ArrayType>(record->getElementType(f)), column));
    }
    return ConstantStruct::get(record, columns);
  }
  GlobalVariable *protectedState(Id decl) {
    auto &state = arrays[decl];
    if (!state)
      state = new GlobalVariable(
          module, type(decl), false, GlobalValue::InternalLinkage,
          initializer(nodes[decl].children.back()),
          "alloy.protected." + StringRef(nodes[decl].value));
    return state;
  }
  // Declarations at module scope.
  std::set<Id> globals;
  // Variables, arrays, structs and unions at module scope have storage of
  // their own.
  bool stored(Id id) const {
    auto t = a.types[id];
    Id decl = nodes[id].kind == "name" ? a.declarations[id] : id;
    return (nodes[decl].kind == "mut" && globals.contains(decl)) ||
           t == "[]<fixed>" || a.records.contains(t) || a.sums.contains(t);
  }
  GlobalVariable *globalData(Id decl) {
    if (!arrays.contains(decl)) {
      auto &n = nodes[decl];
      auto init = initializer(n.children.back());
      arrays[decl] = new GlobalVariable(module, type(decl), n.kind != "mut",
                                        GlobalValue::InternalLinkage, init,
                                        "alloy.data." + StringRef(n.value));
    }
    return arrays.at(decl);
  }
  struct View {
    Value *data;
    Value *size;
    Id element;
  };
  Id receiverType(Id id) const {
    Id t = a.typeIds[id];
    return (a.types[id] == "&" || a.types[id] == "&mut") ? a.shapes[t].element
                                                         : t;
  }
  bool isSlice(Id id) const {
    Text t = a.shapes[receiverType(id)].name;
    return t == "[]" || t == "[]mut";
  }
  View view(Id id) {
    Id t = receiverType(id);
    auto shape = a.shapes[t];
    bool ref = t != a.typeIds[id];
    if (isSlice(id)) {
      auto v = expr(id);
      if (ref)
        v = b.CreateLoad(lowerType(id, t), v);
      return {b.CreateExtractValue(v, 0),
              b.CreateZExtOrTrunc(b.CreateExtractValue(v, 1), b.getInt64Ty()),
              shape.element};
    }
    return {ref ? expr(id) : address(id), b.getInt64(shape.length),
            shape.element};
  }
  Value *wideIndex(Id id) {
    return b.CreateIntCast(expr(id), b.getInt64Ty(),
                           a.types[id].starts_with('i'));
  }
  Value *makeSlice(Id id, Value *ptr, Value *count) {
    auto data = b.CreateInsertValue(PoisonValue::get(type(id)), ptr, 0);
    return b.CreateInsertValue(
        data, b.CreateZExtOrTrunc(count, b.getIntNTy(a.pointerBits())), 1);
  }
  Value *stringLiteral(Id id) {
    auto bytes = decodeString(nodes[id].value);
    return makeSlice(id, b.CreateGlobalString(bytes, "", 0, &module),
                     b.getInt64(bytes.size()));
  }
  struct Projection {
    Value *base;
    Id type;
    Value *index;
  };
  // Evaluate the receiver and subscript exactly once for a multi-field store.
  Projection project(Id id) {
    auto &c = nodes[id].children;
    Id baseType = a.typeIds[c[0]];
    Value *base;
    if (a.types[c[0]] == "&" || a.types[c[0]] == "&mut") {
      baseType = a.shapes[baseType].element;
      base = expr(c[0]);
    } else
      base = address(c[0]);
    Value *index = nullptr;
    if (nodes[id].kind == "index") {
      index = b.CreateIntCast(expr(c[1]), b.getInt64Ty(),
                              a.types[c[1]].starts_with('i'));
      guard(id, b.CreateICmpUGE(index, b.getInt64(a.shapes[baseType].length)),
            "array index out of bounds");
    }
    return {base, baseType, index};
  }
  unsigned fieldIndex(Text name, Text field) {
    auto &fields = nodes[a.records.at(name)].children;
    for (unsigned i = 0; i < fields.size(); ++i)
      if (nodes[fields[i]].value == field)
        return i;
    llvm_unreachable("field validated by checker");
  }
  Value *columnAddress(Id id, const Projection &row, unsigned field) {
    return b.CreateGEP(lowerType(id, row.type), row.base,
                       {b.getInt32(0), b.getInt32(field), row.index});
  }
  // The integer that an expression like x.u8[i] selects part of.
  Id wholeOf(Id id) const { return nodes[nodes[id].children[0]].children[0]; }
  Value *firstBit(Id id, IntegerType *whole) {
    auto part = a.parts.at(id);
    if (nodes[id].kind == "slice")
      return ConstantInt::get(whole, part.first);
    auto index = wideIndex(nodes[id].children[1]);
    auto count = whole->getBitWidth() / part.width;
    auto known = dyn_cast<ConstantInt>(index);
    if (!known || known->getValue().uge(count))
      guard(id, b.CreateICmpUGE(index, b.getInt64(count)),
            "integer part index out of bounds");
    return b.CreateMul(b.CreateZExtOrTrunc(index, whole),
                       ConstantInt::get(whole, part.width));
  }
  Value *readPart(Id id) {
    auto base = wholeOf(id);
    auto value = expr(base);
    if (receiverType(base) != a.typeIds[base])
      value = b.CreateLoad(lowerType(id, receiverType(base)), value);
    auto shift = firstBit(id, cast<IntegerType>(value->getType()));
    return extractPart(id, value, shift);
  }
  Value *extractPart(Id id, Value *value, Value *shift) {
    auto width = a.parts.at(id).width;
    auto bits = b.CreateLShr(value, shift);
    if (nodes[id].kind == "index")
      return b.CreateTrunc(bits, type(id));
    return b.CreateAnd(bits,
                       b.getInt(APInt::getLowBitsSet(
                           bits->getType()->getIntegerBitWidth(), width)));
  }
  // Replaces part of an integer and keeps its other bits.
  void storePart(Id site, Id id, Text op, Id source) {
    auto base = wholeOf(id);
    bool ref = receiverType(base) != a.typeIds[base];
    auto whole = cast<IntegerType>(lowerType(id, receiverType(base)));
    auto place = ref ? expr(base) : address(base);
    auto shift = firstBit(id, whole);
    auto value = expr(source);
    if (op != "=")
      value = binary(site, op.substr(0, op.size() - 1),
                     extractPart(id, b.CreateLoad(whole, place), shift), value,
                     false);
    auto ones =
        APInt::getLowBitsSet(whole->getBitWidth(), a.parts.at(id).width);
    if (nodes[id].kind == "slice" && !ones.isAllOnes())
      guard(site, b.CreateICmpUGT(value, b.getInt(ones)),
            "value does not fit in the selected bits");
    auto rest = b.CreateAnd(b.CreateLoad(whole, place),
                            b.CreateNot(b.CreateShl(b.getInt(ones), shift)));
    b.CreateStore(
        b.CreateOr(rest, b.CreateShl(b.CreateZExt(value, whole), shift)),
        place);
  }
  Value *address(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "name" && locals.contains(a.declarations[id]))
      return locals.at(a.declarations[id]);
    if (n.kind == "name" && nodes[a.declarations[id]].kind == "protected")
      return protectedState(a.declarations[id]);
    if (n.kind == "name" && globals.contains(a.declarations[id]) &&
        (stored(id) || nodes[a.declarations[id]].kind == "binding" ||
         nodes[a.declarations[id]].kind == "constant"))
      return globalData(a.declarations[id]);
    if (n.kind == "unary" && n.value == "*")
      return expr(c[0]);
    if (n.kind == "unary" && n.value == "#unsafe")
      return address(c[0]);
    if (n.kind == "index" && isSlice(c[0])) {
      auto v = view(c[0]);
      auto i = wideIndex(c[1]);
      guard(id, b.CreateICmpUGE(i, v.size), "slice index out of bounds");
      return b.CreateGEP(lowerType(id, v.element), v.data, i);
    }
    if (n.kind == "index" || n.kind == "member") {
      if (n.kind == "member" && a.soaRows.contains(c[0])) {
        auto row = project(a.soaRows.at(c[0]));
        return columnAddress(id, row, fieldIndex(a.types[c[0]], n.value));
      }
      auto p = project(id);
      auto layout = lowerType(id, p.type);
      if (n.kind == "member")
        return b.CreateStructGEP(layout, p.base,
                                 fieldIndex(a.shapes[p.type].name, n.value));
      if (a.shapes[p.type].soa)
        fail(id, "a #soa row has no contiguous address");
      return b.CreateGEP(layout, p.base, {b.getInt32(0), p.index});
    }
    // Materialize aggregate temporaries for indexing or field reads.
    if (n.kind == "name")
      fail(id, "global storage is not supported");
    auto slot = scratch(type(id));
    into(id, slot);
    if (owns(id))
      protect(id, slot);
    return slot;
  }
  struct CapturedCall {
    Function *callee;
    std::vector<Value *> arguments;
    Value *flag = nullptr;
  };
  std::vector<CapturedCall> deferred;
  // Where break and continue go, and the cleanup that outlives the body.
  struct Loop {
    BasicBlock *again, *after;
    size_t outer;
  };
  std::vector<Loop> loops;
  void repeated(Id body, BasicBlock *again, BasicBlock *after) {
    loops.push_back({again, after, deferred.size()});
    block(body);
    loops.pop_back();
    if (!b.GetInsertBlock()->hasTerminator())
      b.CreateBr(again);
  }
  std::map<Id, Function *> dropHelpers;
  DenseMap<Id, AllocaInst *> dropFlags;

  // Emit one internal routine per owning shape. This keeps nested aggregates
  // compact even when the same type occurs in several different fields.
  Function *dropHelper(Id site, Id index) {
    if (auto it = dropHelpers.find(index); it != dropHelpers.end())
      return it->second;
    IRBuilderBase::InsertPointGuard insertion(b);
    auto *signature = FunctionType::get(b.getVoidTy(), {b.getPtrTy()}, false);
    auto *helper =
        Function::Create(signature, Function::InternalLinkage,
                         "alloy.drop." + std::to_string(index), module);
    dropHelpers[index] = helper;
    if (a.target != Target::Host) {
      helper->setDoesNotThrow();
      helper->addFnAttr("no-builtins");
    }
    SaveAndRestore current(fn, helper);
    b.SetCurrentDebugLocation({});
    b.SetInsertPoint(label("entry"));
    auto slot = fn->getArg(0);
    auto shape = a.shapes[index];
    auto t = lowerType(site, index);
    if (auto it = a.destructors.find(shape.name); it != a.destructors.end())
      b.CreateCall(declare(it->second), {slot});
    if (a.records.contains(shape.name)) {
      auto &fields = nodes[a.records.at(shape.name)].children;
      for (size_t i = fields.size(); i > 0; --i) {
        auto field = a.typeIds[fields[i - 1]];
        if (a.needsDrop(field))
          b.CreateCall(dropHelper(site, field),
                       {b.CreateStructGEP(t, slot, i - 1)});
      }
    } else if (shape.name == "[]<fixed>") {
      eachElement(shape.length, [&](Value *i) {
        auto reverse = b.CreateSub(b.getInt64(shape.length - 1), i);
        auto element = shape.soa
                           ? gatherRow(site, {slot, index, reverse})
                           : b.CreateGEP(t, slot, {b.getInt32(0), reverse});
        b.CreateCall(dropHelper(site, shape.element), {element});
      });
    } else {
      auto end = label("drop.end");
      auto tag = b.CreateLoad(b.getInt8Ty(), b.CreateStructGEP(t, slot, 0));
      auto dispatch = b.CreateSwitch(tag, end);
      for (auto &[name, v] : a.sums.at(shape.name)) {
        if (!v.payload || !a.needsDrop(v.payload))
          continue;
        auto active = label("drop.payload");
        dispatch->addCase(b.getInt8(v.tag), active);
        b.SetInsertPoint(active);
        b.CreateCall(dropHelper(site, v.payload),
                     {b.CreateStructGEP(t, slot, 1)});
        b.CreateBr(end);
      }
      b.SetInsertPoint(end);
    }
    b.CreateRetVoid();
    return helper;
  }
  // SoA storage has no row address. Gather a dying row once, just before
  // its destructor runs. No code can observe the dead columns afterwards.
  Value *gatherRow(Id site, const Projection &row) {
    auto t = lowerType(site, a.shapes[row.type].element);
    auto slot = scratch(t);
    for (unsigned i = 0; i < t->getStructNumElements(); ++i)
      copy(t->getStructElementType(i), columnAddress(site, row, i),
           b.CreateStructGEP(t, slot, i));
    return slot;
  }
  bool owns(Id id) const { return a.needsDrop(a.typeIds[id]); }
  void protect(Id id, Value *slot, Value *flag = nullptr) {
    deferred.push_back({dropHelper(id, a.typeIds[id]), {slot}, flag});
  }
  void forget(Id id) {
    if (a.moves.contains(id))
      b.CreateStore(b.getFalse(), dropFlags.at(a.declarations[id]));
  }
  void runCleanup(const CapturedCall &call) {
    if (!call.flag) {
      invoke(call);
      return;
    }
    auto yes = label("drop.live"), end = label("drop.done");
    b.CreateCondBr(b.CreateLoad(b.getInt1Ty(), call.flag), yes, end);
    b.SetInsertPoint(yes);
    b.CreateStore(b.getFalse(), call.flag);
    invoke(call);
    b.CreateBr(end);
    b.SetInsertPoint(end);
  }
  void finishTemps(size_t first) {
    cleanup(first);
    deferred.resize(first);
  }
  // If a later initializer exits via ?, destroy only completed fields.
  // On success the complete object takes over their ownership.
  void buildOwned(Id id, Value *slot) {
    auto first = deferred.size();
    auto &c = nodes[id].children;
    auto t = type(id);
    auto shape = a.shapes[a.typeIds[id]];
    for (unsigned i = 0; i < c.size(); ++i) {
      Value *part;
      if (shape.soa)
        part = scratch(type(c[i]));
      else if (shape.name == "[]<fixed>")
        part = b.CreateGEP(t, slot, {b.getInt32(0), b.getInt32(i)});
      else
        part = b.CreateStructGEP(t, slot, i);
      into(c[i], part);
      if (owns(c[i]))
        protect(c[i], part);
      if (shape.soa) {
        auto row = type(c[i]);
        for (unsigned f = 0; f < row->getStructNumElements(); ++f)
          copy(row->getStructElementType(f), b.CreateStructGEP(row, part, f),
               columnAddress(id, {slot, a.typeIds[id], b.getInt32(i)}, f));
      }
    }
    deferred.resize(first);
  }
  // Naming a large local as an argument moves it, and ownership checking has
  // rejected later uses, so the callee can take over its storage.
  Value *movedLocal(Id id) const {
    while (nodes[id].kind == "unary" && nodes[id].value == "#unsafe")
      id = nodes[id].children.front();
    if (nodes[id].kind != "name")
      return nullptr;
    auto local = locals.find(a.declarations[id]);
    return local == locals.end() ? nullptr : local->second;
  }
  CapturedCall capture(Id id, bool later = false) {
    auto &c = nodes[id].children;
    CapturedCall call{declare(a.declarations[c.front()]), {}};
    auto first = deferred.size();
    for (size_t i = 1; i < c.size(); ++i) {
      auto t = type(c[i]);
      if (!large(t)) {
        auto value = expr(c[i]);
        call.arguments.push_back(value);
        if (owns(c[i]) && i + 1 < c.size() && leavesEarly()) {
          auto slot = scratch(t);
          store(value, slot);
          protect(c[i], slot);
        }
        continue;
      }
      // A deferred call may run after its moved argument was reassigned.
      // Globals must be copied, since a mutable parameter could change them.
      auto local = later ? nullptr : movedLocal(c[i]);
      if (!local) {
        local = scratch(t);
        into(c[i], local);
      } else {
        auto arg = c[i];
        while (nodes[arg].kind == "unary")
          arg = nodes[arg].children.front();
        forget(arg);
      }
      if (owns(c[i]) && i + 1 < c.size() && leavesEarly())
        protect(c[i], local);
      call.arguments.push_back(local);
    }
    deferred.resize(first);
    return call;
  }
  // Functions with a large result need a destination that the callee cannot
  // reach through its arguments or a global.
  Value *invoke(const CapturedCall &saved, Value *to = nullptr) {
    auto arguments = saved.arguments;
    if (to)
      arguments.insert(arguments.begin(), to);
    auto call = b.CreateCall(saved.callee, arguments);
    call->setAttributes(saved.callee->getAttributes());
    return call;
  }
  // A later argument can fail with ?, or be cancelled while it waits.
  bool leavesEarly() const { return task || !a.propagatedErrors.empty(); }
  void cleanup(size_t first) {
    for (size_t i = deferred.size(); i > first; --i)
      runCleanup(deferred[i - 1]);
  }
  Constant *scalar(Type *t, uint64_t bits) {
    if (t->isFloatingPointTy())
      return ConstantFP::get(
          context,
          APFloat(t->getFltSemantics(), APInt(t->getScalarSizeInBits(), bits)));
    // Only null pointers exist at compile time.
    if (t->isPointerTy())
      return Constant::getNullValue(t);
    return ConstantInt::get(t, bits);
  }
  AllocaInst *scratch(Type *t) {
    IRBuilder<> alloc(&fn->getEntryBlock(), fn->getEntryBlock().begin());
    auto slot = alloc.CreateAlloca(t);
    // Earlier contents are dead here. This keeps slots used within one loop
    // iteration out of the frame, and is removed when the frame is built.
    if (task)
      b.CreateIntrinsic(Intrinsic::lifetime_start, {b.getPtrTy()}, {slot});
    return slot;
  }
  // Return a value. Aggregates go through one slot and one return block. LLVM
  // would otherwise merge several returns into a phi of whole aggregates that
  // it cannot look into, and inlined callers would test Option tags again.
  void leave() {
    if (task)
      b.CreateRet(b.getTrue());
    else
      b.CreateRetVoid();
  }
  void giveBack(Value *result) {
    if (!result->getType()->isAggregateType()) {
      b.CreateRet(result);
      return;
    }
    if (!returnBlock) {
      returnSlot = scratch(result->getType());
      returnBlock = label("return");
    }
    b.CreateStore(result, returnSlot);
    b.CreateBr(returnBlock);
  }
  // Visit every element with a loop. A memset or memcpy intrinsic could need a
  // C library, which freestanding images do not have.
  template <typename Body> void eachElement(uint64_t count, Body body) {
    if (!count)
      return;
    auto before = b.GetInsertBlock();
    auto loop = label("element"), done = label("elements.end");
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    auto index = b.CreatePHI(b.getInt64Ty(), 2);
    index->addIncoming(b.getInt64(0), before);
    body(index);
    auto next = b.CreateAdd(index, b.getInt64(1));
    index->addIncoming(next, b.GetInsertBlock());
    b.CreateCondBr(b.CreateICmpEQ(next, b.getInt64(count)), done, loop);
    b.SetInsertPoint(done);
  }
  bool large(Type *t) {
    return t->isAggregateType() &&
           module.getDataLayout().getTypeAllocSize(t) > 256;
  }
  void copy(Type *t, Value *from, Value *to) {
    if (!large(t))
      b.CreateStore(b.CreateLoad(t, from), to);
    else if (auto array = dyn_cast<ArrayType>(t))
      eachElement(array->getNumElements(), [&](Value *i) {
        copy(array->getElementType(), b.CreateGEP(t, from, {b.getInt32(0), i}),
             b.CreateGEP(t, to, {b.getInt32(0), i}));
      });
    else
      for (unsigned i = 0; i < t->getStructNumElements(); ++i)
        copy(t->getStructElementType(i), b.CreateStructGEP(t, from, i),
             b.CreateStructGEP(t, to, i));
  }
  // LLVM splits an aggregate store into one store per scalar, which exhausts
  // the code generator for large arrays. Lower those element by element.
  void store(Value *value, Value *to) {
    auto t = value->getType();
    if (!large(t)) {
      b.CreateStore(value, to);
      return;
    }
    if (auto constant = dyn_cast<Constant>(value)) {
      if (auto array = dyn_cast<ArrayType>(t)) {
        auto first = constant->getAggregateElement(0u);
        bool uniform = true;
        for (uint64_t i = 1;
             uniform && !constant->isNullValue() && i < array->getNumElements();
             ++i)
          uniform = constant->getAggregateElement(i) == first;
        if (uniform) {
          eachElement(array->getNumElements(), [&](Value *i) {
            store(first, b.CreateGEP(t, to, {b.getInt32(0), i}));
          });
          return;
        }
        auto data =
            new GlobalVariable(module, t, true, GlobalValue::PrivateLinkage,
                               constant, "alloy.init");
        data->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
        copy(t, data, to);
        return;
      }
      for (unsigned i = 0; i < t->getStructNumElements(); ++i)
        store(constant->getAggregateElement(i), b.CreateStructGEP(t, to, i));
      return;
    }
    // Copy directly while the source still holds the loaded value.
    if (auto load = dyn_cast<LoadInst>(value);
        load && load->use_empty() && load->getParent() == b.GetInsertBlock()) {
      auto next = load->getNextNode();
      while (next && !next->mayWriteToMemory())
        next = next->getNextNode();
      if (!next) {
        auto from = load->getPointerOperand();
        load->eraseFromParent();
        copy(t, from, to);
        return;
      }
    }
    b.CreateStore(value, to);
  }
  // Large calls and literals build their result in place. The slot callback
  // runs after each part is evaluated. A null result means the value has been
  // stored there. A constant is returned unstored, so that an enclosing
  // literal can stay constant as well.
  using Slot = function_ref<Value *()>;
  Constant *emit(Id id, Slot slot) {
    while (nodes[id].kind == "unary" && nodes[id].value == "#unsafe")
      id = nodes[id].children.front();
    if (owns(id) &&
        (nodes[id].kind == "construct" || nodes[id].kind == "elements")) {
      buildOwned(id, slot());
      return nullptr;
    }
    if (repeatsVariant(id)) {
      auto to = slot();
      Id item = nodes[id].children.front();
      if (!a.cases.contains(item)) {
        eachElement(a.shapes[a.typeIds[id]].length, [&](Value *i) {
          into(item, b.CreateGEP(type(id), to, {b.getInt32(0), i}));
        });
        return nullptr;
      }
      // Nothing reads the payloads, so only the tags are written.
      auto tag = b.getInt8(a.cases.at(item).tag);
      eachElement(a.shapes[a.typeIds[id]].length, [&](Value *i) {
        b.CreateStore(
            tag, b.CreateGEP(type(id), to, {b.getInt32(0), i, b.getInt32(0)}));
      });
      return nullptr;
    }
    if (!inPlace(id)) {
      auto value = expr(id);
      if (auto constant = dyn_cast<Constant>(value))
        return constant;
      store(value, slot());
      return nullptr;
    }
    auto &c = nodes[id].children;
    auto t = type(id);
    if (auto it = a.cases.find(id); it != a.cases.end()) {
      if (it->second.payload) {
        auto payload = [&] { return b.CreateStructGEP(t, slot(), 1); };
        if (auto constant = emit(c.back(), payload))
          store(constant, payload());
      }
      b.CreateStore(b.getInt8(it->second.tag), b.CreateStructGEP(t, slot(), 0));
      return nullptr;
    }
    if (nodes[id].kind == "exchange") {
      exchange(id, slot);
      return nullptr;
    }
    if (nodes[id].kind == "raw") {
      auto from = expr(nodes[id].children.front());
      copy(type(id), from, slot());
      return nullptr;
    }
    if (nodes[id].kind == "call") {
      auto call = capture(id);
      invoke(call, slot());
      return nullptr;
    }
    bool soa = a.shapes[a.typeIds[id]].soa;
    SmallVector<Constant *> fixed(c.size());
    auto part = [&](unsigned i) {
      return b.CreateGEP(t, slot(), {b.getInt32(0), b.getInt32(i)});
    };
    auto column = [&](unsigned field, unsigned i) {
      return b.CreateGEP(t, slot(),
                         {b.getInt32(0), b.getInt32(field), b.getInt32(i)});
    };
    for (unsigned i = 0; i < c.size(); ++i) {
      if (!soa) {
        fixed[i] = emit(c[i], [&] { return part(i); });
        continue;
      }
      AllocaInst *temp = nullptr;
      auto row = type(c[i]);
      fixed[i] = emit(c[i], [&] { return temp ? temp : temp = scratch(row); });
      if (!fixed[i])
        for (unsigned f = 0; f < row->getStructNumElements(); ++f)
          copy(row->getStructElementType(f), b.CreateStructGEP(row, temp, f),
               column(f, i));
    }
    if (all_of(fixed, [](Constant *item) { return item; }))
      return assemble(id, a.typeIds[id], fixed);
    for (unsigned i = 0; i < c.size(); ++i) {
      if (!fixed[i])
        continue;
      if (!soa)
        store(fixed[i], part(i));
      else
        for (unsigned f = 0; f < fixed[i]->getType()->getStructNumElements();
             ++f)
          store(fixed[i]->getAggregateElement(f), column(f, i));
    }
    return nullptr;
  }
  bool repeatsVariant(Id id) const {
    return alloy::repeatsVariant(nodes, a, id);
  }
  void exchange(Id id, Slot slot) {
    auto &c = nodes[id].children;
    auto t = type(id);
    auto place = expr(c[0]);
    auto fresh = scratch(t);
    into(c[1], fresh);
    copy(t, place, slot());
    copy(t, fresh, place);
  }
  bool inPlace(Id id) {
    if (repeatsVariant(id))
      return true;
    auto kind = nodes[id].kind;
    return (kind == "call" || kind == "exchange" || kind == "raw" ||
            kind == "construct" || kind == "elements" ||
            a.cases.contains(id)) &&
           !a.tables.contains(id) && !a.computed.contains(id) &&
           !a.statics.contains(id) && large(type(id));
  }
  // The destination must be unreachable from the expression being evaluated.
  void into(Id id, Value *to) {
    if (auto constant = emit(id, [&] { return to; }))
      store(constant, to);
  }
  Value *pack(Type *t, uint64_t tag, Value *payload) {
    auto slot = scratch(t);
    b.CreateStore(Constant::getNullValue(t), slot);
    b.CreateStore(b.getInt8(tag), b.CreateStructGEP(t, slot, 0));
    if (payload)
      b.CreateStore(payload, b.CreateStructGEP(t, slot, 1));
    return b.CreateLoad(t, slot);
  }
  // Hold a tagged union in memory to read its tag and then its payload.
  struct Held {
    Value *slot;
    Type *type;
  };
  Held hold(Id id) {
    Held sum{scratch(type(id)), type(id)};
    into(id, sum.slot);
    return sum;
  }
  Value *tagOf(const Held &sum) {
    return b.CreateLoad(b.getInt8Ty(),
                        b.CreateStructGEP(sum.type, sum.slot, 0));
  }
  Value *unpack(const Held &sum, Type *payload) {
    return b.CreateLoad(payload, b.CreateStructGEP(sum.type, sum.slot, 1));
  }
  std::map<Id, GlobalVariable *> words;
  Value *atomicAccess(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    auto decl = a.declarations[c.front()];
    auto &word = words[decl];
    if (!word) {
      word = new GlobalVariable(module, b.getInt32Ty(), false,
                                GlobalValue::InternalLinkage,
                                b.getInt32(a.shared.at(decl)),
                                "alloy.shared." + StringRef(nodes[decl].value));
      word->setAlignment(Align(4));
    }
    if (n.value == "atomic_load") {
      preempt();
      return atomicLoad(word);
    }
    auto value = expr(c[1]);
    if (n.value == "atomic_store") {
      preempt();
      if (a.target == Target::CortexM0) {
        b.CreateFence(AtomicOrdering::SequentiallyConsistent,
                      SyncScope::SingleThread);
        auto store = b.CreateStore(value, word, true);
        b.CreateFence(AtomicOrdering::SequentiallyConsistent,
                      SyncScope::SingleThread);
        return store;
      }
      auto store = b.CreateStore(value, word);
      store->setAtomic(AtomicOrdering::SequentiallyConsistent);
      return store;
    }
    return modify(n.value == "atomic_add" ? AtomicRMWInst::Add
                                          : AtomicRMWInst::Xchg,
                  word, value);
  }
  // ARMv6-M has no exclusive accesses, and LLVM would call __atomic functions
  // instead. With one core, an aligned word is read or written at once, and
  // compiler barriers keep the order. See modify for the other operations.
  Value *atomicLoad(Value *word) {
    if (a.target != Target::CortexM0) {
      auto load = b.CreateLoad(b.getInt32Ty(), word);
      load->setAtomic(AtomicOrdering::SequentiallyConsistent);
      return load;
    }
    b.CreateFence(AtomicOrdering::SequentiallyConsistent,
                  SyncScope::SingleThread);
    auto load = b.CreateLoad(b.getInt32Ty(), word, true);
    b.CreateFence(AtomicOrdering::SequentiallyConsistent,
                  SyncScope::SingleThread);
    return load;
  }
  Value *special(const char *code) {
    auto word = b.getInt32Ty();
    return b.CreateCall(
        InlineAsm::get(FunctionType::get(word, {}, false), code, "=r", true));
  }
  // With --basepri, a section only delays interrupts from that priority value
  // on. BASEPRI_MAX ignores a value that would lower the mask, so a section
  // within another one, or within a stricter mask of C code, keeps that one.
  Value *raisePriority() {
    auto word = b.getInt32Ty();
    std::string code = "mrs $0, basepri\n\tmsr basepri_max, $1";
    // An interrupt can still come right after the write on a Cortex-M7 with
    // erratum 837070, and code for a Cortex-M4 runs there too.
    if (a.target == Target::CortexM4)
      code += "\n\tisb";
    return b.CreateCall(InlineAsm::get(FunctionType::get(word, {word}, false),
                                       code, "=&r,r,~{memory}", true),
                        {b.getInt32(a.target.basepri)});
  }
  // BASEPRI does not hold back a handler that is more urgent than its value,
  // and after a reset all of them are. Trap rather than corrupt the state.
  void checkPriority(Id handler) {
    auto vector = a.interrupts.at(handler);
    auto address =
        vector < 16 ? 0xE000ED18 + vector - 4 : 0xE000E400 + vector - 16;
    auto priority = b.CreateLoad(
        b.getInt8Ty(),
        ConstantExpr::getIntToPtr(b.getInt32(address), b.getPtrTy()), true);
    guard(handler, b.CreateICmpULT(priority, b.getInt8(a.target.basepri)),
          "this handler uses a critical section, but its priority is more "
          "urgent than --basepri");
  }
  // Critical sections disable all interrupts with configurable priority by
  // setting PRIMASK. The memory clobber keeps other accesses inside.
  Value *readMask(bool disable) {
    auto word = b.getInt32Ty();
    auto code = InlineAsm::get(FunctionType::get(word, {}, false),
                               disable ? "mrs $0, primask\n\tcpsid i"
                                       : "mrs $0, primask",
                               disable ? "=r,~{memory}" : "=r", true);
    return b.CreateCall(code);
  }
  Function *maskHelper(bool enter) {
    auto &helper = maskHelpers[enter];
    if (helper)
      return helper;
    IRBuilderBase::InsertPointGuard insertion(b);
    auto word = b.getInt32Ty();
    auto signature = enter ? FunctionType::get(word, {}, false)
                           : FunctionType::get(b.getVoidTy(), {word}, false);
    helper = Function::Create(
        signature, Function::InternalLinkage,
        enter ? "alloy.critical.enter" : "alloy.critical.exit", module);
    helper->addFnAttr(Attribute::AlwaysInline);
    helper->setDoesNotThrow();
    SaveAndRestore current(fn, helper);
    b.SetCurrentDebugLocation({});
    b.SetInsertPoint(label("entry"));
    Value *before = nullptr;
    if (a.target != Target::Host) {
      bool level = a.target.basepri;
      if (enter)
        before = level ? raisePriority() : readMask(true);
      else
        restoreMask(fn->getArg(0),
                    level ? "msr basepri, $0" : "msr primask, $0");
    } else {
      preempt();
      if (enter)
        before = b.CreateLoad(word, hostMask());
      b.CreateStore(enter ? b.CreateOr(before, b.getInt32(1)) : fn->getArg(0),
                    hostMask());
      preempt();
    }
    if (enter)
      b.CreateRet(before);
    else
      b.CreateRetVoid();
    return helper;
  }
  std::map<bool, Function *> maskHelpers;

  // Host tests model one interrupt priority, and a second one for urgent
  // handlers, which also run inside a critical section and during another
  // handler. The mask is 1 in a section and 2 if simulate_mask turned all
  // interrupts off. A scheduled handler becomes pending after a number of
  // preemption points and then runs at the first one that has interrupts
  // enabled. Points surround every mask change and
  // precede every atomic or register access.
  struct Simulated {
    GlobalVariable *armed, *delay;
    Function *handler;
    bool urgent;
  };
  std::map<unsigned, Simulated> simulated;
  Function *preemption = nullptr;
  GlobalVariable *maskModel = nullptr;
  GlobalVariable *hostWord(StringRef name) {
    return new GlobalVariable(module, b.getInt32Ty(), false,
                              GlobalValue::InternalLinkage, b.getInt32(0),
                              name);
  }
  GlobalVariable *hostMask() {
    if (!maskModel)
      maskModel = hostWord("alloy.mask");
    return maskModel;
  }
  void preempt() {
    if (!simulating())
      return;
    if (!preemption)
      preemption =
          Function::Create(FunctionType::get(b.getVoidTy(), {}, false),
                           Function::InternalLinkage, "alloy.preempt", module);
    b.CreateCall(preemption);
  }
  Simulated &simulation(Id handler) {
    auto vector = a.interrupts.at(handler);
    auto &entry = simulated[vector];
    if (!entry.handler)
      entry = {hostWord("alloy.armed"), hostWord("alloy.delay"),
               declare(handler), a.urgent.contains(handler)};
    return entry;
  }
  // Emitted last, once every simulated handler is known.
  void lowerPreemption() {
    if (!preemption)
      return;
    fn = preemption;
    b.SetCurrentDebugLocation({});
    b.SetInsertPoint(label("entry"));
    auto word = b.getInt32Ty();
    auto zero = b.getInt32(0);
    for (auto &[vector, s] : simulated) {
      // Count down, and hold at zero while the handler cannot run.
      auto left = b.CreateLoad(word, s.delay);
      auto due = b.CreateICmpEQ(left, zero);
      b.CreateStore(b.CreateSelect(due, zero, b.CreateSub(left, b.getInt32(1))),
                    s.delay);
      b.CreateStore(
          b.CreateSelect(
              b.CreateAnd(due, b.CreateICmpEQ(b.CreateLoad(word, s.armed),
                                              b.getInt32(1))),
              b.getInt32(2), b.CreateLoad(word, s.armed)),
          s.armed);
    }
    auto busy = simulated.empty() ? nullptr : hostWord("alloy.handling");
    for (bool urgent : {true, false})
      for (auto &[vector, s] : simulated) {
        if (s.urgent != urgent)
          continue;
        auto run = label("handle"), next = label("next");
        // What runs now: 1 for a handler and 2 for an urgent one.
        auto running = b.CreateLoad(word, busy);
        auto mask = b.CreateLoad(word, hostMask());
        auto blocked =
            b.CreateAnd(b.CreateOr(mask, running), b.getInt32(urgent ? 2 : 3));
        b.CreateCondBr(b.CreateAnd(b.CreateICmpEQ(blocked, zero),
                                   b.CreateICmpEQ(b.CreateLoad(word, s.armed),
                                                  b.getInt32(2))),
                       run, next);
        b.SetInsertPoint(run);
        b.CreateStore(zero, s.armed);
        b.CreateStore(b.getInt32(urgent ? 2 : 1), busy);
        b.CreateCall(s.handler);
        b.CreateStore(running, busy);
        b.CreateBr(next);
        b.SetInsertPoint(next);
      }
    b.CreateRetVoid();
  }
  Value *interruptOp(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.value == "interrupts_masked") {
      auto masked = b.CreateICmpNE(
          a.target == Target::Host ? b.CreateLoad(b.getInt32Ty(), hostMask())
                                   : readMask(false),
          b.getInt32(0));
      if (!a.target.basepri)
        return masked;
      // Zero turns BASEPRI off. A higher value holds back less than a section.
      auto level = b.CreateSub(special("mrs $0, basepri"), b.getInt32(1));
      return b.CreateOr(masked,
                        b.CreateICmpULT(level, b.getInt32(a.target.basepri)));
    }
    if (!simulating())
      throw HostOnly{};
    if (n.value == "simulate_mask") {
      auto masked = b.CreateSelect(expr(c[0]), b.getInt32(2), b.getInt32(0));
      auto store = b.CreateStore(masked, hostMask());
      preempt();
      return store;
    }
    auto &s = simulation(a.declarations[c[0]]);
    if (n.value == "simulate_pending")
      return b.CreateICmpNE(b.CreateLoad(b.getInt32Ty(), s.armed),
                            b.getInt32(0));
    b.CreateStore(expr(c[1]), s.delay);
    return b.CreateStore(b.getInt32(1), s.armed);
  }
  // Reserve the fixed part of the frame and jump to the saved state. The
  // arguments then become owned locals, so cancelling a call that never ran
  // releases them as well.
  void openTask(Id id) {
    auto &entryBlock = fn->getEntryBlock();
    for (auto field : task->header->elements())
      task->fixed.push_back(
          IRBuilder<>(&entryBlock, entryBlock.begin()).CreateAlloca(field));
    auto start = label("start"), invalid = label("invalid");
    b.SetInsertPoint(&entryBlock);
    task->dispatch = b.CreateSwitch(
        b.CreateLoad(b.getInt32Ty(), task->fixed.front()), invalid);
    task->dispatch->addCase(b.getInt32(0), start);
    b.SetInsertPoint(invalid);
    b.CreateUnreachable();
    b.SetInsertPoint(start);
    auto &parts = nodes[id].children;
    bool returns = a.types[id] != "void";
    for (size_t i = 1; i + returns < task->fixed.size(); ++i)
      place(parts[i - 1], task->fixed[i], i);
    if (returns) {
      resultSlot = task->fixed.back();
      resultType = type(id);
    }
    abandon();
  }
  void abandon(Function *child = nullptr, Value *frame = nullptr) {
    auto yes = label("abandon"), no = label("proceed");
    b.CreateCondBr(fn->getArg(1), yes, no);
    b.SetInsertPoint(yes);
    if (child)
      resumeTask(child, frame, true);
    cleanup(0);
    leave();
    b.SetInsertPoint(no);
  }
  void suspend(Function *child = nullptr, Value *frame = nullptr) {
    auto resume = label("resume");
    auto &points = task->suspensions;
    auto state = b.getInt32(points.size() + 1);
    b.CreateStore(state, task->fixed.front());
    points.emplace_back(b.GetInsertBlock(), resume);
    b.CreateRet(b.getFalse());
    task->dispatch->addCase(state, resume);
    b.SetInsertPoint(resume);
    abandon(child, frame);
  }
  Value *resumeTask(Function *callee, Value *frame, bool cancel) {
    auto call = b.CreateCall(callee, {frame, b.getInt1(cancel)});
    call->setAttributes(callee->getAttributes());
    return call;
  }
  // Evaluate all arguments before touching the frame, which a nested await
  // in one of them may still be using.
  SmallVector<Value *> taskArguments(Id call) {
    auto &c = nodes[call].children;
    auto first = deferred.size();
    SmallVector<Value *> arguments;
    for (size_t i = 1; i < c.size(); ++i) {
      auto slot = scratch(type(c[i]));
      into(c[i], slot);
      if (owns(c[i]))
        protect(c[i], slot);
      arguments.push_back(slot);
    }
    deferred.resize(first);
    return arguments;
  }
  void fillFrame(StructType *header, Value *frame, ArrayRef<Value *> args) {
    b.CreateStore(b.getInt32(0), b.CreateStructGEP(header, frame, 0));
    for (unsigned i = 0; i < args.size(); ++i)
      copy(header->getElementType(i + 1), args[i],
           b.CreateStructGEP(header, frame, i + 1));
  }
  Value *await(Id id) {
    auto call = nodes[id].children.front();
    auto target = a.declarations[nodes[call].children.front()];
    auto callee = declare(target);
    auto header = tasks.at(target).header;
    auto arguments = taskArguments(call);
    task->awaited.insert(target);
    // Only one call is awaited at a time, so all of them share one slot. Its
    // size is set once their frames are known.
    if (!task->child)
      task->child = scratch(ArrayType::get(b.getInt64Ty(), 0));
    auto frame = task->child;
    b.CreateIntrinsic(Intrinsic::lifetime_start, {b.getPtrTy()}, {frame});
    fillFrame(header, frame, arguments);
    auto poll = label("await"), wait = label("await.wait"),
         done = label("await.done");
    b.CreateBr(poll);
    b.SetInsertPoint(poll);
    b.CreateCondBr(resumeTask(callee, frame, false), done, wait);
    b.SetInsertPoint(wait);
    suspend(callee, frame);
    b.CreateBr(poll);
    b.SetInsertPoint(done);
    if (a.types[id] == "void")
      return nullptr;
    return b.CreateLoad(
        type(id),
        b.CreateStructGEP(header, frame, header->getNumElements() - 1));
  }
  // Register before checking the condition. An interrupt in between then
  // marks this task ready, and the executor polls it once more.
  Value *awaitEvent(Id id) {
    auto current = b.CreateLoad(b.getInt32Ty(), taskWord("current"));
    if (nodes[id].kind == "await-yield") {
      modify(AtomicRMWInst::Or, taskWord("ready"), current);
      suspend();
      return nullptr;
    }
    auto check = label("until"), wait = label("until.wait"),
         done = label("until.done");
    b.CreateBr(check);
    b.SetInsertPoint(check);
    modify(AtomicRMWInst::Or, eventWord(a.declarations[id]),
           b.CreateLoad(b.getInt32Ty(), taskWord("current")));
    b.CreateCondBr(expr(nodes[id].children.front()), done, wait);
    b.SetInsertPoint(wait);
    suspend();
    b.CreateBr(check);
    b.SetInsertPoint(done);
    return nullptr;
  }
  Value *modify(AtomicRMWInst::BinOp op, Value *word, Value *value) {
    preempt();
    if (a.target != Target::CortexM0)
      return b.CreateAtomicRMW(op, word, value, Align(4),
                               AtomicOrdering::SequentiallyConsistent);
    // On ARMv6-M, no interrupt can come between the load and the store.
    auto mask = readMask(true);
    auto before = b.CreateLoad(b.getInt32Ty(), word, true);
    auto after = op == AtomicRMWInst::Add  ? b.CreateAdd(before, value)
                 : op == AtomicRMWInst::Or ? b.CreateOr(before, value)
                                           : value;
    b.CreateStore(after, word, true);
    restoreMask(mask);
    return before;
  }
  void restoreMask(Value *mask, const char *code = "msr primask, $0") {
    auto word = b.getInt32Ty();
    b.CreateCall(InlineAsm::get(FunctionType::get(b.getVoidTy(), {word}, false),
                                code, "r,~{memory}", true),
                 {mask});
  }
  std::map<std::string, GlobalVariable *> taskWords;
  GlobalVariable *zeroWord(const std::string &name) {
    auto &word = taskWords[name];
    if (!word) {
      word = hostWord(name);
      word->setAlignment(Align(4));
    }
    return word;
  }
  // The executor keeps one bit per slot. `ready` holds tasks to poll,
  // `current` the running task, and each event those waiting for it.
  GlobalVariable *taskWord(StringRef name) {
    return zeroWord("alloy.task." + name.str());
  }
  GlobalVariable *eventWord(Id decl) {
    return zeroWord("alloy.event." + std::string(nodes[decl].value));
  }
  std::map<std::string, Function *> executor;
  Function *executorFunction(StringRef name, Type *result,
                             ArrayRef<Type *> params = {}) {
    auto &f = executor[name.str()];
    if (!f) {
      f = Function::Create(FunctionType::get(result, params, false),
                           Function::InternalLinkage, "alloy.task." + name,
                           module);
      if (a.target != Target::Host) {
        f->setDoesNotThrow();
        f->addFnAttr("no-builtins");
      }
      if (a.optimization == "-Os" || a.optimization == "-Oz")
        f->addFnAttr(Attribute::OptimizeForSize);
      if (a.optimization == "-Oz")
        f->addFnAttr(Attribute::MinSize);
    }
    return f;
  }
  Function *reserveSlot() {
    return executorFunction("reserve", b.getInt32Ty());
  }
  Function *slotFrame() {
    return executorFunction("frame", b.getPtrTy(), {b.getInt32Ty()});
  }
  Function *startSlot() {
    return executorFunction("start", b.getInt32Ty(),
                            {b.getInt32Ty(), b.getInt8Ty()});
  }
  Function *dispatchSlot() {
    return executorFunction("dispatch", b.getInt1Ty(),
                            {b.getInt32Ty(), b.getInt1Ty()});
  }
  std::vector<Id> spawnable;
  Value *spawn(Id id) {
    auto call = nodes[id].children.front();
    auto target = a.declarations[nodes[call].children.front()];
    declare(target);
    auto arguments = taskArguments(call);
    auto found = std::ranges::find(spawnable, target);
    auto kind = found - spawnable.begin() + 1;
    if (found == spawnable.end())
      spawnable.push_back(target);
    auto t = type(id);
    auto out = scratch(t);
    b.CreateStore(Constant::getNullValue(t), out);
    auto slot = b.CreateCall(reserveSlot());
    auto full = label("spawn.full"), free = label("spawn"),
         end = label("spawn.end");
    b.CreateCondBr(b.CreateICmpEQ(slot, b.getInt32(a.capacity)), full, free);
    b.SetInsertPoint(full);
    b.CreateStore(b.getInt8(0), b.CreateStructGEP(t, out, 0));
    for (size_t i = arguments.size(); i > 0; --i)
      if (auto arg = nodes[call].children[i]; owns(arg))
        b.CreateCall(dropHelper(arg, a.typeIds[arg]), {arguments[i - 1]});
    b.CreateBr(end);
    b.SetInsertPoint(free);
    fillFrame(tasks.at(target).header, b.CreateCall(slotFrame(), {slot}),
              arguments);
    b.CreateStore(b.CreateCall(startSlot(), {slot, b.getInt8(kind)}),
                  b.CreateStructGEP(t, out, 1));
    b.CreateStore(b.getInt8(1), b.CreateStructGEP(t, out, 0));
    b.CreateBr(end);
    b.SetInsertPoint(end);
    return b.CreateLoad(t, out);
  }
  Value *taskOp(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.value == "task_spawn")
      return spawn(id);
    if (n.value == "event_signal") {
      auto waiting = modify(AtomicRMWInst::Xchg,
                            eventWord(a.declarations[c[0]]), b.getInt32(0));
      return modify(AtomicRMWInst::Or, taskWord("ready"), waiting);
    }
    if (n.value == "task_ready") {
      preempt();
      return b.CreateICmpNE(atomicLoad(taskWord("ready")), b.getInt32(0));
    }
    auto name = StringRef(n.value).drop_front(5);
    if (c.empty())
      return b.CreateCall(executorFunction(name, b.getInt1Ty()));
    return b.CreateCall(executorFunction(name, b.getInt1Ty(), {b.getInt32Ty()}),
                        {expr(c[0])});
  }
  void lowerExecutor() {
    if (executor.empty())
      return;
    uint64_t size = 8;
    for (auto id : spawnable)
      size = std::max(size, tasks.at(id).size);
    auto count = b.getInt32(a.capacity);
    auto word = b.getInt32Ty(), byte = b.getInt8Ty();
    auto table = [&](Type *element, StringRef name) {
      auto t = ArrayType::get(element, a.capacity);
      return new GlobalVariable(module, t, false, GlobalValue::InternalLinkage,
                                Constant::getNullValue(t),
                                "alloy.task." + name);
    };
    auto frames = table(ArrayType::get(b.getInt64Ty(), size / 8), "frames");
    auto kinds = table(byte, "kinds"), ids = table(word, "ids");
    auto at = [&](GlobalVariable *global, Value *slot) {
      return b.CreateGEP(global->getValueType(), global, {b.getInt32(0), slot});
    };
    // An identifier holds the slot in its low five bits, and above them a
    // count of how often the slot has been released.
    constexpr uint32_t generations = (1u << 27) - 1;
    auto release = [&](Value *slot) {
      auto id = b.CreateAdd(b.CreateLoad(word, at(ids, slot)), b.getInt32(1));
      b.CreateStore(b.CreateAnd(id, generations), at(ids, slot));
    };
    auto open = [&](Function *f) {
      fn = f;
      b.SetCurrentDebugLocation({});
      b.SetInsertPoint(label("entry"));
    };
    auto occupied = [&](Value *slot) {
      return b.CreateICmpNE(b.CreateLoad(byte, at(kinds, slot)), b.getInt8(0));
    };
    auto eachSlot = [&](auto body) {
      auto before = b.GetInsertBlock();
      auto loop = label("slot"), next = label("next"), end = label("end");
      b.CreateBr(loop);
      b.SetInsertPoint(loop);
      auto slot = b.CreatePHI(word, 2);
      slot->addIncoming(b.getInt32(0), before);
      body(slot, next);
      b.SetInsertPoint(next);
      auto following = b.CreateAdd(slot, b.getInt32(1));
      slot->addIncoming(following, next);
      b.CreateCondBr(b.CreateICmpEQ(following, count), end, loop);
      b.SetInsertPoint(end);
    };
    // True if the identifier names a task that has not finished.
    auto active = [&](Value *id, BasicBlock *no) {
      auto known = label("known"), used = label("used");
      auto slot = b.CreateAnd(id, 31);
      b.CreateCondBr(b.CreateICmpULT(slot, count), known, no);
      b.SetInsertPoint(known);
      auto same = b.CreateICmpEQ(b.CreateLoad(word, at(ids, slot)),
                                 b.CreateLShr(id, 5));
      b.CreateCondBr(b.CreateAnd(same, occupied(slot)), used, no);
      b.SetInsertPoint(used);
      return slot;
    };
    if (executor.contains("active")) {
      open(executor.at("active"));
      auto no = label("inactive");
      active(fn->getArg(0), no);
      b.CreateRet(b.getTrue());
      b.SetInsertPoint(no);
      b.CreateRet(b.getFalse());
    }
    if (executor.contains("cancel")) {
      auto f = executor.at("cancel");
      auto run = dispatchSlot();
      open(f);
      auto no = label("inactive"), yes = label("cancel");
      auto slot = active(f->getArg(0), no);
      auto self = b.CreateAnd(b.CreateLoad(word, taskWord("current")),
                              b.CreateShl(b.getInt32(1), slot));
      b.CreateCondBr(b.CreateICmpEQ(self, b.getInt32(0)), yes, no);
      b.SetInsertPoint(yes);
      // Retire the identifier first. Destructors may try to cancel again.
      release(slot);
      b.CreateCall(run, {slot, b.getTrue()});
      b.CreateStore(b.getInt8(0), at(kinds, slot));
      b.CreateRet(b.getTrue());
      b.SetInsertPoint(no);
      b.CreateRet(b.getFalse());
    }
    if (executor.contains("poll")) {
      auto f = executor.at("poll");
      auto run = dispatchSlot();
      open(f);
      // Clear the set before polling, so that a wakeup during a poll counts
      // for the next round.
      auto pending =
          modify(AtomicRMWInst::Xchg, taskWord("ready"), b.getInt32(0));
      eachSlot([&](Value *slot, BasicBlock *next) {
        auto yes = label("poll"), done = label("done");
        auto bit = b.CreateShl(b.getInt32(1), slot);
        auto woken = b.CreateICmpNE(b.CreateAnd(pending, bit), b.getInt32(0));
        b.CreateCondBr(b.CreateAnd(woken, occupied(slot)), yes, next);
        b.SetInsertPoint(yes);
        b.CreateStore(bit, taskWord("current"));
        auto finished = b.CreateCall(run, {slot, b.getFalse()});
        b.CreateStore(b.getInt32(0), taskWord("current"));
        b.CreateCondBr(finished, done, next);
        b.SetInsertPoint(done);
        release(slot);
        b.CreateStore(b.getInt8(0), at(kinds, slot));
        b.CreateBr(next);
      });
      b.CreateRet(b.CreateICmpNE(pending, b.getInt32(0)));
    }
    if (executor.contains("reserve")) {
      open(executor.at("reserve"));
      eachSlot([&](Value *slot, BasicBlock *next) {
        auto free = label("free");
        b.CreateCondBr(occupied(slot), next, free);
        b.SetInsertPoint(free);
        b.CreateRet(slot);
      });
      b.CreateRet(count);
      open(executor.at("start"));
      auto slot = fn->getArg(0);
      b.CreateStore(fn->getArg(1), at(kinds, slot));
      modify(AtomicRMWInst::Or, taskWord("ready"),
             b.CreateShl(b.getInt32(1), slot));
      b.CreateRet(
          b.CreateOr(b.CreateShl(b.CreateLoad(word, at(ids, slot)), 5), slot));
    }
    if (executor.contains("dispatch")) {
      auto f = executor.at("dispatch");
      auto frame = slotFrame();
      open(f);
      auto none = label("none");
      auto choose = b.CreateSwitch(b.CreateLoad(byte, at(kinds, f->getArg(0))),
                                   none, spawnable.size());
      auto address = b.CreateCall(frame, {f->getArg(0)});
      address->moveBefore(choose->getIterator());
      for (size_t i = 0; i < spawnable.size(); ++i) {
        auto run = label("run");
        choose->addCase(b.getInt8(i + 1), run);
        b.SetInsertPoint(run);
        auto callee = functions.at(spawnable[i]);
        auto call = b.CreateCall(callee, {address, f->getArg(1)});
        call->setAttributes(callee->getAttributes());
        b.CreateRet(call);
      }
      b.SetInsertPoint(none);
      b.CreateUnreachable();
    }
    if (executor.contains("frame")) {
      open(executor.at("frame"));
      b.CreateRet(at(frames, fn->getArg(0)));
    }
  }

  // Follow a local's address through its users. Returns false if the address
  // could be used later without appearing here.
  static bool trackAddress(AllocaInst *slot,
                           std::map<Instruction *, bool> &reads,
                           const DataLayout &layout) {
    std::vector<Value *> work{slot};
    std::set<Value *> seen{slot};
    auto follow = [&](Value *v) {
      if (seen.insert(v).second)
        work.push_back(v);
    };
    while (!work.empty()) {
      auto value = work.back();
      work.pop_back();
      for (auto &use : value->uses()) {
        auto user = cast<Instruction>(use.getUser());
        if (isa<GetElementPtrInst, PHINode, SelectInst, InsertValueInst,
                ExtractValueInst>(user))
          follow(user);
        else if (isa<LoadInst>(user))
          reads[user] = true;
        else if (auto store = dyn_cast<StoreInst>(user)) {
          if (use.getOperandNo() != StoreInst::getPointerOperandIndex())
            return false;
          // A partial write neither needs nor replaces all older contents.
          if (value == slot &&
              layout.getTypeStoreSize(store->getValueOperand()->getType()) >=
                  layout.getTypeStoreSize(slot->getAllocatedType()))
            reads.try_emplace(user, false);
        } else if (auto call = dyn_cast<CallBase>(user)) {
          if (call->getIntrinsicID() == Intrinsic::lifetime_start) {
            reads.try_emplace(user, false);
            continue;
          }
          reads[user] = true;
          auto callee = call->getCalledFunction();
          auto result = call->getType();
          if ((callee && callee->isDeclaration() && !callee->isIntrinsic()) ||
              result->isPointerTy() || result->isStructTy())
            return false;
        } else
          return false;
      }
    }
    return true;
  }
  // Split the function at its suspensions. Values needed on both sides move
  // to the frame, and everything else stays on the stack.
  void buildFrame(Task &t) {
    if (t.size)
      return;
    uint64_t nested = 0;
    for (auto id : t.awaited) {
      buildFrame(tasks.at(id));
      nested = std::max(nested, tasks.at(id).size);
    }
    auto &layout = module.getDataLayout();
    auto &body = *t.poll;
    auto &first = body.getEntryBlock();

    // Code after a return may suspend, although it never runs.
    std::map<BasicBlock *, BasicBlock *> resumes(t.suspensions.begin(),
                                                 t.suspensions.end());
    auto successors = [&](BasicBlock *block) {
      SmallVector<BasicBlock *> out;
      if (block == &first)
        out.push_back(
            t.dispatch->findCaseValue(b.getInt32(0))->getCaseSuccessor());
      else
        for (auto next : llvm::successors(block))
          out.push_back(next);
      if (auto it = resumes.find(block); it != resumes.end())
        out.push_back(it->second);
      return out;
    };
    std::set<BasicBlock *> live{&first};
    std::vector<BasicBlock *> work{&first};
    while (!work.empty()) {
      auto block = work.back();
      work.pop_back();
      for (auto next : successors(block))
        if (live.insert(next).second)
          work.push_back(next);
    }
    for (auto &[from, resume] : t.suspensions)
      if (!live.contains(from)) {
        auto value = t.dispatch->findCaseDest(resume);
        if (value)
          t.dispatch->removeCase(t.dispatch->findCaseValue(value));
      }
    std::erase_if(t.suspensions,
                  [&](auto &point) { return !live.contains(point.first); });
    EliminateUnreachableBlocks(body);

    if (t.child) {
      t.child->setAllocatedType(ArrayType::get(b.getInt64Ty(), nested / 8));
      t.child->setAlignment(Align(8));
    }
    // Temporaries of an expression that suspends need memory as well.
    DominatorTree dominators(body);
    std::vector<Instruction *> split;
    for (auto &block : body)
      for (auto &inst : block)
        if (!isa<AllocaInst>(inst) && any_of(inst.uses(), [&](Use &use) {
              return !dominators.dominates(&inst, use);
            }))
          split.push_back(&inst);
    for (auto inst : split)
      DemoteRegToStack(*inst, false, first.begin());

    std::vector<AllocaInst *> members(t.fixed);
    std::vector<AllocaInst *> spills, markers;
    for (auto &inst : first) {
      auto slot = dyn_cast<AllocaInst>(&inst);
      if (!slot || std::ranges::find(t.fixed, slot) != t.fixed.end())
        continue;
      std::map<Instruction *, bool> reads;
      bool needed = !trackAddress(slot, reads, layout);
      if (needed)
        needed = !t.suspensions.empty();
      else if (!t.suspensions.empty()) {
        // What each block does with the old contents first, if anything.
        std::map<BasicBlock *, bool> effect;
        for (auto &block : body)
          for (auto &user : block)
            if (auto it = reads.find(&user); it != reads.end()) {
              effect[&block] = it->second;
              break;
            }
        std::set<BasicBlock *> needs;
        for (bool changed = true; changed;) {
          changed = false;
          for (auto &block : body) {
            if (needs.contains(&block))
              continue;
            auto it = effect.find(&block);
            bool uses = it != effect.end()
                            ? it->second
                            : any_of(successors(&block), [&](BasicBlock *next) {
                                return needs.contains(next);
                              });
            if (uses)
              changed = needs.insert(&block).second;
          }
        }
        needed = std::ranges::any_of(t.suspensions, [&](auto &point) {
          return needs.contains(point.second);
        });
      }
      if (needed)
        spills.push_back(slot);
    }
    for (auto &block : body)
      for (auto &inst : make_early_inc_range(block))
        if (auto call = dyn_cast<CallBase>(&inst);
            call && call->getIntrinsicID() == Intrinsic::lifetime_start)
          call->eraseFromParent();
    std::ranges::stable_sort(spills, [&](auto x, auto y) {
      return layout.getABITypeAlign(x->getAllocatedType()) >
             layout.getABITypeAlign(y->getAllocatedType());
    });
    members.insert(members.end(), spills.begin(), spills.end());
    SmallVector<Type *> fields;
    for (auto member : members)
      fields.push_back(member->getAllocatedType());
    auto frame = StructType::get(context, fields);
    t.size = alignTo(layout.getTypeAllocSize(frame), 8);
    IRBuilder<> top(&first, first.getFirstNonPHIOrDbgOrAlloca());
    for (unsigned i = 0; i < members.size(); ++i) {
      auto address = top.CreateStructGEP(frame, body.getArg(0), i);
      address->takeName(members[i]);
      members[i]->replaceAllUsesWith(address);
      members[i]->eraseFromParent();
    }
  }
  void vectorEntry(Id id) {
    if (a.target == Target::Host)
      fail(id, "interrupt vectors require a Cortex-M target");
    auto handler = declare(id);
    auto slot = std::to_string(a.interrupts.at(id));
    auto entry = new GlobalVariable(module, b.getPtrTy(), true,
                                    GlobalValue::ExternalLinkage, handler,
                                    "alloy.vector." + slot);
    entry->setSection(".alloy.vector." + slot);
    // Startup code can refer to this name weakly to fill in a default handler.
    GlobalAlias::create("alloy.handler." + slot, handler);
    entry->setAlignment(Align(4));
  }
  std::map<uint64_t, GlobalVariable *> mocks;
  Value *registerAccess(Id id) {
    auto &c = nodes[id].children;
    auto decl = a.declarations[c.front()];
    auto address = a.registers.at(decl).address;
    auto t = type(decl);
    Value *ptr;
    if (simulating()) {
      auto &mock = mocks[address];
      if (!mock)
        mock = new GlobalVariable(module, b.getInt32Ty(), false,
                                  GlobalValue::InternalLinkage, b.getInt32(0),
                                  "alloy.mock");
      ptr = mock;
    } else {
      if (a.target == Target::Host)
        fail(id, "register access needs an embedded target or test mode");
      ptr = ConstantExpr::getIntToPtr(b.getInt32(address), b.getPtrTy());
    }
    if (c.size() == 1) {
      preempt();
      return b.CreateLoad(t, ptr, true);
    }
    auto value = expr(c[1]);
    preempt();
    return b.CreateStore(value, ptr, true);
  }
  std::map<Id, GlobalVariable *> metadata;
  Constant *labelBytes(Text value) {
    auto data = b.CreateGlobalString(StringRef(value), "", 0, &module);
    return ConstantStruct::getAnon(
        {data, ConstantInt::get(b.getIntNTy(a.pointerBits()), value.size())});
  }
  Value *readMetadata(Id id) {
    auto &n = nodes[id];
    auto decl = a.records.at(a.shapes[a.typeIds[n.children[0]]].name);
    auto &fields = nodes[decl].children;
    auto index = wideIndex(n.children[1]);
    guard(id, b.CreateICmpUGE(index, b.getInt64(fields.size())),
          "field index out of bounds");
    if (fields.empty())
      return Constant::getNullValue(type(id));
    auto &table = metadata[decl];
    if (!table) {
      auto layout = module.getDataLayout().getStructLayout(
          cast<StructType>(type(n.children[0])));
      SmallVector<Constant *> rows;
      for (auto field : fields) {
        auto offset = ConstantInt::get(b.getIntNTy(a.pointerBits()),
                                       layout->getElementOffset(rows.size()));
        rows.push_back(ConstantStruct::getAnon(
            {labelBytes(nodes[field].value), labelBytes(a.fieldTypes.at(field)),
             offset}));
      }
      auto t = ArrayType::get(rows.front()->getType(), rows.size());
      table =
          new GlobalVariable(module, t, true, GlobalValue::InternalLinkage,
                             ConstantArray::get(t, rows),
                             "alloy.reflect." + StringRef(nodes[decl].value));
    }
    unsigned column = n.value == "field_name"   ? 0
                      : n.value == "field_type" ? 1
                                                : 2;
    auto ptr = b.CreateGEP(table->getValueType(), table,
                           {b.getInt32(0), index, b.getInt32(column)});
    return b.CreateLoad(type(id), ptr);
  }
  std::map<Analysis::Table, GlobalVariable *> tables;
  Value *object(Id id) {
    auto key = a.objects.at(id);
    auto &table = tables[key];
    if (!table) {
      SmallVector<Constant *> entries;
      for (auto fn : a.vtables.at(key))
        entries.push_back(declare(fn));
      auto ty = ArrayType::get(b.getPtrTy(), entries.size());
      table = new GlobalVariable(module, ty, true, GlobalValue::PrivateLinkage,
                                 ConstantArray::get(ty, entries),
                                 "alloy.vtable." + std::string(key.first) +
                                     "." + std::string(key.second));
    }
    auto data = expr(nodes[id].children[0]);
    auto obj = b.CreateInsertValue(PoisonValue::get(type(id)), data, 0);
    return b.CreateInsertValue(obj, table, 1);
  }
  Value *dynamicCall(Id id) {
    auto &args = nodes[id].children;
    auto receiver = expr(nodes[args[0]].children[0]);
    auto table = b.CreateExtractValue(receiver, 1);
    auto slot =
        b.CreateGEP(b.getPtrTy(), table, b.getInt32(a.dynamicCalls.at(id)));
    auto fn = b.CreateLoad(b.getPtrTy(), slot);
    SmallVector<Value *> values{b.CreateExtractValue(receiver, 0)};
    SmallVector<Type *> params{b.getPtrTy()};
    for (size_t i = 1; i < args.size(); ++i) {
      values.push_back(expr(args[i]));
      params.push_back(type(args[i]));
    }
    auto ret = type(id);
    auto call = b.CreateCall(FunctionType::get(ret, params, false), fn, values);
    if (ret->isIntegerTy() && ret->getIntegerBitWidth() < 32)
      call->addRetAttr(extension(a.types[id]));
    for (unsigned i = 1; i < params.size(); ++i)
      if (params[i]->isIntegerTy() && params[i]->getIntegerBitWidth() < 32)
        call->addParamAttr(i, extension(a.types[args[i]]));
    return call;
  }
  // Whether the FPU has instructions that round an f32. LLVM would otherwise
  // call a function of the C library.
  bool hasRounding(Type *t) const {
    return t->isFloatTy() && hardFloat(a.target) &&
           (a.target == Target::CortexM33 ||
            StringRef(a.target.cpu).starts_with("cortex-m7"));
  }
  Value *rounding(Text op, Value *x) {
    auto t = x->getType();
    if (hasRounding(t))
      return b.CreateUnaryIntrinsic(op == "floor"   ? Intrinsic::floor
                                    : op == "ceil"  ? Intrinsic::ceil
                                    : op == "round" ? Intrinsic::round
                                                    : Intrinsic::trunc,
                                    x);
    // Clears the bits after the point. How many there are depends on the
    // exponent. Infinity and NaN have none.
    auto &format = t->getFltSemantics();
    unsigned width = t->getScalarSizeInBits(),
             fraction = APFloat::semanticsPrecision(format) - 1;
    int bias = APFloat::semanticsMaxExponent(format);
    auto word = b.getIntNTy(width);
    auto number = [&](uint64_t value) { return ConstantInt::get(word, value); };
    auto bits = b.CreateBitCast(x, word);
    auto exponent =
        b.CreateAnd(b.CreateLShr(bits, fraction),
                    number((uint64_t(1) << (width - fraction - 1)) - 1));
    auto whole = b.CreateSub(exponent, number(bias));
    auto sign =
        b.CreateAnd(bits, ConstantInt::get(context, APInt::getSignMask(width)));
    // The count is masked, as both sides of a select are evaluated.
    auto after = b.CreateLShr(number((uint64_t(1) << fraction) - 1),
                              b.CreateAnd(whole, number(width - 1)));
    // Away from zero, add to the magnitude first. A carry into the exponent
    // gives the next power of two.
    Value *sum = bits, *less = sign;
    auto one = b.CreateOr(sign, number(uint64_t(bias) << fraction));
    if (op == "round") {
      sum = b.CreateAdd(bits,
                        b.CreateLShr(number(uint64_t(1) << (fraction - 1)),
                                     b.CreateAnd(whole, number(width - 1))));
      less =
          b.CreateSelect(b.CreateICmpEQ(exponent, number(bias - 1)), one, sign);
    } else if (op != "trunc") {
      auto negative = b.CreateICmpNE(sign, number(0));
      auto away = op == "floor" ? negative : b.CreateNot(negative);
      sum = b.CreateSelect(away, b.CreateAdd(bits, after), bits);
      auto zero = b.CreateICmpEQ(bits, sign);
      less = b.CreateSelect(b.CreateAnd(away, b.CreateNot(zero)), one, sign);
    }
    auto cut = b.CreateAnd(sum, b.CreateNot(after));
    // The magnitude is less than one.
    auto small = b.CreateICmpULT(exponent, number(bias));
    auto integral = b.CreateICmpUGE(exponent, number(bias + fraction));
    return b.CreateBitCast(
        b.CreateSelect(small, less, b.CreateSelect(integral, bits, cut)), t);
  }
  // Both limits of the range are powers of two, or one less, so they are exact
  // in floating point. A comparison with NaN is false.
  Value *narrowFloat(Id id) {
    Id arg = nodes[id].children[1];
    // Conversion drops the fraction by itself.
    bool whole = nodes[arg].kind == "builtin" && nodes[arg].value != "copy",
         cut = whole && nodes[arg].value == "trunc";
    auto x = expr(cut ? nodes[arg].children[0] : arg);
    auto t = x->getType();
    auto to = cast<IntegerType>(type(id));
    bool sign = a.types[id].starts_with('i');
    unsigned bits = to->getBitWidth();
    auto &format = t->getFltSemantics();
    auto end = APFloat(format, 1);
    end = scalbn(end, bits - sign, APFloat::rmNearestTiesToEven);
    auto low = sign ? neg(end) : APFloat::getZero(format);
    // Anything above one less than the lowest value fits without its fraction.
    // If that is not exact, no number lies in between.
    auto below = low;
    bool open = below.subtract(APFloat(format, 1),
                               APFloat::rmNearestTiesToEven) == APFloat::opOK;
    if (open)
      low = below;
    auto first = ConstantFP::get(context, low);
    auto above = open ? b.CreateFCmpOGT(x, first) : b.CreateFCmpOGE(x, first);
    auto fits =
        b.CreateAnd(above, b.CreateFCmpOLT(x, ConstantFP::get(context, end)));
    if (testing)
      guard(id, b.CreateFCmpUNO(x, x), "cannot narrow NaN to an integer");
    guard(id, b.CreateNot(fits),
          "value is out of range for " + std::string(a.types[id]));
    auto result = sign ? b.CreateFPToSI(x, to) : b.CreateFPToUI(x, to);
    if (!whole) {
      auto back = sign ? b.CreateSIToFP(result, t) : b.CreateUIToFP(result, t);
      guard(id, b.CreateFCmpUNE(back, x),
            "value has a fraction, which trunc can drop");
    }
    return result;
  }
  Value *pointerCall(Id id) {
    auto &args = nodes[id].children;
    auto callee = expr(args[0]);
    guard(id, b.CreateIsNull(callee), "call of a null function pointer");
    auto &types =
        a.signatures.find(a.shapes[a.shapes[a.typeIds[args[0]]].element].name)
            ->second;
    SmallVector<Value *> values;
    SmallVector<Type *> params;
    for (size_t i = 1; i < args.size(); ++i) {
      values.push_back(expr(args[i]));
      params.push_back(lowerType(id, types[i - 1]));
    }
    auto ret = type(id);
    auto call =
        b.CreateCall(FunctionType::get(ret, params, false), callee, values);
    if (a.target != Target::Host)
      call->setDoesNotThrow();
    // As in a direct call of C, small integers are extended.
    if (ret->isIntegerTy() && ret->getIntegerBitWidth() < 32)
      call->addRetAttr(extension(a.types[id]));
    for (unsigned i = 0; i < params.size(); ++i)
      if (params[i]->isIntegerTy() && params[i]->getIntegerBitWidth() < 32)
        call->addParamAttr(i, extension(a.shapes[types[i]].name));
    return call;
  }
  Value *expr(Id id) {
    if (a.objects.contains(id))
      return object(id);
    if (auto value = a.statics.find(id); value != a.statics.end())
      return folded(id, a.typeIds[id], value->second);
    if (a.dynamicCalls.contains(id))
      return dynamicCall(id);
    if (a.pointerCalls.contains(id))
      return pointerCall(id);
    if (nodes[id].kind == "metadata")
      return readMetadata(id);
    if (auto it = a.propagatedErrors.find(id); it != a.propagatedErrors.end()) {
      auto value = hold(nodes[id].children.front());
      auto good = label("try.ok"), bad = label("try.return");
      // Only an Option has no error to propagate. Its .Some has tag one.
      bool option = !it->second;
      auto tag = tagOf(value);
      b.CreateCondBr(b.CreateICmpEQ(tag, b.getInt8(option)), good, bad);
      b.SetInsertPoint(bad);
      // Success and failure payloads can have different sizes and alignment
      // in the caller. Repack the error using the caller's return layout.
      auto error =
          it->second ? unpack(value, lowerType(id, it->second)) : nullptr;
      if (resultSlot) {
        auto output = resultType;
        if (error)
          store(error, b.CreateStructGEP(output, resultSlot, 1));
        b.CreateStore(b.getInt8(!option),
                      b.CreateStructGEP(output, resultSlot, 0));
        cleanup(0);
        leave();
      } else {
        auto failure = pack(fn->getReturnType(), !option, error);
        cleanup(0);
        giveBack(failure);
      }
      b.SetInsertPoint(good);
      return unpack(value, type(id));
    }
    if (inPlace(id) || (owns(id) && (nodes[id].kind == "construct" ||
                                     nodes[id].kind == "elements"))) {
      AllocaInst *temp = nullptr;
      auto t = type(id);
      auto constant = emit(id, [&] { return temp ? temp : temp = scratch(t); });
      return constant ? constant : cast<Value>(b.CreateLoad(t, temp));
    }
    if (auto it = a.cases.find(id); it != a.cases.end()) {
      auto v = it->second;
      return pack(type(id), v.tag,
                  v.payload ? expr(nodes[id].children.back()) : nullptr);
    }
    if (a.computed.contains(id))
      return scalar(type(id), a.computed.at(id));
    if (a.tables.contains(id)) {
      auto t = cast<ArrayType>(type(id));
      SmallVector<Constant *> elements;
      for (auto value : a.tables.at(id))
        elements.push_back(scalar(t->getElementType(), value));
      return ConstantArray::get(t, elements);
    }
    auto &n = nodes[id];
    auto &c = n.children;
    Text op = n.value;
    if (n.kind == "literal" && op.starts_with('"'))
      return stringLiteral(id);
    if (a.parts.contains(id))
      return readPart(id);
    if (n.kind == "member" && op == "len" &&
        (isSlice(c[0]) || a.shapes[receiverType(c[0])].name == "[]<fixed>")) {
      auto first = deferred.size();
      auto length = b.CreateZExtOrTrunc(view(c[0]).size, type(id));
      finishTemps(first);
      return length;
    }
    if (n.kind == "slice" && a.shapes[a.typeIds[c[0]]].name.starts_with("*")) {
      auto element = a.shapes[a.typeIds[c[0]]].element;
      auto data = expr(c[0]);
      Value *first =
          nodes[c[1]].kind == "omitted" ? b.getInt64(0) : wideIndex(c[1]);
      auto end = wideIndex(c[2]);
      // Every byte must have an address, and negative bounds look huge.
      auto size = std::max<uint64_t>(
          1, module.getDataLayout().getTypeAllocSize(lowerType(id, element)));
      uint64_t most = (a.pointerBits() == 64 ? INT64_MAX : UINT32_MAX) / size;
      guard(id,
            b.CreateOr(b.CreateICmpUGT(first, end),
                       b.CreateICmpUGT(end, b.getInt64(most))),
            "slice range out of bounds");
      guard(
          id,
          b.CreateAnd(b.CreateIsNull(data), b.CreateICmpNE(end, b.getInt64(0))),
          "slice of a null pointer");
      return makeSlice(id, b.CreateGEP(lowerType(id, element), data, first),
                       b.CreateSub(end, first));
    }
    if (n.kind == "slice") {
      auto v = view(c[0]);
      Value *first =
          nodes[c[1]].kind == "omitted" ? b.getInt64(0) : wideIndex(c[1]);
      auto end = nodes[c[2]].kind == "omitted" ? v.size : wideIndex(c[2]);
      guard(
          id,
          b.CreateOr(b.CreateICmpUGT(first, end), b.CreateICmpUGT(end, v.size)),
          "slice range out of bounds");
      return makeSlice(id, b.CreateGEP(lowerType(id, v.element), v.data, first),
                       b.CreateSub(end, first));
    }
    if (n.kind == "index" || n.kind == "member" ||
        (n.kind == "unary" && op == "*")) {
      auto first = deferred.size();
      auto value = b.CreateLoad(type(id), address(id));
      finishTemps(first);
      return value;
    }
    if (a.reborrows.contains(id))
      return expr(nodes[c[0]].children[0]);
    if (auto it = a.addresses.find(id); it != a.addresses.end())
      return declare(it->second);
    if (n.kind == "unary" && (op == "&" || op == "&mut"))
      return address(c[0]);
    if (n.kind == "elements" || n.kind == "construct") {
      Value *aggregate = Constant::getNullValue(type(id));
      bool soa = a.shapes[a.typeIds[id]].soa;
      for (unsigned i = 0; i < c.size(); ++i) {
        auto value = expr(c[i]);
        if (!soa)
          aggregate = b.CreateInsertValue(aggregate, value, i);
        else
          for (unsigned field = 0;
               field < value->getType()->getStructNumElements(); ++field)
            aggregate = b.CreateInsertValue(
                aggregate, b.CreateExtractValue(value, field), {field, i});
      }
      return aggregate;
    }
    if (n.kind == "literal") {
      auto t = type(id);
      if (op == "null")
        return Constant::getNullValue(t);
      if (op == "true" || op == "false")
        return b.getInt1(op == "true");
      if (t->isFloatingPointTy()) {
        if (op.ends_with('f'))
          op.remove_suffix(1);
        return ConstantFP::get(t, StringRef(op));
      }
      bool hex = op.starts_with("0x");
      if (hex)
        op.remove_prefix(2);
      return ConstantInt::get(cast<IntegerType>(t), StringRef(op),
                              hex ? 16 : 10);
    }
    if (n.kind == "name") {
      Id decl = a.declarations[id];
      if (nodes[decl].kind == "protected")
        return b.CreateLoad(type(id), protectedState(decl));
      if (!locals.contains(decl)) {
        if (stored(id))
          return b.CreateLoad(type(id), globalData(decl));
        auto &global = nodes[decl];
        if (global.kind != "constant" && global.kind != "binding")
          fail(id, "expected a value at module scope");
        return initializer(global.children.back());
      }
      forget(id);
      return b.CreateLoad(type(id), locals.at(decl));
    }
    if (n.kind == "widen") {
      auto x = expr(c[1]);
      auto to = type(id);
      bool sign = a.types[c[1]].starts_with('i');
      if (x->getType()->isFloatingPointTy())
        return b.CreateFPExt(x, to);
      if (to->isFloatingPointTy())
        return sign ? b.CreateSIToFP(x, to) : b.CreateUIToFP(x, to);
      return sign ? b.CreateSExtOrTrunc(x, to) : b.CreateZExtOrTrunc(x, to);
    }
    if (n.kind == "builtin" && op == "copy")
      return expr(c[0]);
    if (n.kind == "builtin" && op == "leading_zeros")
      return b.CreateZExtOrTrunc(
          b.CreateBinaryIntrinsic(Intrinsic::ctlz, expr(c[0]), b.getFalse()),
          type(id));
    if (n.kind == "builtin")
      return rounding(n.value, expr(c[0]));
    if (n.kind == "wrap")
      return b.CreateIntCast(expr(c[1]), type(id),
                             a.types[c[1]].starts_with('i'));
    if (n.kind == "narrow" && type(c[1])->isFloatingPointTy())
      return narrowFloat(id);
    if (n.kind == "narrow") {
      auto x = expr(c[1]);
      auto from = a.types[c[1]], to = a.types[id];
      unsigned bits = type(id)->getIntegerBitWidth();
      // Only the sign can be lost in a wider type.
      if (bits > x->getType()->getIntegerBitWidth())
        x = b.CreateIntCast(x, type(id), from.starts_with('i'));
      unsigned width = x->getType()->getIntegerBitWidth();
      auto result = b.CreateTrunc(x, type(id));
      // A signed value fits if extending the result gives it back.
      if (from.starts_with('i') && to.starts_with('i')) {
        if (bits < width)
          guard(id, b.CreateICmpNE(b.CreateSExt(result, x->getType()), x),
                "value does not fit in narrower type");
      } else if (auto limit = narrowLimit(from, width, to, bits);
                 !limit.isAllOnes())
        guard(id, b.CreateICmpUGT(x, b.getInt(limit)),
              "value does not fit in narrower type");
      return result;
    }
    if (n.kind == "atomic")
      return atomicAccess(id);
    if (n.kind == "hardware")
      return registerAccess(id);
    if (n.kind == "interrupt-op")
      return interruptOp(id);
    if (n.kind == "task-op")
      return taskOp(id);
    if (n.kind == "await")
      return await(id);
    if (n.kind.starts_with("await"))
      return awaitEvent(id);
    if (n.kind == "volatile") {
      auto addr = expr(c[0]);
      if (op == "volatile_load")
        return b.CreateLoad(type(id), addr, true);
      return b.CreateStore(expr(c[1]), addr, true);
    }
    if (n.kind == "exchange") {
      auto old = scratch(type(id));
      exchange(id, [&] { return old; });
      return b.CreateLoad(type(id), old);
    }
    if (n.kind == "raw-cast")
      return expr(c[1]);
    if (n.kind == "raw") {
      auto place = expr(c[0]);
      if (op == "load")
        return b.CreateLoad(type(id), place);
      // The value may come from the memory that it replaces.
      auto fresh = scratch(type(c[1]));
      into(c[1], fresh);
      copy(type(c[1]), fresh, place);
      return nullptr;
    }
    if (n.kind == "call")
      return invoke(capture(id));
    if (n.kind == "unary") {
      auto x = expr(c.front());
      if (op == "#unsafe")
        return x;
      if (op == "!" || op == "~")
        return b.CreateNot(x);
      if (op == "-%")
        return b.CreateNeg(x);
      if (op != "-")
        fail(id, "reference and pointer operations are not lowered yet");
      if (x->getType()->isFloatingPointTy())
        return b.CreateFNeg(x);
      if (nodes[c.front()].kind == "literal")
        return b.CreateNeg(x);
      return binary(id, "-", Constant::getNullValue(x->getType()), x, true);
    }
    if (n.kind != "binary")
      fail(id, "unsupported LLVM expression");
    auto x = expr(c[0]);
    if (op == "&&" || op == "||") {
      auto start = b.GetInsertBlock(), rhs = label("rhs"), end = label("merge");
      bool either = op == "||";
      b.CreateCondBr(x, either ? end : rhs, either ? rhs : end);
      b.SetInsertPoint(rhs);
      auto y = expr(c[1]);
      auto from = b.GetInsertBlock();
      b.CreateBr(end);
      b.SetInsertPoint(end);
      auto phi = b.CreatePHI(b.getInt1Ty(), 2);
      phi->addIncoming(b.getInt1(either), start);
      phi->addIncoming(y, from);
      return phi;
    }
    return binary(id, op, x, expr(c[1]), a.types[c[0]].starts_with('i'));
  }
  std::unique_ptr<DIBuilder> di;
  std::map<unsigned, DIFile *> files;
  std::map<Id, DIType *> debugTypes;
  DILocalScope *scope = nullptr;

  DIFile *sourceFile(unsigned buffer) {
    auto &file = files[buffer];
    if (!file) {
      auto name = diag.source.getMemoryBuffer(buffer)->getBufferIdentifier();
      auto path = std::filesystem::absolute(name.str());
      file =
          di->createFile(path.filename().string(), path.parent_path().string());
    }
    return file;
  }
  struct Position {
    DIFile *file;
    unsigned line, column;
  };
  Position position(Id id) {
    auto loc = SMLoc::getFromPointer(nodes[id].span.data());
    auto buffer = diag.source.FindBufferContainingLoc(loc);
    if (!buffer)
      return {sourceFile(1), 0, 0};
    auto [line, column] = diag.source.getLineAndColumn(loc, buffer);
    return {sourceFile(buffer), line, column};
  }
  void locate(Id id) {
    auto p = position(id);
    DILocalScope *at = scope;
    if (scope->getFile() != p.file)
      at = di->createLexicalBlockFile(scope, p.file);
    b.SetCurrentDebugLocation(DILocation::get(context, p.line, p.column, at));
  }
  DIType *debugType(Id id, Id index) {
    if (debugTypes.contains(index))
      return debugTypes.at(index);
    auto shape = a.shapes[index];
    auto name = shape.name;
    // The target of a function pointer, with the result first.
    if (auto found = a.signatures.find(name); found != a.signatures.end()) {
      SmallVector<Metadata *> types{debugType(id, found->second.back())};
      for (size_t i = 0; i + 1 < found->second.size(); ++i)
        types.push_back(debugType(id, found->second[i]));
      return debugTypes[index] =
                 di->createSubroutineType(di->getOrCreateTypeArray(types));
    }
    auto ty = lowerType(id, index);
    if (ty->isVoidTy())
      return nullptr;
    auto &dl = module.getDataLayout();
    uint64_t size = dl.getTypeAllocSizeInBits(ty);
    unsigned align = dl.getABITypeAlign(ty).value() * 8;
    // A pointer back to an in-progress type can still be displayed as void*.
    auto &result = debugTypes[index];
    if (ty->isPointerTy())
      result = di->createPointerType(debugType(id, shape.element), size);
    else if (ty->isArrayTy()) {
      auto range = di->getOrCreateSubrange(0, shape.length);
      result = di->createArrayType(size, align, debugType(id, shape.element),
                                   di->getOrCreateArray({range}));
    } else if (ty->isStructTy()) {
      SmallVector<Metadata *> members;
      auto decl = a.records.contains(name) ? a.records.at(name) : id;
      auto p = position(decl);
      if (dynamicRef(name)) {
        auto bits = a.pointerBits();
        auto ptr = di->createPointerType(nullptr, bits);
        for (auto field : {"data", "vtable"})
          members.push_back(di->createMemberType(
              p.file, field, p.file, p.line, bits, align, bits * members.size(),
              DINode::FlagZero, ptr));
      } else if (name == "[]" || name == "[]mut") {
        auto bits = a.pointerBits();
        auto data = di->createPointerType(debugType(id, shape.element), bits);
        auto length =
            di->createBasicType("usize", bits, dwarf::DW_ATE_unsigned);
        members.push_back(di->createMemberType(p.file, "data", p.file, p.line,
                                               bits, align, 0, DINode::FlagZero,
                                               data));
        members.push_back(di->createMemberType(p.file, "len", p.file, p.line,
                                               bits, align, bits,
                                               DINode::FlagZero, length));
      } else if (a.records.contains(name)) {
        auto layout = dl.getStructLayout(cast<StructType>(ty));
        for (auto field : nodes[decl].children) {
          auto f = position(field);
          auto ft = type(field);
          members.push_back(di->createMemberType(
              p.file, StringRef(nodes[field].value), f.file, f.line,
              dl.getTypeAllocSizeInBits(ft), dl.getABITypeAlign(ft).value() * 8,
              layout->getElementOffsetInBits(members.size()), DINode::FlagZero,
              debugType(field, a.typeIds[field])));
        }
      }
      result = di->createStructType(p.file, StringRef(name), p.file, p.line,
                                    size, align, DINode::FlagZero, nullptr,
                                    di->getOrCreateArray(members));
    } else {
      auto encoding = ty->isFloatingPointTy() ? dwarf::DW_ATE_float
                      : name == "bool"        ? dwarf::DW_ATE_boolean
                      : name.starts_with('i') && !a.enumWidths.contains(name)
                          ? dwarf::DW_ATE_signed
                          : dwarf::DW_ATE_unsigned;
      result = di->createBasicType(StringRef(name), size, encoding);
    }
    return result;
  }
  void debugFunction(Id id) {
    auto p = position(id);
    SmallVector<Metadata *> signature{debugType(id, a.typeIds[id])};
    for (auto param : nodes[id].children) {
      if (nodes[param].kind != "param" && nodes[param].kind != "mut-param")
        break;
      signature.push_back(debugType(param, a.typeIds[param]));
    }
    auto sub = di->createFunction(
        p.file, fn->getName(), fn->getName(), p.file, p.line,
        di->createSubroutineType(di->getOrCreateTypeArray(signature)), p.line,
        DINode::FlagZero,
        DISubprogram::SPFlagDefinition |
            (fn->hasLocalLinkage() ? DISubprogram::SPFlagLocalToUnit
                                   : DISubprogram::SPFlagZero));
    fn->setSubprogram(sub);
    scope = sub;
    locate(id);
  }
  AllocaInst *variable(Id id) {
    auto slot = scratch(type(id));
    slot->setName(StringRef(nodes[id].value));
    return slot;
  }
  void bind(Id id, Value *value, unsigned param = 0) {
    auto slot = variable(id);
    place(id, slot, param);
    store(value, slot);
  }
  void place(Id id, Value *slot, unsigned param = 0) {
    locals[id] = slot;
    if (owns(id)) {
      auto flag = scratch(b.getInt1Ty());
      dropFlags[id] = flag;
      b.CreateStore(b.getTrue(), flag);
      protect(id, slot, flag);
    }
    if (di) {
      auto p = position(id);
      auto ty = debugType(id, a.typeIds[id]);
      StringRef name(nodes[id].value);
      auto var = param
                     ? di->createParameterVariable(scope, name, param, p.file,
                                                   p.line, ty)
                     : di->createAutoVariable(scope, name, p.file, p.line, ty);
      di->insertDeclare(slot, var, di->createExpression(),
                        b.getCurrentDebugLocation().get(), b.GetInsertBlock());
    }
  }
  void block(Id id, std::optional<size_t> start = {}) {
    auto outer = scope;
    auto previous = b.getCurrentDebugLocation();
    if (di) {
      auto p = position(id);
      scope = di->createLexicalBlock(scope, p.file, p.line, p.column);
    }
    auto first = start.value_or(deferred.size());
    for (auto child : nodes[id].children) {
      if (b.GetInsertBlock()->hasTerminator())
        break;
      if (di)
        locate(child);
      statement(child);
    }
    if (!b.GetInsertBlock()->hasTerminator())
      cleanup(first);
    deferred.resize(first);
    scope = outer;
    b.SetCurrentDebugLocation(previous);
  }
  void bindPattern(Id id, Value *value) {
    auto &n = nodes[id];
    if (n.kind == "pattern") {
      if (n.value != "_" || owns(id))
        bind(id, value);
      return;
    }
    for (unsigned i = 0; i < n.children.size(); ++i)
      bindPattern(n.children[i], b.CreateExtractValue(value, i));
  }
  void statement(Id id) {
    auto &n = nodes[id];
    auto &c = n.children;
    if (n.kind == "defer") {
      deferred.push_back(capture(c.front(), true));
    } else if (n.kind == "return" && resultSlot) {
      into(c.front(), resultSlot);
      cleanup(0);
      leave();
    } else if (n.kind == "return") {
      auto result = c.empty() ? nullptr : expr(c.front());
      cleanup(0);
      if (result)
        giveBack(result);
      else if (entry)
        b.CreateRet(b.getInt32(0));
      else
        leave();
    } else if (n.kind == "unsafe" || n.kind == "scope")
      block(c.front());
    else if (n.kind == "critical") {
      // The restore is the oldest cleanup of the section, so deferred calls
      // and destructors registered inside still run with interrupts masked.
      auto first = deferred.size();
      auto mask = b.CreateCall(maskHelper(true));
      deferred.push_back({maskHelper(false), {mask}});
      block(c.front(), first);
    } else if (n.kind == "expr") {
      if (owns(c.front())) {
        auto slot = scratch(type(c.front()));
        into(c.front(), slot);
        b.CreateCall(dropHelper(id, a.typeIds[c.front()]), {slot});
        return;
      }
      // A discarded load would still expand to one load per scalar.
      auto unused = dyn_cast_or_null<LoadInst>(expr(c.front()));
      if (unused && unused->use_empty() && large(unused->getType()))
        unused->eraseFromParent();
    } else if (n.kind == "trap") {
      if (testing)
        testFailure(id, decodeString(n.value));
      else {
        b.CreateIntrinsic(Intrinsic::trap, {});
        b.CreateUnreachable();
      }
    } else if (n.kind == "assert") {
      auto good = label("pass"), bad = label("fail");
      b.CreateCondBr(expr(c.front()), good, bad);
      b.SetInsertPoint(bad);
      testFailure(id, "assertion failed");
      b.SetInsertPoint(good);
    } else if (n.kind == "match") {
      if (a.records.contains(a.types[c[0]]) || a.types[c[0]] == "[]<fixed>") {
        auto first = deferred.size();
        auto &arm = nodes[c[1]];
        auto value = expr(c[0]);
        if (arm.kind == "wildcard") {
          if (owns(c[0])) {
            auto slot = scratch(type(c[0]));
            store(value, slot);
            protect(c[0], slot);
          }
        } else
          bindPattern(arm.children.front(), value);
        block(arm.children.back(), first);
        return;
      }
      Held value{};
      Value *tag;
      bool borrowed = a.types[c[0]] == "&" || a.types[c[0]] == "&mut";
      if (borrowed || a.sums.contains(a.types[c[0]])) {
        value = borrowed ? Held{expr(c[0]), lowerType(id, receiverType(c[0]))}
                         : hold(c[0]);
        tag = tagOf(value);
      } else
        tag = expr(c[0]);
      auto end = label("match.end"), invalid = label("match.invalid");
      auto dispatch = b.CreateSwitch(tag, invalid, c.size() - 1);
      b.SetInsertPoint(invalid);
      b.CreateIntrinsic(Intrinsic::trap, {});
      b.CreateUnreachable();
      for (size_t i = 1; i < c.size(); ++i) {
        auto &arm = nodes[c[i]];
        auto target = label("arm");
        b.SetInsertPoint(target);
        auto first = deferred.size();
        if (arm.kind == "wildcard") {
          dispatch->setDefaultDest(target);
          if (owns(c[0]))
            protect(c[0], value.slot);
        } else {
          auto v = a.cases.at(c[i]);
          dispatch->addCase(
              ConstantInt::get(cast<IntegerType>(tag->getType()), v.tag),
              target);
          if (v.payload) {
            auto p = arm.children.front();
            bindPattern(p, borrowed
                               ? b.CreateStructGEP(value.type, value.slot, 1)
                               : unpack(value, type(p)));
          }
        }
        block(arm.children.back(), first);
        if (!b.GetInsertBlock()->hasTerminator())
          b.CreateBr(end);
      }
      b.SetInsertPoint(end);
    } else if (n.kind == "break" || n.kind == "continue") {
      auto &loop = loops.back();
      cleanup(loop.outer);
      b.CreateBr(n.kind == "break" ? loop.after : loop.again);
    } else if (n.kind == "while") {
      auto cond = label("cond"), body = label("body"), end = label("end");
      b.CreateBr(cond);
      b.SetInsertPoint(cond);
      b.CreateCondBr(expr(c[0]), body, end);
      b.SetInsertPoint(body);
      repeated(c[1], cond, end);
      b.SetInsertPoint(end);
    } else if (n.kind == "for") {
      SaveAndRestore outer(scope);
      if (di) {
        auto p = position(id);
        scope = di->createLexicalBlock(scope, p.file, p.line, p.column);
        locate(id);
      }
      auto &range = nodes[c[1]];
      Value *data = nullptr, *first, *last;
      AllocaInst *index;
      if (range.kind == "range") {
        first = expr(range.children[0]);
        last = expr(range.children[1]);
        index = variable(c[0]);
        b.CreateStore(first, index);
        place(c[0], index);
      } else {
        auto source = view(range.children[0]);
        data = source.data;
        last = b.CreateZExtOrTrunc(source.size, b.getIntNTy(a.pointerBits()));
        first = ConstantInt::get(last->getType(), 0);
        index = scratch(last->getType());
        b.CreateStore(first, index);
      }
      bool sign = a.types[c[0]].starts_with('i');
      auto body = label("body"), step = label("step"), end = label("end");
      b.CreateCondBr(sign ? b.CreateICmpSLT(first, last)
                          : b.CreateICmpULT(first, last),
                     body, end);
      b.SetInsertPoint(body);
      if (data)
        bind(c[0], b.CreateGEP(lowerType(id, a.shapes[a.typeIds[c[0]]].element),
                               data, b.CreateLoad(last->getType(), index)));
      repeated(c[2], step, end);
      b.SetInsertPoint(step);
      // The index is below the end here, so this cannot overflow.
      auto next =
          b.CreateAdd(b.CreateLoad(first->getType(), index),
                      ConstantInt::get(first->getType(), 1), "", !sign, sign);
      b.CreateStore(next, index);
      b.CreateCondBr(b.CreateICmpEQ(next, last), end, body);
      b.SetInsertPoint(end);
    } else if (n.kind == "if") {
      auto cond = label("cond"), yes = label("then"), end = label("end");
      auto no = c.size() == 3 ? label("else") : end;
      b.CreateBr(cond);
      b.SetInsertPoint(cond);
      b.CreateCondBr(expr(c[0]), yes, no);
      b.SetInsertPoint(yes);
      block(c[1]);
      if (!b.GetInsertBlock()->hasTerminator())
        b.CreateBr(end);
      if (no != end) {
        b.SetInsertPoint(no);
        block(c[2]);
        if (!b.GetInsertBlock()->hasTerminator())
          b.CreateBr(end);
      }
      b.SetInsertPoint(end);
    } else if (n.kind == "assign") {
      if (a.soaRows.contains(c[0])) {
        auto row = project(a.soaRows.at(c[0]));
        auto t = type(c[1]);
        auto value = scratch(t);
        into(c[1], value);
        if (owns(c[0]))
          b.CreateCall(dropHelper(id, a.typeIds[c[0]]), {gatherRow(id, row)});
        for (unsigned field = 0; field < t->getStructNumElements(); ++field)
          copy(t->getStructElementType(field),
               b.CreateStructGEP(t, value, field),
               columnAddress(id, row, field));
        return;
      }
      Id target = c[0];
      while (nodes[target].kind == "unary" && nodes[target].value == "#unsafe")
        target = nodes[target].children.front();
      if (a.parts.contains(target))
        return storePart(id, target, n.value, c[1]);
      auto dest = address(c[0]);
      if (owns(c[0])) {
        auto t = type(c[0]);
        auto fresh = scratch(t);
        into(c[1], fresh);
        auto lhs = c[0];
        while (nodes[lhs].kind == "unary" && nodes[lhs].value == "#unsafe")
          lhs = nodes[lhs].children.front();
        // Protected state is never moved out, so it always holds a value.
        Value *flag = nodes[lhs].kind == "name"
                          ? dropFlags.lookup(a.declarations[lhs])
                          : nullptr;
        runCleanup({dropHelper(id, a.typeIds[lhs]), {dest}, flag});
        copy(t, fresh, dest);
        if (flag)
          b.CreateStore(b.getTrue(), flag);
        return;
      }
      auto rhs = expr(c[1]);
      if (n.value != "=")
        rhs = binary(id, n.value.substr(0, n.value.size() - 1),
                     b.CreateLoad(type(c[0]), dest), rhs,
                     a.types[c[0]].starts_with('i'));
      store(rhs, dest);
    } else if (large(type(id))) {
      // Nothing can refer to a new variable yet, so build it in place.
      auto slot = variable(id);
      into(c.back(), slot);
      place(id, slot);
    } else
      bind(id, expr(c.back()));
  }
  void lower(Id id) {
    fn = functions.at(id);
    if (a.optimization == "-Os" || a.optimization == "-Oz")
      fn->addFnAttr(Attribute::OptimizeForSize);
    if (a.optimization == "-Oz")
      fn->addFnAttr(Attribute::MinSize);
    entry = (testing || a.target == Target::Host) && fn->getName() == "main";
    locals.clear();
    dropFlags.clear();
    unsigned hidden = fn->hasStructRetAttr() ? 1 : 0;
    resultSlot = hidden ? fn->getArg(0) : nullptr;
    resultType = hidden ? fn->getParamStructRetType(0) : nullptr;
    task = nodes[id].async ? &tasks.at(id) : nullptr;
    returnSlot = nullptr;
    returnBlock = nullptr;
    b.SetInsertPoint(label("entry"));
    if (di)
      debugFunction(id);
    auto &parts = nodes[id].children;
    if (task)
      openTask(id);
    if (a.target.basepri && a.sectioned.contains(id))
      checkPriority(id);
    for (unsigned i = hidden; !task && i < fn->arg_size(); ++i) {
      auto param = parts[i - hidden];
      if (large(type(param)))
        place(param, fn->getArg(i), i - hidden + 1);
      else
        bind(param, fn->getArg(i), i - hidden + 1);
    }
    block(parts.back(), 0);
    if (!b.GetInsertBlock()->hasTerminator()) {
      if (a.types[id] != "void")
        b.CreateUnreachable();
      else if (entry)
        b.CreateRet(b.getInt32(0));
      else
        leave();
    }
    if (returnBlock) {
      b.SetInsertPoint(returnBlock);
      b.CreateRet(b.CreateLoad(fn->getReturnType(), returnSlot));
    }
    task = nullptr;
    b.SetCurrentDebugLocation({});
  }

public:
  Backend(const Tree &tree, const Analysis &a, Diagnostics &diag)
      : nodes(tree.nodes), a(a), diag(diag) {
    // Match the layouts used by Clang for the freestanding ABIs before
    // creating loads, stores and stack allocations.
    if (cortexM(a.target)) {
      auto core = a.target.kind;
      module.setTargetTriple(
          Triple(core == Target::CortexM33   ? "thumbv8m.main-unknown-none-eabi"
                 : core == Target::CortexM4  ? "thumbv7em-unknown-none-eabi"
                 : core == Target::CortexM3  ? "thumbv7m-unknown-none-eabi"
                 : core == Target::CortexM23 ? "thumbv8m.base-unknown-none-eabi"
                                             : "thumbv6m-unknown-none-eabi"));
      module.setDataLayout(
          "e-m:e-p:32:32-Fi8-i64:64-v128:64:128-a:0:32-n32-S64");
    } else if (a.target == Target::RV32IM) {
      module.setTargetTriple(Triple("riscv32-unknown-unknown-elf"));
      module.setDataLayout("e-m:e-p:32:32-i64:64-n32-S128");
    } else {
      static const Triple host(sys::getDefaultTargetTriple());
      static const auto machine = [] {
        InitializeNativeTarget();
        std::string reason;
        const auto *native = TargetRegistry::lookupTarget(host, reason);
        return std::unique_ptr<TargetMachine>(
            native ? native->createTargetMachine(host, "generic", "",
                                                 TargetOptions{}, std::nullopt)
                   : nullptr);
      }();
      if (machine) {
        module.setTargetTriple(host);
        module.setDataLayout(machine->createDataLayout());
      }
    }
  }
  void measure(Id root, Analysis &result) {
    auto &layout = module.getDataLayout();
    for (Id i = 1; i < a.shapes.size(); ++i) {
      auto name = a.shapes[i].name;
      // The target of a function pointer has no layout either.
      if (name == "void" || a.signatures.contains(name))
        continue;
      auto t = lowerType(root, i);
      result.layouts[i].size = layout.getTypeAllocSize(t);
      result.layouts[i].alignment = layout.getABITypeAlign(t).value();
      if (a.records.contains(name)) {
        auto record = layout.getStructLayout(cast<StructType>(t));
        unsigned index = 0;
        for (auto field : nodes[a.records.at(name)].children)
          result.offsets[field] = record->getElementOffset(index++);
      }
    }
  }
  void layoutQueries(Analysis &result) {
    auto &layout = module.getDataLayout();
    for (Id id = 0; id < nodes.size(); ++id) {
      auto &n = nodes[id];
      if (n.kind != "query")
        continue;
      auto arg = n.children[0];
      auto ty = type(arg);
      uint64_t value;
      if (n.value == "size_of")
        value = layout.getTypeAllocSize(ty);
      else if (n.value == "align_of")
        value = layout.getABITypeAlign(ty).value();
      else if (n.value == "field_count")
        value = ty->getStructNumElements();
      else {
        auto field = fieldIndex(a.shapes[a.typeIds[arg]].name,
                                nodes[n.children[1]].value);
        value = layout.getStructLayout(cast<StructType>(ty))
                    ->getElementOffset(field);
      }
      result.computed[id] = value;
    }
  }
  int run(const Tree &tree, Text mode, Text output, Id test = 0,
          std::string *code = nullptr) {
    testing = mode == "test";
    globals.insert(nodes[tree.root].children.begin(),
                   nodes[tree.root].children.end());
    try {
      if (testing) {
        declare(test);
        // A test on a board can enable any interrupt.
        if (!simulating())
          for (Id id : nodes[tree.root].children)
            if (nodes[id].kind == "interrupt")
              vectorEntry(nodes[id].children.front());
        if (calledByC())
          for (Id id : nodes[tree.root].children) {
            if (nodes[id].kind == "function")
              declare(id);
            if (nodes[id].kind == "unsafe")
              for (auto child : nodes[id].children)
                declare(child);
          }
      } else {
        for (Id id : nodes[tree.root].children) {
          auto &n = nodes[id];
          // Only what the program uses of other modules is compiled.
          if (n.elsewhere)
            continue;
          if ((n.kind == "binding" || n.kind == "mut" ||
               n.kind == "constant") &&
              stored(id))
            globalData(id);
          if (n.kind == "function")
            declare(id);
          if (n.kind == "interrupt")
            vectorEntry(n.children.front());
          if (n.kind == "unsafe" || n.kind == "foreign")
            for (auto child : n.children)
              declare(child);
        }
        if (mode == "build" && std::ranges::none_of(pending, [&](Id id) {
              return nodes[id].value == "main";
            })) {
          errs() << "build requires a main function\n";
          return 1;
        }
      }
      // Calls enqueue helpers lazily so unused firmware and its external
      // dependencies never enter the host test module.
      if (a.debug) {
        module.addModuleFlag(Module::Warning, "Debug Info Version",
                             DEBUG_METADATA_VERSION);
        module.addModuleFlag(Module::Warning, "Dwarf Version", 4);
        di = std::make_unique<DIBuilder>(module);
        di->createCompileUnit(
            dwarf::DW_LANG_C11, sourceFile(1), "Alloy",
            !a.optimization.empty() && a.optimization != "-O0", "", 0);
      }
      for (size_t i = 0; i < pending.size(); ++i)
        lower(pending[i]);
      for (auto &[id, t] : tasks)
        buildFrame(t);
      lowerExecutor();
      lowerPreemption();
      if (di)
        di->finalize();
    } catch (Unsupported &) {
      return 1;
    }
    if (verifyModule(module, &errs()))
      return 1;
    if (code) {
      raw_string_ostream(*code) << module;
      return 0;
    }
    if (mode == "ir") {
      module.print(outs(), nullptr);
      return 0;
    }
    return execute(module, a, simulating(), output);
  }
  // Compiles one test for a board.
  BoardTest boardTest(const Tree &tree, Id test, Text output) {
    BoardTest result;
    try {
      result.status = run(tree, "test", output, test);
    } catch (HostOnly &) {
      result.skipped = "simulated interrupts need a test on the host";
    }
    result.messages = std::move(messages);
    return result;
  }
};
} // namespace
void measureTypes(const Tree &tree, Analysis &analysis, Diagnostics &diag) {
  try {
    Backend(tree, analysis, diag).measure(tree.root, analysis);
  } catch (Unsupported &) {
  }
}
void reflect(const Tree &tree, Analysis &analysis, Diagnostics &diag) {
  if (!std::ranges::any_of(tree.nodes,
                           [](auto &n) { return n.kind == "query"; }))
    return;
  try {
    Backend(tree, analysis, diag).layoutQueries(analysis);
  } catch (Unsupported &) {
  }
}
Text targetName(const Target &target) {
  switch (target.kind) {
  case Target::CortexM33:
    return "thumbv8m.main-none-eabi";
  case Target::CortexM4:
    return "thumbv7em-none-eabi";
  case Target::CortexM3:
    return "thumbv7m-none-eabi";
  case Target::CortexM23:
    return "thumbv8m.base-none-eabi";
  case Target::CortexM0:
    return "thumbv6m-none-eabi";
  case Target::RV32IM:
    return "riscv32-unknown-elf";
  case Target::Host:
    return "host";
  }
  llvm_unreachable("unknown target");
}
namespace {
// The cores of each family, with the extensions that they may lack. Clang
// knows them by the same names.
struct Core {
  Text name;
  Target::Kind kind;
  std::vector<Text> extensions;
};
const std::vector<Core> &cores() {
  static const std::vector<Core> list{
      {"cortex-m0", Target::CortexM0, {}},
      {"cortex-m0plus", Target::CortexM0, {}},
      {"cortex-m3", Target::CortexM3, {}},
      {"cortex-m23", Target::CortexM23, {}},
      {"cortex-m4", Target::CortexM4, {"fp"}},
      // Its FPU does double precision unless +nofp.dp says otherwise.
      {"cortex-m7", Target::CortexM4, {"fp", "fp.dp"}},
      {"cortex-m33", Target::CortexM33, {"dsp", "fp"}},
      {"cortex-m35p", Target::CortexM33, {"dsp", "fp"}},
      {"star-mc1", Target::CortexM33, {"dsp", "fp"}},
  };
  return list;
}
} // namespace
std::string defaultCpu(Target::Kind kind, StringRef board) {
  if (board == "frdm-mcxn947")
    return "cortex-m33";
  switch (kind) {
  case Target::CortexM33:
    // The DSP extension is optional, as on the second core of an LPC55S69.
    return "cortex-m33+nodsp";
  case Target::CortexM4:
    return "cortex-m4";
  case Target::CortexM3:
    return "cortex-m3";
  case Target::CortexM23:
    return "cortex-m23";
  case Target::CortexM0:
    return "cortex-m0plus";
  case Target::RV32IM:
  case Target::Host:
    break;
  }
  return {};
}
std::string selectCpu(Target &target, StringRef cpu) {
  if (!cortexM(target))
    return "--cpu needs a Cortex-M target or a board";
  SmallVector<StringRef> parts;
  cpu.split(parts, '+');
  auto core = std::ranges::find(cores(), Text(parts.front()), &Core::name);
  if (core == cores().end())
    return "unknown core " + parts.front().str() + " for --cpu";
  if (core->kind != target.kind)
    return std::string(core->name) + " is not a " +
           std::string(targetName(target)) + " core, but a " +
           std::string(targetName(Target(core->kind))) + " one";
  std::set<StringRef> seen;
  for (auto part : ArrayRef(parts).drop_front()) {
    auto name = part;
    name.consume_front("no");
    if (std::ranges::find(core->extensions, Text(name)) ==
        core->extensions.end()) {
      std::string known;
      for (auto extension : core->extensions)
        known += (known.empty() ? "" : " and ") + std::string(extension);
      return std::string(core->name) + " has no optional extension " +
             part.str() +
             (known.empty() ? "" : ", only " + known + " can follow + or +no");
    }
    if (!seen.insert(name).second)
      return "--cpu names " + name.str() + " twice";
  }
  if (llvm::is_contained(parts, "nofp") && llvm::is_contained(parts, "fp.dp"))
    return "--cpu cannot take away fp and keep fp.dp";
  target.cpu = cpu.str();
  return {};
}
std::string targetCpu(const Target &target) {
  return target.cpu.empty() ? defaultCpu(target.kind) : target.cpu;
}
bool lower(const Tree &tree, const Analysis &analysis, Diagnostics &diag,
           Id test, std::string &code) {
  return !Backend(tree, analysis, diag)
              .run(tree, test ? "test" : "ir", {}, test, &code);
}
int generate(const Tree &tree, const Analysis &analysis, Diagnostics &diag,
             Text mode, Text output) {
  if (mode != "test")
    return Backend(tree, analysis, diag).run(tree, mode, output);
  if (analysis.target != Target::Host) {
    std::vector<Text> names;
    for (auto test : analysis.tests)
      names.push_back(tree.nodes[test].value);
    return testOnBoard(analysis, names, [&](size_t i, Text object) {
      return Backend(tree, analysis, diag)
          .boardTest(tree, analysis.tests[i], object);
    });
  }
  size_t failed = 0;
  for (auto test : analysis.tests) {
    int result = Backend(tree, analysis, diag).run(tree, mode, output, test);
    if (result == 2)
      return 2;
    failed += result != 0;
    outs() << (result ? "FAIL " : "PASS ") << tree.nodes[test].value << "\n";
    outs().flush();
  }
  outs() << analysis.tests.size() - failed << " passed, " << failed
         << " failed\n";
  return failed ? 1 : 0;
}
} // namespace alloy
