#include "Frontend.h"
#include <algorithm>
#include <functional>
#include <llvm-c/Target.h>
#include <llvm/BinaryFormat/Magic.h>
#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCDisassembler/MCDisassembler.h>
#include <llvm/MC/MCInst.h>
#include <llvm/MC/MCInstPrinter.h>
#include <llvm/MC/MCInstrAnalysis.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/MCTargetOptions.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/DataExtractor.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>

namespace alloy {
namespace {
using namespace llvm;
constexpr size_t nowhere = SIZE_MAX;
constexpr const char *recursive = "is recursive";
constexpr const char *missing =
    "no vector table with the entry point as its reset vector";

struct Function {
  std::string name;
  uint64_t start = 0, end = 0;
  // Compiled functions have a size. The end of assembly code is only a guess.
  bool sized = false;
  std::optional<uint64_t> frame;
  // Why the frame or a callee cannot be determined.
  std::string unknown;
  std::set<size_t> calls;
  bool returns = false;
  // Frame and callees together, filled in by the call graph.
  std::optional<uint64_t> total;
  size_t deepest = nowhere;
  std::string assumption;
};
struct Handler {
  std::vector<unsigned> vectors;
  size_t function = nowhere;
  uint64_t count = 1;
};

class Firmware {
  Text name;
  object::ELF32LEObjectFile object;
  bool arm;
  std::vector<Function> functions;
  std::map<uint64_t, size_t> starts;
  // Code and data ranges inside sections, from the mapping symbols.
  std::map<uint64_t, bool> code;
  size_t entry = nowhere;
  std::vector<Handler> handlers;
  bool table = false;
  uint64_t exceptionFrame = 36, storage = 0, capacity = 0;
  std::set<std::string> unused;

  std::unique_ptr<MCRegisterInfo> registers;
  std::unique_ptr<MCAsmInfo> syntax;
  std::unique_ptr<MCInstrInfo> instructions;
  std::unique_ptr<MCSubtargetInfo> cpu;
  std::unique_ptr<MCContext> context;
  std::unique_ptr<MCDisassembler> disassembler;
  std::unique_ptr<MCInstPrinter> printer;
  std::unique_ptr<MCInstrAnalysis> branches;
  MCRegister stackPointer;

  bool error(const Twine &message) {
    errs() << name << ": " << message << "\n";
    return false;
  }
  bool prepare() {
    LLVMInitializeARMTargetInfo();
    LLVMInitializeARMTargetMC();
    LLVMInitializeARMDisassembler();
    LLVMInitializeRISCVTargetInfo();
    LLVMInitializeRISCVTargetMC();
    LLVMInitializeRISCVDisassembler();
    // Cortex-M33 decodes all Cortex-M4 instructions as well.
    Triple triple(arm ? "thumbv8m.main-none-eabi" : "riscv32-unknown-elf");
    std::string message;
    auto target = TargetRegistry::lookupTarget(triple, message);
    if (!target)
      return error(message);
    MCTargetOptions options;
    registers.reset(target->createMCRegInfo(triple));
    syntax.reset(target->createMCAsmInfo(*registers, triple, options));
    instructions.reset(target->createMCInstrInfo());
    cpu.reset(target->createMCSubtargetInfo(
        triple, arm ? "cortex-m33" : "generic-rv32", arm ? "" : "+m,+a,+c"));
    context = std::make_unique<MCContext>(triple, *syntax, *registers, *cpu);
    disassembler.reset(target->createMCDisassembler(*cpu, *context));
    printer.reset(
        target->createMCInstPrinter(triple, syntax->getAssemblerDialect(),
                                    *syntax, *instructions, *registers));
    branches.reset(target->createMCInstrAnalysis(instructions.get()));
    if (!disassembler || !printer || !branches)
      return error("no disassembler for this firmware");
    for (unsigned i = 1; i < registers->getNumRegs(); ++i)
      if (StringRef(registers->getName(i)) == (arm ? "SP" : "X2"))
        stackPointer = i;
    return true;
  }

  uint64_t address(uint64_t value) const { return arm ? value & ~1ULL : value; }
  size_t containing(uint64_t at) const {
    auto next = starts.upper_bound(at);
    if (next == starts.begin())
      return nowhere;
    auto id = std::prev(next)->second;
    return at < functions[id].end ? id : nowhere;
  }

