#include "Frontend.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <llvm/Support/Endian.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <set>

namespace alloy {
Text targetName(Target target) {
  switch (target) {
  case Target::CortexM33:
    return "thumbv8m.main-none-eabi";
  case Target::CortexM4:
    return "thumbv7em-none-eabi";
  case Target::RV32IM:
    return "riscv32-unknown-elf";
  case Target::Host:
    return "host";
  }
  llvm_unreachable("unknown target");
}
namespace {
namespace fs = std::filesystem;
using Args = std::vector<std::string>;
struct Failed {};
struct Staging {
  fs::path path;
  ~Staging() {
    std::error_code ec;
    if (!path.empty())
      fs::remove_all(path, ec);
  }
};

class Project {
  Diagnostics &diag;
  Target target;
  ProjectOptions options;
  const BuildStep *flashStep = nullptr;
  fs::path root, output;
  std::string compiler;
  Staging staging;
  std::set<fs::path> inputs, outputs;
  Text span;

  [[noreturn]] void fail(const std::string &message) {
    diag.error(span, message);
    throw Failed{};
  }
  bool stackReport() const {
    return options.stack || options.budget.stack || options.budget.tasks;
  }
  void declareOutput(const std::string &name) {
    fs::path file = name;
    if (file.has_parent_path() || file == "." || file == ".." ||
        file == ".work")
      fail("expected a single artifact name");
    auto dest = output / file;
    if (!outputs.insert(dest).second)
      fail("duplicate project output " + name);
    if (fs::is_symlink(dest) ||
        (fs::exists(dest) && !fs::is_regular_file(dest)))
      fail("invalid output " + name);
  }
  void validate(BuildStep &step) {
    span = step.span;
    auto op = step.action;
    auto &args = step.args;
    bool host = target == Target::Host;
    if (op == "build_check" || op == "build_test") {
      if (args.size() != 1)
        fail("expected one Alloy source");
    } else if (op == "build_exe") {
      if (!host || args.size() < 2)
        fail("build_exe requires a host source and output name");
      declareOutput(args[1]);
    } else if (op == "build_object") {
      if (host || args.size() != 2)
        fail(
            "build_object requires an embedded target, source and output name");
      declareOutput(args[1]);
    } else if (op == "build_firmware" || op == "build_flash") {
      if (op == "build_flash") {
        if (options.board.empty() || flashStep)
          fail("build_flash requires --board and a single flash image");
        flashStep = &step;
      }
      if (host || args.size() != 4)
        fail(std::string(op) + " requires an embedded target, source, name, "
                               "assembly and linker script");
      declareOutput(args[1] + ".elf");
      declareOutput(args[1] + ".bin");
      if (stackReport())
        declareOutput(args[1] + ".resources.json");
    } else
      fail("unknown project action " + std::string(op));
    for (size_t i = 0; i < args.size(); ++i) {
      if (i == 1)
        continue;
      auto path = root / args[i];
      if (!fs::is_regular_file(path))
        fail("missing project input " + args[i]);
      auto ext = path.extension();
      if (!i && ext != ".alloy")
        fail("expected .alloy source");
      if (i >= 2 && op == "build_exe" && ext != ".c" && ext != ".o")
        fail("expected C or object input");
      if (i >= 2 && (op == "build_firmware" || op == "build_flash") &&
          (i == 2 ? (ext != ".S" && ext != ".s") : ext != ".ld"))
        fail("expected startup assembly and .ld script");
      args[i] = fs::canonical(path).string();
      inputs.insert(args[i]);
    }
  }
  void run(Args command) {
    if (command.front() == compiler &&
        (command[1] == "object" || command[1] == "build")) {
      if (options.debug)
        command.insert(command.begin() + 2, "-g");
      if (!options.optimization.empty())
        command.insert(command.begin() + 2, std::string(options.optimization));
    }
    auto tool = llvm::sys::findProgramByName(command.front());
    if (!tool)
      fail("cannot locate " + command.front());
    std::vector<llvm::StringRef> args(command.begin(), command.end());
    std::string message;
    if (llvm::sys::ExecuteAndWait(*tool, args, std::nullopt, {}, 0, 0,
                                  &message) != 0)
      fail("project step failed running " + command.front() + " " + message);
  }
  void checkImage(const fs::path &path) {
    constexpr uint32_t base = 0x10000000;
    auto image = llvm::MemoryBuffer::getFile(path.string());
    if (!image || (*image)->getBufferSize() <= 0x400 ||
        (*image)->getBufferSize() > 128 * 1024)
      fail("invalid FRDM-MCXN947 flash image size");
    auto bytes = (*image)->getBuffer();
    auto word = [&](unsigned index) {
      return llvm::support::endian::read32le(bytes.data() + index * 4);
    };
    if (word(0) <= 0x30000000 || word(0) > 0x30008000 || (word(0) & 7))
      fail("invalid FRDM-MCXN947 initial stack pointer");
    for (unsigned i = 1; i < 172; ++i) {
      auto address = word(i);
      if (i == 8 || i == 9 || i == 10 || i == 13) {
        if (address)
          fail("expected plain unsigned FRDM-MCXN947 vectors");
      } else if (!(address & 1) || address < base + 0x400 ||
                 address >= base + bytes.size())
        fail("invalid FRDM-MCXN947 flash vector " + std::to_string(i));
    }
  }

