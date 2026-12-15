// Improves the checks of optimized code for Cortex-M. Clang optimizes the
// module first, as only that shows which checks stay, and then generates code
// from what this leaves. LLVM has no passes for this, and Clang is a separate
// program that cannot take ours.
#include "Frontend.h"
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/ConstantRange.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/IR/Verifier.h>

namespace alloy {
using namespace llvm;
namespace {
// A block that only traps.
bool traps(const BasicBlock *block) {
  auto it = block->begin();
  auto call = dyn_cast<IntrinsicInst>(&*it);
  return call && call->getIntrinsicID() == Intrinsic::trap &&
         isa<UnreachableInst>(std::next(it));
}
// A conditional branch to such a block.
struct Check {
  CondBrInst *branch = nullptr;
  // The successor that traps.
  unsigned bad = 0;
  BasicBlock *trap() const { return branch->getSuccessor(bad); }
  BasicBlock *next() const { return branch->getSuccessor(1 - bad); }
};
std::optional<Check> check(BasicBlock &block) {
  auto branch = dyn_cast<CondBrInst>(block.getTerminator());
  if (!branch)
    return {};
  bool first = traps(branch->getSuccessor(0));
  if (first == traps(branch->getSuccessor(1)))
    return {};
  return Check{branch, first ? 0u : 1u};
}

class Tuner {
  Function &fn;
  // Conditional branches reach 256 bytes, also in assembly.
  bool narrow;