  Error load() {
    for (auto symbol : object.symbols()) {
      auto title = symbol.getName();
      auto type = symbol.getType();
      auto value = symbol.getValue();
      auto section = symbol.getSection();
      if (!title || !type || !value || !section)
        return joinErrors(joinErrors(title.takeError(), type.takeError()),
                          joinErrors(value.takeError(), section.takeError()));
      if (title->starts_with("alloy.task.") ||
          title->starts_with("alloy.event."))
        if (*type == object::SymbolRef::ST_Data) {
          storage += symbol.getSize();
          // One byte per slot, and needed for as long as tasks are polled.
          if (*title == "alloy.task.kinds")
            capacity = symbol.getSize();
        }
      if (*section == object.section_end() || !(*section)->isText())
        continue;
      if (title->starts_with("$")) {
        code[*value] = !title->starts_with("$d");
        continue;
      }
      if (*type != object::SymbolRef::ST_Function)
        continue;
      auto at = address(*value);
      auto [it, fresh] = starts.try_emplace(at, functions.size());
      if (fresh)
        functions.emplace_back().start = at;
      auto &f = functions[it->second];
      f.sized |= symbol.getSize() > 0;
      f.end = std::max(f.end, at + symbol.getSize());
      // Prefer the source name over the vector alias at the same address.
      if (f.name.empty() || (StringRef(f.name).starts_with("alloy.handler.") &&
                             !title->starts_with("alloy.handler.")))
        f.name = title->str();
    }
    for (auto it = starts.begin(); it != starts.end(); ++it) {
      auto &f = functions[it->second];
      if (f.sized)
        continue;
      for (auto section : object.sections())
        if (section.isText() && f.start >= section.getAddress() &&
            f.start < section.getAddress() + section.getSize())
          f.end = section.getAddress() + section.getSize();
      if (auto next = std::next(it); next != starts.end())
        f.end = std::min(f.end, next->first);
    }
    for (auto section : object.sections()) {
      auto title = section.getName();
      if (!title)
        return title.takeError();
      if (*title != ".stack_sizes")
        continue;
      auto bytes = section.getContents();
      if (!bytes)
        return bytes.takeError();
      DataExtractor data(*bytes, true);
      DataExtractor::Cursor at(0);
      while (at && !data.eof(at)) {
        auto start = address(data.getU32(at));
        auto size = data.getULEB128(at);
        if (auto it = starts.find(start); at && it != starts.end())
          functions[it->second].frame = size;
      }
      if (!at)
        return at.takeError();
    }
    return Error::success();
  }

  static void fail(Function &f, const Twine &reason) {
    if (f.unknown.empty())
      f.unknown = reason.str();
  }
  // Stack space claimed by one instruction, or nothing if it is unclear.
  static std::optional<uint64_t> claimed(StringRef op, StringRef args) {
    uint64_t count = args.count(',') + 1, bytes;
    if (op.starts_with("pop") || op.starts_with("vpop") ||
        op.starts_with("ldm") || op.starts_with("ldr") ||
        op.starts_with("vldm"))
      return 0;
    if (op.starts_with("push"))
      return count * 4;
    if (op.starts_with("vpush"))
      return count * 8;
    if (op.starts_with("stmdb"))
      return (count - 1) * 4;
    auto amount = args.substr(args.rfind(',') + 1).trim();
    amount.consume_back("!");
    amount.consume_back("]");
    amount.consume_front("#");
    bool negative = amount.consume_front("-");
    if (amount.getAsInteger(0, bytes))
      return std::nullopt;
    if (op.starts_with("str"))
      return negative ? bytes : 0;
    if (op.starts_with("sub") &&
        (args.starts_with("sp, sp,") || args.count(',') == 1))
      return bytes;
    if (op.starts_with("add") &&
        (args.starts_with("sp, sp,") || args.count(',') == 1))
      return negative ? bytes : 0;
    return std::nullopt;
  }

