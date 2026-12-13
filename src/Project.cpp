#include "Frontend.h"
#include <filesystem>
#include <llvm/Support/FileSystem.h>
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
  bool debug;
  fs::path root, output;
  std::string compiler;
  Staging staging;
  std::set<fs::path> inputs, outputs;
  Text span;

  [[noreturn]] void fail(const std::string &message) {
    diag.error(span, message);
    throw Failed{};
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
    } else if (op == "build_firmware") {
      if (host || args.size() != 4)
        fail("build_firmware requires an embedded target, source, name, "
             "assembly and linker script");
      declareOutput(args[1] + ".elf");
      declareOutput(args[1] + ".bin");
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
      if (i >= 2 && op == "build_firmware" &&
          (i == 2 ? (ext != ".S" && ext != ".s") : ext != ".ld"))
        fail("expected startup assembly and .ld script");
      args[i] = fs::canonical(path).string();
      inputs.insert(args[i]);
    }
  }
  void run(Args command) {
    if (debug && command.front() == compiler &&
        (command[1] == "object" || command[1] == "build"))
      command.insert(command.begin() + 2, "-g");
    auto tool = llvm::sys::findProgramByName(command.front());
    if (!tool)
      fail("cannot locate " + command.front());
    std::vector<llvm::StringRef> args(command.begin(), command.end());
    std::string message;
    if (llvm::sys::ExecuteAndWait(*tool, args, std::nullopt, {}, 0, 0,
                                  &message) != 0)
      fail("project step failed running " + command.front() + " " + message);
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
    if (debug)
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
    run({"llvm-objcopy", "-O", "binary", base + ".elf", base + ".bin"});
  }

public:
  Project(Diagnostics &diag, Target target, const char *argv0, bool debug)
      : diag(diag), target(target), debug(debug),
        compiler(llvm::sys::fs::getMainExecutable(
            argv0, reinterpret_cast<void *>(&project))) {}
  int build(BuildPlan &plan, Text file, Text source) {
    span = source;
    try {
      if (plan.empty())
        fail("project has no actions for the selected target");
      root = fs::canonical(file).parent_path();
      output = root / "build" / "alloy" / targetName(target);
      if (fs::weakly_canonical(output) != output)
        fail("project output directory cannot use symlinks");
      for (auto &step : plan)
        validate(step);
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
      for (auto &path : outputs) {
        fs::rename(staging.path / path.filename(), path);
        llvm::outs() << "built " << path.string() << "\n";
      }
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
            const char *argv0, bool debug) {
  BuildPlan plan;
  runGenerators(tree, diag, target, &plan);
  if (diag.errors)
    return 1;
  auto &module = tree.nodes[tree.root];
  if (!module.children.empty()) {
    diag.error(tree.nodes[module.children.front()].span,
               "project files accept only #run blocks and #meta helpers");
    return 1;
  }
  return Project(diag, target, argv0, debug).build(plan, path, module.span);
}
} // namespace alloy