  void program(const fs::path &image) {
    auto overridePath = std::getenv("ALLOY_LINKSERVER");
    std::string tool =
        overridePath ? overridePath : "/opt/linkserver/LinkServer";
    auto invoke = [&](std::string action, Args tail) {
      Args cmd{tool, action, "--update-mode", "none"};
      if (!options.probe.empty())
        cmd.insert(cmd.end(), {"--probe", std::string(options.probe)});
      cmd.push_back("MCXN947:FRDM-MCXN947");
      cmd.insert(cmd.end(), tail.begin(), tail.end());
      llvm::outs() << "LinkServer " << (tail.empty() ? action : tail.front())
                   << "\n";
      llvm::outs().flush();
      run(cmd);
    };
    invoke("flash",
           {"load", "--no-reset", "--addr", "0x10000000", image.string()});
    invoke("flash", {"verify", "--addr", "0x10000000", image.string()});
    invoke("reset", {});
  }

  void execute(const BuildStep &step) {
    span = step.span;
    auto op = step.action;
    auto &args = step.args;
    llvm::outs() << op << " " << args.front() << "\n";
    llvm::outs().flush();
    if (op == "build_test") {
      run({compiler, "test", args.front()});
      return;
    }
    if (op == "build_exe") {
      Args cmd{compiler, "build", args[0], (staging.path / args[1]).string()};
      cmd.insert(cmd.end(), args.begin() + 2, args.end());
      run(cmd);
      return;
    }
    auto triple = "--target=" + std::string(targetName(target));
    if (op == "build_check") {
      Args cmd{compiler, "check"};
      if (target != Target::Host)
        cmd.push_back(triple);
      cmd.push_back(args[0]);
      run(cmd);
      return;
    }
    if (op == "build_object") {
      run({compiler, "object", triple, args[0],
           (staging.path / args[1]).string()});
      return;
    }
    auto temp = staging.path / ".work";
    fs::create_directory(temp);
    auto obj = (temp / "app.o").string(),
         startup = (temp / "startup.o").string();
    auto base = (staging.path / args[1]).string();
    run({compiler, "object", triple, args[0], obj});
    Args assemble{"clang", triple};
    if (options.debug)
      assemble.push_back("-g");
    if (target == Target::RV32IM)
      assemble.insert(assemble.end(), {"-march=rv32im", "-mabi=ilp32"});
    else
      assemble.insert(
          assemble.end(),
          {target == Target::CortexM33 ? "-mcpu=cortex-m33" : "-mcpu=cortex-m4",
           "-mfloat-abi=soft"});
    assemble.insert(assemble.end(), {"-c", args[2], "-o", startup});
    run(assemble);
    run({"ld.lld", "-T", args[3], "--gc-sections", "--no-undefined", startup,
         obj, "-o", base + ".elf"});
    if ((options.size || options.budget.enabled()) &&
        !reportSize(base + ".elf", args[1], options.budget))
      throw Failed{};
    if (stackReport() &&
        !reportStack(base + ".elf", args[1], options.budget,
                     options.stackOptions, base + ".resources.json"))
      throw Failed{};
    run({"llvm-objcopy", "-O", "binary", base + ".elf", base + ".bin"});
  }

public:
  Project(Diagnostics &diag, Target target, const char *argv0,
          ProjectOptions options)
      : diag(diag), target(target), options(options),
        compiler(llvm::sys::fs::getMainExecutable(
            argv0, reinterpret_cast<void *>(&project))) {}
  int build(std::vector<BuildStep> &plan, Text file, Text source) {
    span = source;
    try {
      if (plan.empty())
        fail("project has no actions for the selected target");
      root = fs::canonical(file).parent_path();
      output = root / "build" / "alloy" /
               (options.board.empty() ? targetName(target) : options.board);
      if (fs::weakly_canonical(output) != output)
        fail("project output directory cannot use symlinks");
      for (auto &step : plan)
        validate(step);
      if ((options.size || options.budget.enabled() || stackReport()) &&
          !flashStep && std::ranges::none_of(plan, [](auto &s) {
            return s.action == "build_firmware";
          }))
        fail("resource reporting requires a linked firmware image");
      if (options.flash && !flashStep)
        fail("--flash requires a build_flash action");
      for (auto &path : outputs)
        if (inputs.contains(path))
          fail("project output overwrites an input");
      if (!outputs.empty()) {
        fs::create_directories(output);
        llvm::SmallString<128> tmp;
        if (auto ec = llvm::sys::fs::createUniqueDirectory(
                (output / ".stage").string(), tmp))
          fail(ec.message());
        staging.path = tmp.str().str();
      }
      // Publish only after all checks, tests and tool invocations succeeded.
      for (auto &step : plan)
        execute(step);
      if (flashStep) {
        span = flashStep->span;
        auto image = staging.path / (flashStep->args[1] + ".bin");
        checkImage(image);
        // Keep a private copy so another build cannot replace the bytes
        // between publication, programming and verification.
        if (options.flash)
          fs::copy_file(image, staging.path / ".work" / "flash.bin");
      }
      for (auto &path : outputs) {
        fs::rename(staging.path / path.filename(), path);
        llvm::outs() << "built " << path.string() << "\n";
      }
      if (options.flash)
        program(staging.path / ".work" / "flash.bin");
      return 0;
    } catch (const fs::filesystem_error &error) {
      diag.error(span, error.what());
    } catch (Failed &) {
    }
    return 1;
  }
};
} // namespace
int project(Tree &tree, Diagnostics &diag, Target target, Text path,
            const char *argv0, ProjectOptions options) {
  BuildPlan plan{options.board, {}};
  runGenerators(tree, diag, target, &plan);
  if (diag.errors)
    return 1;
  auto &module = tree.nodes[tree.root];
  if (!module.children.empty()) {
    diag.error(tree.nodes[module.children.front()].span,
               "project files accept only #run blocks and #meta helpers");
    return 1;
  }
  return Project(diag, target, argv0, options)
      .build(plan.steps, path, module.span);
}
} // namespace alloy