  void decode(size_t id, ArrayRef<uint8_t> bytes, uint64_t base) {
    auto &f = functions[id];
    uint64_t pushed = 0;
    bool large = false, loops = false;
    // Returns the length, or zero to stop. `next` tells whether execution can
    // continue after the instruction.
    auto step = [&](uint64_t at, bool &next,
                    std::vector<uint64_t> &targets) -> uint64_t {
      MCInst inst;
      uint64_t size = 0;
      if (disassembler->getInstruction(inst, size, bytes.slice(at - base), at,
                                       nulls()) != MCDisassembler::Success) {
        fail(f, "has code that cannot be decoded");
        return 0;
      }
      std::string line;
      raw_string_ostream out(line);
      printer->printInst(&inst, at, "", *cpu, out);
      auto [op, args] = StringRef(line).trim().split('\t');
      args = args.trim();
      auto &info = instructions->get(inst.getOpcode());
      // Conditional forms carry a suffix, as in bxeq, and can fall through.
      auto plain = op.split('.').first;
      bool always = !arm || plain == "bx" || plain == "pop" || plain == "ldm" ||
                    plain == "ldr";
      next = !(plain == "b" || plain == "j" || plain == "jr" ||
               plain == "udf" || (plain == "bx" && arm));
      if (info.hasDefOfPhysReg(inst, stackPointer, *registers)) {
        auto amount = claimed(op, args);
        if (amount)
          pushed += *amount;
        else if ((op.starts_with("sub") || op.starts_with("add")) &&
                 args.starts_with("sp, sp,"))
          large = true;
        else
          fail(f, f.frame ? "moves the stack pointer by an unknown amount"
                          : "changes the stack pointer without frame data");
      }
      if (op.starts_with("msr")) {
        auto reg = args.split(',').first.lower();
        bool initial = id == entry && reg == "msp";
        if (!initial &&
            (StringRef(reg).starts_with("msp") ||
             StringRef(reg).starts_with("psp") ||
             StringRef(reg).starts_with("control")) &&
            !StringRef(reg).contains("lim"))
          fail(f, "switches stacks");
      }
      // Lazy stacking reserves room for the floating-point registers.
      if (arm && op.starts_with("v"))
        exceptionFrame = 108;
      if (op.starts_with("svc") || op.starts_with("tb") || op == "ecall" ||
          op == "ebreak")
        return size;
      bool returning =
          branches->isReturn(inst) || op == "ret" || op == "mret" ||
          (op.starts_with("bx") && args == "lr") ||
          (op.starts_with("ldr") && args.starts_with("pc, [sp]")) ||
          ((op.starts_with("pop") || op.starts_with("ldm")) &&
           args.contains("pc"));
      branches->updateState(inst, cpu.get(), at);
      if (returning) {
        f.returns = true;
        next = !always;
        return size;
      }
      if (!branches->mayAffectControlFlow(inst, *registers) || info.isTrap())
        return size;
      uint64_t target;
      if (!branches->evaluateBranch(inst, at, size, target)) {
        fail(f, branches->isCall(inst) ? "calls through a pointer"
                                       : "jumps through a pointer");
        f.returns = true;
        return size;
      }
      target = address(target);
      if (!branches->isCall(inst) && target >= f.start && target < f.end) {
        loops |= target <= at;
        targets.push_back(target);
        return size;
      }
      auto callee = containing(target);
      if (callee == nowhere)
        fail(f, "calls code without a function symbol");
      else
        f.calls.insert(callee);
      f.returns |= !branches->isCall(inst);
      return size;
    };
    branches->resetState();
    if (f.sized) {
      for (auto at = f.start; at < f.end;) {
        auto range = code.upper_bound(at);
        auto limit =
            range == code.end() ? f.end : std::min(f.end, range->first);
        if (range != code.begin() && !std::prev(range)->second) {
          at = limit;
          continue;
        }
        bool next;
        std::vector<uint64_t> targets;
        auto size = step(at, next, targets);
        if (!size)
          break;
        at += size;
      }
    } else {
      // Assembly can mix in data, so follow the instructions from the start.
      std::vector<uint64_t> work{f.start};
      std::set<uint64_t> seen;
      while (!work.empty()) {
        auto at = work.back();
        work.pop_back();
        branches->resetState();
        for (bool next = true; next && seen.insert(at).second;) {
          if (at >= f.end) {
            if (auto callee = containing(at); callee != nowhere)
              f.calls.insert(callee);
            else
              fail(f, "runs past its end");
            f.returns = true;
            break;
          }
          auto size = step(at, next, work);
          if (!size)
            break;
          at += size;
        }
      }
      if (!f.frame && !pushed && !large)
        f.frame = 0;
    }
    // Without a loop, each step runs at most once, so code claims at most
    // their sum. Compiled code has frame data, which also covers its loops.
    if (!f.frame && pushed && !large && !loops)
      f.frame = pushed;
    if (!f.frame)
      fail(f, pushed || large ? "changes the stack pointer without frame data"
                              : "has no frame data");
    // Space for outgoing arguments is missing from the frame data if it is
    // claimed around each call. The sum of all steps covers it.
    if (f.frame && large && *f.frame < 4096)
      fail(f, "moves the stack pointer by an unknown amount");
    if (f.frame)
      f.frame = std::max(*f.frame, pushed);
  }