  // Whether an addition or subtraction overflows exactly if the comparison
  // holds, and then the intrinsic that does both.
  Intrinsic::ID fused(ICmpInst *compare, CmpInst::Predicate bad,
                      BinaryOperator *op, Value *&x, Value *&y) {
    auto left = compare->getOperand(0), right = compare->getOperand(1);
    auto code = op->getOpcode();
    if (code != Instruction::Add && code != Instruction::Sub)
      return Intrinsic::not_intrinsic;
    x = op->getOperand(0);
    y = op->getOperand(1);
    if (code == Instruction::Sub &&
        ((bad == CmpInst::ICMP_ULT && x == left && y == right) ||
         (bad == CmpInst::ICMP_UGT && x == right && y == left)))
      return Intrinsic::usub_with_overflow;
    auto limit = dyn_cast<ConstantInt>(right);
    auto constant = dyn_cast<ConstantInt>(y);
    if (!limit || !constant || x != left)
      return Intrinsic::not_intrinsic;
    auto region = ConstantRange::makeExactICmpRegion(bad, limit->getValue());
    auto step =
        code == Instruction::Add ? constant->getValue() : -constant->getValue();
    auto overflows = [&](Instruction::BinaryOps kind, const APInt &by,
                         unsigned wrap) {
      return ConstantRange::makeExactNoWrapRegion(kind, by, wrap).inverse() ==
             region;
    };
    using Wrap = OverflowingBinaryOperator;
    if (overflows(Instruction::Add, step, Wrap::NoSignedWrap)) {
      y = ConstantInt::get(y->getType(), step);
      return Intrinsic::sadd_with_overflow;
    }
    if (overflows(Instruction::Add, step, Wrap::NoUnsignedWrap)) {
      y = ConstantInt::get(y->getType(), step);
      return Intrinsic::uadd_with_overflow;
    }
    if (overflows(Instruction::Sub, -step, Wrap::NoUnsignedWrap)) {
      y = ConstantInt::get(y->getType(), -step);
      return Intrinsic::usub_with_overflow;
    }
    return Intrinsic::not_intrinsic;
  }
  // A comparison tells the optimizer more than the flag of a subtraction. What
  // is left of them becomes a single instruction again.
  bool fuse(const Check &c, const DominatorTree &tree) {
    auto compare = dyn_cast<ICmpInst>(c.branch->getCondition());
    if (!compare || !compare->hasOneUse())
      return false;
    auto value = compare->getOperand(0);
    if (!value->getType()->isIntegerTy())
      return false;
    auto bad = c.bad ? compare->getInversePredicate() : compare->getPredicate();
    if (isa<Constant>(value))
      return false;
    auto block = c.branch->getParent();
    for (auto user : value->users()) {
      auto op = dyn_cast<BinaryOperator>(user);
      if (!op || op->getFunction() != &fn)
        continue;
      bool same = op->getParent() == block;
      if (!same &&
          !tree.dominates(BasicBlockEdge(block, c.next()), op->getParent()))
        continue;
      Value *x, *y;
      auto id = fused(compare, bad, op, x, y);
      if (id == Intrinsic::not_intrinsic)
        continue;
      IRBuilder<> b(same ? static_cast<Instruction *>(op) : c.branch);
      b.SetCurrentDebugLocation(op->getDebugLoc());
      auto pair = b.CreateIntrinsic(id, {x->getType()}, {x, y});
      auto result = b.CreateExtractValue(pair, 0);
      b.SetInsertPoint(c.branch);
      c.branch->setCondition(b.CreateExtractValue(pair, 1));
      if (c.bad)
        c.branch->swapSuccessors();
      op->replaceAllUsesWith(result);
      op->eraseFromParent();
      compare->eraseFromParent();
      return true;
    }
    return false;
  }
  // LLVM turns the overflow flag of 64-bit operations into a number and
  // compares that. Assembly branches on the flag.
  bool branchOnFlag(const Check &c) {
    auto flag = dyn_cast<ExtractValueInst>(c.branch->getCondition());
    auto op = flag ? dyn_cast<WithOverflowInst>(flag->getAggregateOperand())
                   : nullptr;
    auto block = c.branch->getParent();
    if (!op || c.bad || flag->getIndices()[0] != 1 || !flag->hasOneUse() ||
        !op->getLHS()->getType()->isIntegerTy(64) || op->getParent() != block)
      return false;
    auto kind = op->getBinaryOp();
    bool add = kind == Instruction::Add;
    if (!add && kind != Instruction::Sub)
      return false;
    Text good = op->isSigned() ? "vc" : add ? "cc" : "cs";
    Text bad = op->isSigned() ? "vs" : add ? "cs" : "cc";
    // Whether this block needs the result, so before the branch.
    bool early = false;
    for (auto user : op->users()) {
      auto part = dyn_cast<ExtractValueInst>(user);
      if (!part || (part != flag && part->getIndices()[0] != 0))
        return false;
      for (auto use : part->users())
        early |= part != flag && cast<Instruction>(use)->getParent() == block;
    }
    // A trap must not come before what the program does first.
    for (Instruction *i = op; early && i != c.branch; i = i->getNextNode())
      if (i->mayHaveSideEffects())
        return false;
    // Otherwise the assembly can jump to the trap and end the block.
    bool jump = !narrow && !early && c.next()->getSinglePredecessor() &&
                !isa<PHINode>(c.next()->front());
    auto &context = fn.getContext();
    IRBuilder<> b(early ? static_cast<Instruction *>(op) : c.branch);
    b.SetCurrentDebugLocation(op->getDebugLoc());
    auto word = b.getInt32Ty();
    auto half = [&](Value *x, bool high) {
      return b.CreateTrunc(high ? b.CreateLShr(x, 32) : x, word);
    };
    auto x = op->getLHS(), y = op->getRHS();
    std::vector<Value *> args{half(x, false), half(x, true), half(y, false),
                              half(y, true)};
    std::string code =
        add ? "adds $0, $0, $4\n\tadcs " : "subs $0, $0, $4\n\tsbcs ";
    code += narrow ? "$1, $5" : "$1, $3, $5";
    code += "\n\tb";
    if (jump)
      code += std::string(bad) + ".w ${6:l}";
    else
      code += std::string(good) + " 1f\n\tudf #254\n1:";
    std::string operands = narrow ? "=&l,=l,0,1,l,l" : "=&r,=r,0,r,r,r";
    operands += jump ? ",!i,~{cc}" : ",~{cc}";
    auto type = FunctionType::get(StructType::get(context, {word, word}),
                                  {word, word, word, word}, false);
    auto assembly = InlineAsm::get(type, code, operands, true);
    auto after = c.next();
    Instruction *pair;
    if (jump) {
      pair = b.CreateCallBr(type, assembly, after, {c.trap()}, args);
      b.SetInsertPoint(after, after->getFirstInsertionPt());
    } else
      pair = b.CreateCall(type, assembly, args);
    b.SetCurrentDebugLocation(op->getDebugLoc());
    auto wide = [&](unsigned i) {
      return b.CreateZExt(b.CreateExtractValue(pair, i), b.getInt64Ty());
    };
    auto low = wide(0);
    auto result = b.CreateOr(low, b.CreateShl(wide(1), 32));
    if (!jump)
      UncondBrInst::Create(after, c.branch->getIterator())
          ->setDebugLoc(c.branch->getDebugLoc());
    auto trap = c.trap();
    if (!jump)
      trap->removePredecessor(block);
    c.branch->eraseFromParent();
    flag->eraseFromParent();
    for (auto user : make_early_inc_range(op->users())) {
      user->replaceAllUsesWith(result);
      cast<Instruction>(user)->eraseFromParent();
    }
    op->eraseFromParent();
    return true;
  }
  // Roughly the bytes of an instruction in Thumb code.
  static unsigned size(const Instruction &i) {
    if (isa<PHINode, ExtractValueInst, FreezeInst, UnreachableInst>(i) ||
        i.isDebugOrPseudoInst() || isa<BitCastInst, TruncInst>(i))
      return 0;
    unsigned words = i.getType()->isIntegerTy(64) ? 2 : 1;
    if (auto op = dyn_cast<WithOverflowInst>(&i))
      return op->getLHS()->getType()->isIntegerTy(64) ? 18 : 4;
    if (auto call = dyn_cast<CallBase>(&i)) {
      if (call->isInlineAsm())
        return 8;
      return 4 + 2 * call->arg_size();
    }
    if (isa<SelectInst>(i))
      return 6 * words;
    if (words == 2 && i.getOpcode() == Instruction::Mul)
      return 12;
    return 2 * words;
  }
  // A check that is too far from the trap at the end of the function needs a
  // second branch, which runs each time that the check passes. Puts traps
  // between the checks, each next to one that jumps over it.
  void spread(const LoopInfo &loops) {
    struct Place {
      Instruction *branch;
      unsigned at;
      const Loop *loop;
    };
    std::vector<Place> places;
    unsigned end = 0;
    for (auto &block : fn) {
      if (traps(&block))
        continue;
      for (auto &i : block)
        end += size(i);
      auto last = block.getTerminator();
      if (last->getNumSuccessors() > 1 && !isa<CallBrInst>(last) &&
          std::ranges::any_of(successors(&block), traps))
        places.push_back({last, end, loops.getLoopFor(&block)});
    }
    // What a branch reaches, with room for what the estimate misses.
    constexpr unsigned reach = 200;
    auto &context = fn.getContext();
    MDBuilder weights(context);
    // The trap at the end of the function is close enough for the last ones.
    for (unsigned count = 0; !places.empty() && end - places[0].at > reach;) {
      auto start = places[0].at;
      auto last = std::ranges::find_if(
          places, [&](auto &p) { return p.at - start > 2 * reach; });
      // One check jumps over the trap, best in no loop and near the middle.
      auto middle = start + (std::prev(last)->at - start) / 2;
      auto host = last;
      std::pair<unsigned, unsigned> best;
      for (auto p = places.begin(); p != last; ++p) {
        auto off = p->at > middle ? p->at - middle : middle - p->at;
        std::pair cost{off > reach / 2 ? ~0u
                       : p->loop       ? p->loop->getLoopDepth()
                                       : 0,
                       off};
        if (check(*p->branch->getParent()) && (host == last || cost < best)) {
          host = p;
          best = cost;
        }
      }
      // Entering the loop from outside would give it a second start.
      auto loop = host == last ? nullptr : host->loop;
      auto together = [&](const Place &p) {
        return p.at - start <= 2 * reach && (!loop || loop->contains(p.branch));
      };
      // One check gains nothing from jumping over a trap of its own.
      if (host == last || std::ranges::count_if(places, together) < 2) {
        places.erase(places.begin());
        continue;
      }
      // Code generation merges equal traps and moves blocks without a
      // successor to the end. A comment makes them differ, and the branch
      // never runs. It goes to the loop of the host, as the blocks of a loop
      // stay together.
      auto chosen = host->branch;
      auto trap = BasicBlock::Create(context, "trap", &fn);
      IRBuilder<> b(trap);
      b.SetCurrentDebugLocation(chosen->getDebugLoc());
      auto type = FunctionType::get(b.getVoidTy(), false);
      b.CreateCall(type,
                   InlineAsm::get(type, "udf #254 @ " + std::to_string(count++),
                                  "", true));
      b.CreateBr(loop ? loop->getHeader() : trap);
      if (loop)
        for (auto &phi : loop->getHeader()->phis())
          phi.addIncoming(PoisonValue::get(phi.getType()), trap);
      for (auto &p : places) {
        if (!together(p))
          continue;
        bool first = traps(p.branch->getSuccessor(0));
        for (unsigned i = 0; i < p.branch->getNumSuccessors(); ++i)
          if (traps(p.branch->getSuccessor(i)))
            p.branch->setSuccessor(i, trap);
        // Even odds put the trap behind its host. Higher ones would make the
        // rest of the function look unused.
        if (isa<CondBrInst>(p.branch)) {
          unsigned rare = 1, usual = p.branch == chosen ? 1 : 1u << 20;
          p.branch->setMetadata(
              LLVMContext::MD_prof,
              weights.createBranchWeights(first ? rare : usual,
                                          first ? usual : rare));
        }
      }
      std::erase_if(places, together);
    }
  }

public:
  Tuner(Function &fn, const Target &target)
      : fn(fn),
        narrow(target == Target::CortexM0 || target == Target::CortexM23) {}
  void run() {
    {
      DominatorTree tree(fn);
      for (auto &block : fn)
        if (auto c = check(block))
          fuse(*c, tree);
    }
    for (auto &block : fn)
      if (auto c = check(block))
        branchOnFlag(*c);
    if (narrow) {
      DominatorTree tree(fn);
      spread(LoopInfo(tree));
    }
    for (auto &block : make_early_inc_range(fn))
      if (traps(&block) && pred_empty(&block) && !block.isEntryBlock())
        block.eraseFromParent();
  }
};
} // namespace
bool tune(Module &module, const Target &target) {
  for (auto &fn : module)
    if (!fn.isDeclaration())
      Tuner(fn, target).run();
  return !verifyModule(module, &errs());
}
} // namespace alloy
