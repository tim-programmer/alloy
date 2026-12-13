#include "Frontend.h"
#include "Packages.h"
#include <charconv>
#include <filesystem>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>

using namespace alloy;

// A Make rule, also understood by Ninja. Written only after a success.
static int writeDependencies(llvm::StringRef path, Text output,
                             const std::vector<std::string> &inputs) {
  std::error_code ec;
  llvm::raw_fd_ostream out(path, ec);
  auto write = [&](Text name) {
    for (char c : name) {
      if (c == ' ' || c == '#')
        out << '\\';
      if (c == '$')
        out << '$';
      out << c;
    }
  };
  if (!ec) {
    write(output);
    out << ":";
    for (auto &input : inputs) {
      out << " \\\n  ";
      write(input);
    }
    out << "\n";
    out.close();
    ec = out.error();
  }
  if (!ec)
    return 0;
  llvm::errs() << path << ": " << ec.message() << "\n";
  out.clear_error();
  return 2;
}

int main(int argc, char **argv) {
  Text mode = argc > 1 ? argv[1] : "";
  Target target = Target::Host;
  int first = 2;
  if (mode == "package") {
    bool locked = first < argc && Text(argv[first]) == "--locked";
    if (locked)
      ++first;
    if (argc > first + 1 ||
        (first < argc && Text(argv[first]).starts_with("-"))) {
      llvm::errs() << "usage: alloyc package [--locked] [directory]\n";
      return 2;
    }
    return package(first < argc ? argv[first] : ".", locked);
  }
  ProjectOptions options;
  Text depfile, report;
  auto &debug = options.debug;
  while (first < argc) {
    Text option = argv[first];
    if (option.starts_with("-O")) {
      if (!options.optimization.empty() || option.size() != 3 ||
          Text("0123sz").find(option.back()) == Text::npos) {
        llvm::errs() << "expected one of -O0 -O1 -O2 -O3 -Os -Oz\n";
        return 2;
      }
      options.optimization = option;
      ++first;
      continue;
    }
    if (mode == "project" && option == "--size") {
      options.size = true;
      ++first;
      continue;
    }
    bool stack = mode == "project" || mode == "stack";
    if (mode == "project" && option == "--stack") {
      options.stack = true;
      ++first;
      continue;
    }
    if (mode == "stack" && option.starts_with("--json=") && report.empty() &&
        option.size() > 7) {
      report = option.substr(7);
      ++first;
      continue;
    }
    if (stack && (option.starts_with("--assume-stack=") ||
                  option.starts_with("--interrupt-nesting="))) {
      auto eq = option.rfind('=');
      uint64_t value;
      auto result = std::from_chars(option.data() + eq + 1,
                                    option.data() + option.size(), value);
      bool valid = result.ec == std::errc{} &&
                   result.ptr == option.data() + option.size();
      auto &assume = options.stackOptions;
      if (option.starts_with("--interrupt-nesting=")) {
        valid = valid && !assume.nesting;
        assume.nesting = value;
      } else
        valid = valid && eq > 15 &&
                assume.assumed
                    .try_emplace(std::string(option.substr(15, eq - 15)), value)
                    .second;
      if (!valid) {
        llvm::errs() << "expected --assume-stack=FUNCTION=BYTES once per "
                        "function, or a single --interrupt-nesting=N\n";
        return 2;
      }
      options.stack = true;
      ++first;
      continue;
    }
    if ((stack || mode == "size") && option.starts_with("--max-")) {
      auto eq = option.find('=');
      auto key = option.substr(0, eq);
      auto &budget = options.budget;
      auto limit = key == "--max-image"            ? &budget.image
                   : key == "--max-ram"            ? &budget.ram
                   : key == "--max-flash"          ? &budget.flash
                   : stack && key == "--max-stack" ? &budget.stack
                   : stack && key == "--max-tasks" ? &budget.tasks
                                                   : nullptr;
      uint64_t bytes;
      auto result =
          std::from_chars(option.data() + (eq == Text::npos ? 0 : eq + 1),
                          option.data() + option.size(), bytes);
      if (!limit || *limit || result.ec != std::errc{} ||
          result.ptr != option.data() + option.size()) {
        llvm::errs()
            << "expected a single decimal byte limit per memory budget\n";
        return 2;
      }
      *limit = bytes;
      ++first;
      continue;
    }
    if ((mode == "object" || mode == "build") &&
        option.starts_with("--depfile=")) {
      if (!depfile.empty() || option.size() == 10) {
        llvm::errs() << "expected a single --depfile=PATH\n";
        return 2;
      }
      depfile = option.substr(10);
      ++first;
      continue;
    }
    if (option == "-g") {
      debug = true;
      ++first;
      continue;
    }
    if (mode == "project" && option.starts_with("--board=")) {
      if (!options.board.empty() || option != "--board=frdm-mcxn947") {
        llvm::errs() << "expected a single --board=frdm-mcxn947\n";
        return 2;
      }
      options.board = option.substr(8);
      ++first;
      continue;
    }
    if (mode == "project" && option == "--flash") {
      options.flash = true;
      ++first;
      continue;
    }
    if (mode == "project" && option.starts_with("--probe=")) {
      auto serial = option.substr(8);
      if (!options.probe.empty() || serial.empty() ||
          serial.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQ"
                                   "RSTUVWXYZ0123456789-_") != Text::npos ||
          serial.front() == '-') {
        llvm::errs() << "expected one probe serial number\n";
        return 2;
      }
      options.probe = serial;
      ++first;
      continue;
    }
    if (!option.starts_with("--target=") || target != Target::Host)
      break;
    Text name = option.substr(9);
    if (name == "thumbv7em-none-eabi")
      target = Target::CortexM4;
    else if (name == "thumbv8m.main-none-eabi")
      target = Target::CortexM33;
    else if (name == "riscv32-unknown-elf")
      target = Target::RV32IM;
    else {
      llvm::errs() << "unknown target: " << name << "\n";
      return 2;
    }
    ++first;
  }
  if (!options.board.empty()) {
    if (target != Target::Host) {
      llvm::errs() << "--board selects the target, omit --target\n";
      return 2;
    }
    target = Target::CortexM33;
  }
  if ((options.flash && options.board.empty()) ||
      (!options.flash && !options.probe.empty())) {
    llvm::errs() << "--flash requires --board and --probe requires --flash\n";
    return 2;
  }
  if (mode == "size" && first + 1 == argc && !debug &&
      options.optimization.empty() && target == Target::Host)
    return reportSize(argv[first], argv[first], options.budget) ? 0 : 1;
  if (mode == "stack" && first + 1 == argc && !debug &&
      options.optimization.empty() && target == Target::Host) {
    if (options.budget.enabled()) {
      llvm::errs() << "use alloyc size for image, flash and ram budgets\n";
      return 2;
    }
    options.stackOptions.functions = true;
    if (!report.empty() && llvm::sys::fs::equivalent(argv[first], report)) {
      llvm::errs() << "report must differ from the firmware\n";
      return 2;
    }
    return reportStack(argv[first], argv[first], options.budget,
                       options.stackOptions, std::string(report))
               ? 0
               : 1;
  }
  if (mode == "lsp" && argc == first && !debug && options.optimization.empty())
    return languageServer(target);
  bool writes = mode == "build" || mode == "object";
  bool cross = target != Target::Host;
  bool valid = false;
  if (mode == "project")
    valid = argc == first || argc == first + 1;
  else if (writes)
    valid = mode == "object" ? cross && argc == first + 2
                             : !cross && argc >= first + 2;
  else if (argc == first + 1)
    valid = mode == "ir" ||
            (!debug && (mode == "expand" || mode == "check" ||
                        (!cross && (mode == "test" || mode == "tokens" ||
                                    mode == "parse" || mode == "ast"))));
  if (!valid ||
      (!options.optimization.empty() && !writes && mode != "project")) {
    llvm::errs()
        << "usage: alloyc project [-g] [-OLEVEL] [--size] [--stack] "
           "[budgets] [assumptions] "
           "[--target=TRIPLE | --board=frdm-mcxn947 "
           "[--flash [--probe=SERIAL]]] [build.alloy]\n"
           "       alloyc package [--locked] [directory]\n"
           "       alloyc lsp [--target=TRIPLE]\n"
           "       alloyc size [budgets] <firmware.elf>\n"
           "       alloyc stack [--max-stack=N] [--max-tasks=N] [assumptions] "
           "[--json=PATH] <firmware.elf>\n"
           "       alloyc {test|parse|ast|tokens} <file.alloy|->\n"
           "       alloyc ir [-g] [--target=TRIPLE] <file.alloy|->\n"
           "       alloyc {check|expand} [--target=TRIPLE] <file.alloy|->\n"
           "       alloyc object [-g] [-OLEVEL] [--depfile=PATH] "
           "--target=TRIPLE <file.alloy|-> <output.o>\n"
           "       alloyc build [-g] [-OLEVEL] [--depfile=PATH] "
           "<file.alloy|-> <output> [driver.c|driver.o ...]\n"
           "levels: 0, 1, 2, 3, s, z\n"
           "budgets: --max-image=N --max-flash=N --max-ram=N --max-stack=N "
           "--max-tasks=N (bytes)\n"
           "assumptions: --assume-stack=FUNCTION=BYTES "
           "--interrupt-nesting=N\n"
           "targets: thumbv7em-none-eabi, thumbv8m.main-none-eabi, "
           "riscv32-unknown-elf\n";
    return mode == "--help" && argc == 2 ? 0 : 2;
  }
  auto path = first == argc ? "build.alloy" : argv[first];
  auto output = writes ? argv[first + 1] : "";
  if (writes && llvm::sys::fs::equivalent(path, output)) {
    llvm::errs() << "output must differ from the input file\n";
    return 2;
  }
  std::string deps(depfile);
  if (!deps.empty() &&
      (deps == output || llvm::sys::fs::equivalent(path, deps) ||
       llvm::sys::fs::equivalent(output, deps))) {
    llvm::errs() << "dependency file must differ from the input and output\n";
    return 2;
  }
  auto file = llvm::MemoryBuffer::getFileOrSTDIN(path);
  if (!file) {
    llvm::errs() << path << ": " << file.getError().message() << "\n";
    return 2;
  }
  llvm::SourceMgr source;
  Text input = (*file)->getBuffer();
  source.AddNewSourceBuffer(std::move(*file), {});
  Diagnostics diag{source};
  auto tokens = lex(input, diag);
  if (diag.errors)
    return 1;
  if (mode == "tokens") {
    constexpr const char *names[] = {"name",   "keyword",   "int",    "float",
                                     "string", "directive", "symbol", "end"};
    for (auto t : tokens)
      llvm::outs() << (t.text.data() - input.data()) << " "
                   << names[static_cast<int>(t.kind)] << " " << t.text << "\n";
  } else {
    auto tree = parse(tokens, diag);
    if (diag.errors)
      return 1;
    if (mode == "ast")
      tree.dump();
    if (mode != "ast" && mode != "parse") {
      tree = loadImports(std::move(tree), path, target, diag);
      if (diag.errors)
        return 1;
      if (mode == "project")
        return project(tree, diag, target, path, argv[0], options);
      tree = expand(std::move(tree), diag, target);
      if (diag.errors)
        return 1;
      if (mode == "expand") {
        tree.dump();
        return 0;
      }
      auto analysis = check(tree, diag, target);
      analysis.debug = debug;
      analysis.optimization = options.optimization;
      if (diag.errors)
        return 1;
      for (int i = first + 2; i < argc; ++i) {
        std::filesystem::path extra = argv[i];
        std::error_code ec;
        if ((extra.extension() != ".c" && extra.extension() != ".o") ||
            !std::filesystem::is_regular_file(extra, ec) ||
            llvm::sys::fs::equivalent(argv[i], output)) {
          llvm::errs() << "invalid C or object input: " << argv[i] << "\n";
          return 2;
        }
        analysis.linkInputs.push_back(
            std::filesystem::absolute(extra).string());
        tree.addInput(analysis.linkInputs.back());
      }
      if (mode == "check")
        return 0;
      for (auto &input : tree.inputs)
        if (!deps.empty() && llvm::sys::fs::equivalent(input, deps)) {
          llvm::errs() << "dependency file would overwrite " << input << "\n";
          return 2;
        }
      int status = generate(tree, analysis, diag, mode, output);
      if (status || deps.empty())
        return status;
      return writeDependencies(deps, output, tree.inputs);
    }
  }
}