  Error scan() {
    for (auto section : object.sections()) {
      if (!section.isText())
        continue;
      auto contents = section.getContents();
      if (!contents)
        return contents.takeError();
      auto first = section.getAddress();
      for (size_t id = 0; id < functions.size(); ++id)
        if (functions[id].start >= first &&
            functions[id].start < first + contents->size()) {
          functions[id].end =
              std::min<uint64_t>(functions[id].end, first + contents->size());
          decode(id, arrayRefFromStringRef(*contents), first);
        }
    }
    return Error::success();
  }

  // The second word of a Cortex-M vector table holds the entry point.
  Error findHandlers() {
    std::map<size_t, std::vector<unsigned>> found;
    table = !arm;
    for (auto section : object.sections()) {
      if (table || section.isVirtual() ||
          !(object::ELFSectionRef(section).getFlags() & ELF::SHF_ALLOC))
        continue;
      auto contents = section.getContents();
      if (!contents)
        return contents.takeError();
      DataExtractor data(*contents, true);
      uint64_t at = 4;
      if (contents->size() < 8 ||
          data.getU32(&at) != (functions[entry].start | 1))
        continue;
      table = true;
      for (unsigned vector = 2; vector < 496 && at + 4 <= contents->size();
           ++vector)
        if (auto value = data.getU32(&at)) {
          auto it = starts.find(address(value));
          found[it == starts.end() ? nowhere : it->second].push_back(vector);
        }
    }
    for (auto &[function, vectors] : found) {
      // Nothing useful runs after a handler that never returns, so only its
      // first activation counts.
      bool returns = function == nowhere || functions[function].returns;
      handlers.push_back({vectors, function, returns ? vectors.size() : 1});
    }
    return Error::success();
  }

  // Tarjan's algorithm. Callees are finished before their callers.
  void resolve() {
    auto count = functions.size();
    std::vector<size_t> index(count), low(count), stack;
    std::vector<bool> open(count);
    size_t next = 0;
    for (auto &f : functions) {
      f.total.reset();
      f.deepest = nowhere;
    }
    std::function<void(size_t)> visit = [&](size_t id) {
      auto &f = functions[id];
      index[id] = low[id] = ++next;
      stack.push_back(id);
      open[id] = true;
      for (auto callee : f.calls)
        if (!index[callee]) {
          visit(callee);
          low[id] = std::min(low[id], low[callee]);
        } else if (open[callee])
          low[id] = std::min(low[id], index[callee]);
      if (low[id] != index[id])
        return;
      std::vector<size_t> group;
      do {
        group.push_back(stack.back());
        open[stack.back()] = false;
        stack.pop_back();
      } while (group.back() != id);
      if (group.size() > 1 || f.calls.contains(id)) {
        for (auto member : group)
          fail(functions[member], recursive);
        return;
      }
      if (!f.unknown.empty())
        return;
      uint64_t most = 0;
      for (auto callee : f.calls) {
        auto &total = functions[callee].total;
        if (!total)
          return;
        if (f.deepest == nowhere || *total > most) {
          most = *total;
          f.deepest = callee;
        }
      }
      f.total = *f.frame + most;
    };
    for (size_t id = 0; id < count; ++id)
      if (!index[id])
        visit(id);
  }

  std::string vectorNames(const Handler &h) const {
    std::string out;
    for (size_t i = 0; i < h.vectors.size(); ++i) {
      auto first = h.vectors[i];
      while (i + 1 < h.vectors.size() && h.vectors[i + 1] == h.vectors[i] + 1)
        ++i;
      out += (out.empty() ? "" : ",") + std::to_string(first);
      if (h.vectors[i] != first)
        out += "-" + std::to_string(h.vectors[i]);
    }
    return out;
  }
  std::vector<size_t> path(size_t id) const {
    std::vector<size_t> out;
    for (; id != nowhere; id = functions[id].deepest)
      out.push_back(id);
    return out;
  }
  // Every function that keeps a path from being bounded.
  std::set<size_t> causes(size_t root) const {
    std::set<size_t> out, seen{root};
    std::vector<size_t> work{root};
    while (!work.empty()) {
      auto id = work.back();
      work.pop_back();
      if (!functions[id].unknown.empty())
        out.insert(id);
      for (auto callee : functions[id].calls)
        if (seen.insert(callee).second)
          work.push_back(callee);
    }
    return out;
  }

public:
  Firmware(Text name, object::ELF32LEObjectFile object)
      : name(name), object(std::move(object)) {
    arm = this->object.getArch() == Triple::thumb ||
          this->object.getArch() == Triple::arm;
  }
  bool analyze(const StackOptions &options) {
    if (!prepare())
      return false;
    if (auto bad = load())
      return error(toString(std::move(bad)));
    auto start = object.getStartAddress();
    if (!start)
      return error(toString(start.takeError()));
    entry = containing(address(*start));
    if (entry == nowhere || functions[entry].start != address(*start))
      return error("the entry point has no function symbol");
    if (auto bad = scan())
      return error(toString(std::move(bad)));
    for (auto &f : functions)
      if (!f.frame)
        fail(f, "lies outside the code");
    if (auto bad = findHandlers())
      return error(toString(std::move(bad)));
    resolve();
    // A bound replaces a function and all of its callees, but only where the
    // analysis has no answer of its own.
    std::vector<std::pair<size_t, uint64_t>> applied;
    for (auto &[title, bytes] : options.assumed) {
      bool used = false;
      for (size_t id = 0; id < functions.size(); ++id)
        if (functions[id].name == title && !functions[id].total) {
          if (functions[id].frame && bytes < *functions[id].frame)
            return error("assumed stack of " + title + " is below its own " +
                         Twine(*functions[id].frame) + " byte frame");
          applied.push_back({id, bytes});
          used = true;
        }
      if (!used)
        unused.insert(title);
    }
    for (auto [id, bytes] : applied) {
      auto &f = functions[id];
      f.assumption = f.unknown.empty() ? "has an unknown callee" : f.unknown;
      f.calls.clear();
      f.unknown.clear();
      f.frame = bytes;
    }
    // A bound can also break a cycle.
    for (auto &f : functions)
      if (f.unknown == recursive)
        f.unknown.clear();
    resolve();
    return true;
  }

  bool report(const Budget &limits, const StackOptions &options,
              StringRef json) {
    struct Activation {
      size_t handler;
      std::optional<uint64_t> bytes;
    };
    std::vector<Activation> nested;
    for (size_t i = 0; i < handlers.size(); ++i) {
      auto &h = handlers[i];
      auto bytes =
          h.function == nowhere ? std::nullopt : functions[h.function].total;
      if (bytes)
        *bytes += exceptionFrame;
      for (uint64_t n = 0; n < h.count; ++n)
        nested.push_back({i, bytes});
    }
    auto depth = options.nesting.value_or(UINT64_MAX);
    bool known = functions[entry].total.has_value() && (table || !depth);
    // An unbounded handler could be among the deepest ones.
    if (depth)
      for (auto &n : nested)
        known &= n.bytes.has_value();
    std::ranges::sort(nested, [](auto &a, auto &b) {
      return a.bytes.value_or(0) > b.bytes.value_or(0);
    });
    nested.resize(std::min<uint64_t>(depth, nested.size()));
    uint64_t total = functions[entry].total.value_or(0);
    for (auto &n : nested)
      total += n.bytes.value_or(0);

    auto describe = [&](size_t id) {
      std::string text;
      if (!functions[id].total)
        return text;
      for (auto step : path(id))
        text += (text.empty() ? "" : " > ") + functions[step].name + " " +
                std::to_string(*functions[step].frame);
      return text;
    };
    auto amount = [](std::optional<uint64_t> value) {
      return value ? std::to_string(*value) : std::string("unknown");
    };
    outs() << name << "  stack="
           << (known ? std::to_string(total) : std::string("unknown"))
           << "  tasks=" << storage << " bytes";
    if (capacity)
      outs() << " (" << capacity << " slots, part of ram)";
    outs() << "\n  entry  " << amount(functions[entry].total) << "  "
           << describe(entry) << "\n";
    for (auto &h : handlers) {
      outs() << "  interrupt " << vectorNames(h) << "  ";
      if (h.function == nowhere)
        outs() << "unknown  no function symbol\n";
      else {
        auto bytes = functions[h.function].total;
        outs() << amount(bytes ? std::optional(*bytes + exceptionFrame)
                               : std::nullopt)
               << (h.count > 1 ? " x " + std::to_string(h.count) : "")
               << "  exception " << exceptionFrame;
        if (bytes)
          outs() << " > " << describe(h.function);
        outs() << "\n";
      }
    }
    if (!table)
      outs() << "  unknown  " << missing << "\n";
    size_t poll = nowhere;
    for (size_t id = 0; id < functions.size(); ++id)
      if (functions[id].name == "alloy.task.poll")
        poll = id;
    if (poll != nowhere)
      outs() << "  task_poll  " << amount(functions[poll].total) << "  "
             << describe(poll) << "\n";
    std::set<size_t> open = causes(entry);
    for (auto &h : handlers)
      if (h.function != nowhere)
        open.merge(causes(h.function));
    for (auto id : open)
      outs() << "  unknown  " << functions[id].name << " "
             << functions[id].unknown << "\n";
    for (auto &f : functions)
      if (!f.assumption.empty())
        outs() << "  assumed  " << f.name << " " << *f.frame
               << " bytes with callees, " << f.name << " " << f.assumption
               << "\n";
    for (auto &title : unused)
      outs() << "  assumed  " << title << " not needed\n";
    if (options.nesting)
      outs() << "  assumed  at most " << *options.nesting
             << " nested interrupts\n";
    if (options.functions)
      for (auto &[at, id] : starts) {
        auto &f = functions[id];
        outs() << "  function  " << f.name << "  frame=" << amount(f.frame)
               << "  total=" << amount(f.total) << "\n";
      }

    if (!json.empty()) {
      std::error_code ec;
      raw_fd_ostream out(json, ec);
      if (ec)
        return error(ec.message());
      llvm::json::OStream j(out, 2);
      auto number = [&](StringRef key, std::optional<uint64_t> value) {
        if (value)
          j.attribute(key, static_cast<int64_t>(*value));
        else
          j.attribute(key, nullptr);
      };
      auto route = [&](StringRef key, size_t id) {
        j.attributeArray(key, [&] {
          if (id != nowhere && functions[id].total)
            for (auto step : path(id))
              j.value(functions[step].name);
        });
      };
      j.object([&] {
        j.attribute("version", 1);
        number("stack", known ? std::optional(total) : std::nullopt);
        number("stack_limit", limits.stack);
        number("exception_frame", exceptionFrame);
        j.attributeObject("tasks", [&] {
          number("bytes", storage);
          number("slots", capacity);
          number("limit", limits.tasks);
          j.attribute("included_in_ram", true);
          if (poll != nowhere) {
            number("poll_stack", functions[poll].total);
            route("poll_path", poll);
          }
        });
        j.attributeObject("entry", [&] {
          j.attribute("function", functions[entry].name);
          number("stack", functions[entry].total);
          route("path", entry);
        });
        j.attributeArray("interrupts", [&] {
          for (size_t i = 0; i < handlers.size(); ++i)
            j.object([&] {
              auto &h = handlers[i];
              j.attributeArray("vectors", [&] {
                for (auto v : h.vectors)
                  j.value(v);
              });
              auto total = h.function == nowhere ? std::nullopt
                                                 : functions[h.function].total;
              if (h.function != nowhere)
                j.attribute("function", functions[h.function].name);
              number("stack", total ? std::optional(*total + exceptionFrame)
                                    : std::nullopt);
              j.attribute("counted", static_cast<int64_t>(std::ranges::count(
                                         nested, i, &Activation::handler)));
              route("path", h.function);
            });
        });
        j.attributeArray("functions", [&] {
          for (auto &[at, id] : starts)
            j.object([&] {
              auto &f = functions[id];
              j.attribute("name", f.name);
              j.attribute("address", static_cast<int64_t>(at));
              bool assumed = !f.assumption.empty();
              number("frame", assumed ? std::nullopt : f.frame);
              number("total", f.total);
              if (!f.unknown.empty())
                j.attribute("unknown", f.unknown);
              j.attributeArray("calls", [&] {
                for (auto callee : f.calls)
                  j.value(functions[callee].name);
              });
            });
        });
        j.attributeArray("assumptions", [&] {
          for (auto &f : functions)
            if (!f.assumption.empty())
              j.object([&] {
                j.attribute("function", f.name);
                number("stack", f.frame);
                j.attribute("reason", f.assumption);
                j.attribute("used", true);
              });
          for (auto &title : unused)
            j.object([&] {
              j.attribute("function", title);
              number("stack", options.assumed.at(title));
              j.attribute("used", false);
            });
          if (options.nesting)
            j.object([&] { number("interrupt_nesting", options.nesting); });
        });
      });
      out << "\n";
      out.close();
      if (out.has_error()) {
        ec = out.error();
        out.clear_error();
        return error(ec.message());
      }
    }

    bool ok = true;
    if (limits.stack && !known) {
      ok = error("stack budget cannot be checked, its use is unknown");
      if (!table && depth)
        error(Twine(missing) + ". Use --interrupt-nesting=0 if none can run");
      for (auto id : open)
        error(functions[id].name + " " + functions[id].unknown +
              ". Change it, or give a bound with --assume-stack=" +
              functions[id].name + "=BYTES");
    } else if (limits.stack && total > *limits.stack) {
      ok = error("stack budget exceeded (" + Twine(total) + " > " +
                 Twine(*limits.stack) + " bytes)");
      error("deepest path " + describe(entry));
      if (!nested.empty())
        error("nested interrupts add " +
              Twine(total - *functions[entry].total) + " bytes");
    }
    if (limits.tasks && storage > *limits.tasks)
      ok = error("task budget exceeded (" + Twine(storage) + " > " +
                 Twine(*limits.tasks) + " bytes). " + Twine(capacity) +
                 " slots share the size of the largest task");
    return ok;
  }
};
} // namespace

bool reportStack(Text path, Text name, const Budget &limits,
                 const StackOptions &options, const std::string &json) {
  auto input = llvm::MemoryBuffer::getFile(llvm::StringRef(path));
  if (!input) {
    llvm::errs() << name << ": " << input.getError().message() << "\n";
    return false;
  }
  auto bytes = (*input)->getBuffer();
  namespace elf = llvm::ELF;
  if (llvm::identify_magic(bytes) != llvm::file_magic::elf_executable ||
      bytes.size() < sizeof(elf::Elf32_Ehdr) ||
      bytes[elf::EI_CLASS] != elf::ELFCLASS32 ||
      bytes[elf::EI_DATA] != elf::ELFDATA2LSB ||
      (bytes[18] != elf::EM_ARM &&
       static_cast<unsigned char>(bytes[18]) != elf::EM_RISCV)) {
    llvm::errs() << name << ": expected linked Arm or RISC-V ELF32 firmware\n";
    return false;
  }
  auto object =
      llvm::object::ELF32LEObjectFile::create((*input)->getMemBufferRef());
  if (!object) {
    llvm::errs() << name << ": " << llvm::toString(object.takeError()) << "\n";
    return false;
  }
  Firmware firmware(name, std::move(*object));
  return firmware.analyze(options) && firmware.report(limits, options, json);
}
} // namespace alloy
