#include "Cache.h"
#include "Frontend.h"
#include "Packages.h"
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FileUtilities.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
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

// Links the object of a host program like a build without a cache would.
static int linkProgram(const ProjectOptions &options, std::string object,
                       const std::vector<std::string> &inputs,
                       const std::vector<std::string> &cOptions,
                       std::string output) {
  auto clang = findTool("clang");
  if (!clang)
    return 2;
  auto args = compilerOptions(*clang, options.optimization, options.debug,
                              Target::Host);
  // C drivers see the header as #c_import did.
  if (std::ranges::any_of(inputs, [](auto &input) {
        return llvm::StringRef(input).ends_with(".c");
      }))
    args.insert(args.end(), cOptions.begin(), cOptions.end());
  args.push_back(std::move(object));
  args.insert(args.end(), inputs.begin(), inputs.end());
  args.insert(args.end(), {"-o", std::move(output)});
  return runTool(args);
}

static bool selectTarget(Text name, Target &target) {
  if (name == "thumbv7em-none-eabi")
    target = Target::CortexM4;
  else if (name == "thumbv8m.main-none-eabi")
    target = Target::CortexM33;
  else if (name == "thumbv8m.base-none-eabi")
    target = Target::CortexM23;
  else if (name == "thumbv7m-none-eabi")
    target = Target::CortexM3;
  else if (name == "thumbv6m-none-eabi")
    target = Target::CortexM0;
  else if (name == "riscv32-unknown-elf")
    target = Target::RV32IM;
  else {
    llvm::errs() << "unknown target: " << name << "\n";
    return false;
  }
  return true;
}

// Applies --cpu, --float-abi and --basepri, after the target or board is known.
static bool selectCore(Target &target, Text cpu, Text abi, Text basepri = {},
                       Text board = {}) {
  if (cpu.empty())
    target.cpu = defaultCpu(target.kind, board);
  else if (auto error = selectCpu(target, cpu); !error.empty()) {
    llvm::errs() << error << "\n";
    return false;
  }
  if (!basepri.empty()) {
    // A leading zero alone does not mean octal.
    llvm::StringRef digits = basepri;
    bool hex = digits.consume_front("0x") || digits.consume_front("0X");
    if (digits.getAsInteger(hex ? 16 : 10, target.basepri) || !target.basepri ||
        target.basepri > 255) {
      llvm::errs() << "expected --basepri=N, a priority value from 1 to 255\n";
      return false;
    }
    if (target != Target::CortexM3 && target != Target::CortexM4 &&
        target != Target::CortexM33) {
      llvm::errs()
          << "--basepri needs a core with BASEPRI: thumbv7m-none-eabi, "
             "thumbv7em-none-eabi, thumbv8m.main-none-eabi or a "
             "board\n";
      return false;
    }
  }
  if (abi.empty() || abi == "soft")
    return true;
  if (abi != "hard") {
    llvm::errs() << "expected --float-abi=soft or hard\n";
    return false;
  }
  if (target != Target::CortexM4 && target != Target::CortexM33) {
    llvm::errs() << "--float-abi=hard needs a core with an FPU: "
                    "thumbv7em-none-eabi, thumbv8m.main-none-eabi or a "
                    "board\n";
    return false;
  }
  llvm::SmallVector<llvm::StringRef> parts;
  llvm::StringRef(target.cpu).split(parts, '+');
  if (llvm::is_contained(parts, "nofp")) {
    llvm::errs() << "--float-abi=hard needs an FPU, which --cpu=" << target.cpu
                 << " leaves out\n";
    return false;
  }
  target.hardFloat = true;
  return true;
}

// -I DIRECTORY or -D NAME[=VALUE] for the headers of #c_import, as Clang takes
// them, at argv[i]. Moves i past the value. Folders become absolute, so they
// mean the same wherever the cache is used.
static bool headerOption(int argc, char **argv, int &i,
                         std::vector<std::string> &out) {
  Text option = argv[i];
  std::string value(option.substr(2));
  if (value.empty() && i + 1 < argc)
    value = argv[++i];
  if (value.empty() || (option.starts_with("-D") && value.front() == '=')) {
    llvm::errs() << "expected -I DIRECTORY or -D NAME[=VALUE]\n";
    return false;
  }
  if (option.starts_with("-I")) {
    std::error_code ec;
    auto folder = std::filesystem::absolute(value, ec);
    value = std::filesystem::weakly_canonical(folder, ec).string();
    if (ec)
      value = folder.lexically_normal().string();
  }
  out.push_back(std::string(option.substr(0, 2)) + value);
  return true;
}
static bool isHeaderOption(Text option) {
  return option.starts_with("-I") || option.starts_with("-D");
}

// `lint` and `doc` work on many files and share their options.
static int toolCommand(Text mode, int argc, char **argv) {
  Target target = Target::Host;
  std::map<Text, Severity> levels;
  bool strict = false, valid = true;
  std::string output;
  Text abi, cpu, basepri;
  std::vector<std::string> cOptions;
  int i = 2;
  for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
    Text option = argv[i];
    if (isHeaderOption(option)) {
      if (!headerOption(argc, argv, i, cOptions))
        return 2;
      continue;
    }
    auto eq = option.find('=');
    auto key = option.substr(0, eq);
    auto value = eq == Text::npos ? Text{} : option.substr(eq + 1);
    if (key == "--target" && target == Target::Host) {
      if (!selectTarget(value, target))
        return 2;
    } else if (key == "--float-abi" && abi.empty() && !value.empty())
      abi = value;
    else if (key == "--cpu" && cpu.empty() && !value.empty())
      cpu = value;
    else if (key == "--basepri" && basepri.empty() && !value.empty())
      basepri = value;
    else if (mode == "doc" && key == "--output" && output.empty() &&
             !value.empty())
      output = value;
    else if (mode == "lint" && option == "--warnings-as-errors")
      strict = true;
    else if (mode == "lint" &&
             (key == "--allow" || key == "--warn" || key == "--error")) {
      if (std::ranges::find(lintRules, value) == std::end(lintRules)) {
        llvm::errs() << "unknown lint rule '" << value << "', expected";
        for (auto rule : lintRules)
          llvm::errs() << " " << rule;
        llvm::errs() << "\n";
        return 2;
      }
      levels[value] = key == "--allow"  ? Severity::Allow
                      : key == "--warn" ? Severity::Warning
                                        : Severity::Error;
    } else
      valid = false;
  }
  std::vector<std::string> paths(argv + i, argv + argc);
  if (valid && !selectCore(target, cpu, abi, basepri))
    return 2;
  if (!valid || paths.empty()) {
    llvm::errs() << (mode == "lint"
                         ? "usage: alloyc lint [--target=TRIPLE] "
                           "[--cpu=CPU] [--float-abi=ABI] [--basepri=N] "
                           "[-I DIRECTORY] "
                           "[-D NAME[=VALUE]] [--warnings-as-errors] "
                           "[--allow=RULE] "
                           "[--warn=RULE] [--error=RULE] "
                           "{<file or directory>...|-}\n"
                         : "usage: alloyc doc [--target=TRIPLE] "
                           "[--cpu=CPU] [--float-abi=ABI] [--basepri=N] "
                           "[-I DIRECTORY] "
                           "[-D NAME[=VALUE]] [--output=DIRECTORY] "
                           "<file or directory>...\n");
    return 2;
  }
  if (mode == "doc")
    return documentFiles(paths, target, output.empty() ? "build/docs" : output,
                         cOptions);
  if (strict)
    for (auto rule : lintRules)
      if (levels.try_emplace(rule, Severity::Error).first->second ==
          Severity::Warning)
        levels[rule] = Severity::Error;
  return lintFiles(paths, target, levels, cOptions);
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
  if (mode == "cache") {
    Text command = argc > 2 ? argv[2] : "";
    if ((command != "clear" && command != "info") || argc > 4) {
      llvm::errs() << "usage: alloyc cache {info|clear} [directory]\n";
      return 2;
    }
    return Cache::manage(command, argc > 3 ? argv[3] : "build/alloy/.cache");
  }
  if (mode == "fmt") {
    bool check = argc > 2 && Text(argv[2]) == "--check";
    std::vector<std::string> paths(argv + std::min(argc, 2 + check),
                                   argv + argc);
    if (paths.empty() || std::ranges::any_of(paths, [](auto &path) {
          return path.size() > 1 && path.starts_with('-');
        })) {
      llvm::errs()
          << "usage: alloyc fmt [--check] {<file or directory>...|-}\n";
      return 2;
    }
    return formatFiles(paths, check);
  }
  if (mode == "lint" || mode == "doc")
    return toolCommand(mode, argc, argv);
  if (mode == "runtime") {
    Text abi, cpu;
    bool valid = argc >= 4 && argc <= 6;
    for (int i = 2; valid && i + 1 < argc; ++i) {
      Text option = argv[i];
      if (option.starts_with("--target=") && target == Target::Host) {
        if (!selectTarget(option.substr(9), target))
          return 2;
      } else if (option.starts_with("--float-abi=") && abi.empty())
        abi = option.substr(12);
      else if (option.starts_with("--cpu=") && cpu.empty())
        cpu = option.substr(6);
      else
        valid = false;
    }
    if (!valid || target == Target::Host) {
      llvm::errs() << "usage: alloyc runtime --target=TRIPLE "
                      "[--float-abi=ABI] <output.a>\n";
      return 2;
    }
    if (!selectCore(target, cpu, abi))
      return 2;
    return buildRuntime(target, argv[argc - 1]);
  }
  ProjectOptions options;
  Text depfile, report, cacheDir, abi, cpu, basepri;
  // For the headers of #c_import, as Clang takes them.
  std::vector<std::string> cOptions;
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
    bool compiles = mode == "object" || mode == "build";
    if (compiles && option.starts_with("--cache-dir=") && cacheDir.empty() &&
        option.size() > 12) {
      cacheDir = option.substr(12);
      ++first;
      continue;
    }
    if (mode == "project" && option == "--no-cache") {
      options.cache = false;
      ++first;
      continue;
    }
    if ((compiles || mode == "project") && option == "--explain-cache") {
      options.explainCache = true;
      ++first;
      continue;
    }
    if (option == "-g") {
      debug = true;
      ++first;
      continue;
    }
    bool imports = compiles || mode == "check" || mode == "test" ||
                   mode == "ir" || mode == "expand" || mode == "lsp";
    if (imports && isHeaderOption(option)) {
      if (!headerOption(argc, argv, first, cOptions))
        return 2;
      ++first;
      continue;
    }
    if ((mode == "project" || mode == "test") &&
        option.starts_with("--board=")) {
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
    if ((mode == "project" || mode == "test") &&
        option.starts_with("--probe=")) {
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
    if (option.starts_with("--float-abi=") && abi.empty() &&
        option.size() > 12) {
      abi = option.substr(12);
      ++first;
      continue;
    }
    if (option.starts_with("--cpu=") && cpu.empty() && option.size() > 6) {
      cpu = option.substr(6);
      ++first;
      continue;
    }
    if (option.starts_with("--basepri=") && basepri.empty() &&
        option.size() > 10) {
      basepri = option.substr(10);
      ++first;
      continue;
    }
    if (!option.starts_with("--target=") || target != Target::Host)
      break;
    if (!selectTarget(option.substr(9), target))
      return 2;
    ++first;
  }
  if (!options.board.empty()) {
    if (target != Target::Host) {
      llvm::errs() << "--board selects the target, omit --target\n";
      return 2;
    }
    target = Target::CortexM33;
  }
  if (!selectCore(target, cpu, abi, basepri, options.board))
    return 2;
  if (mode == "test" ? options.board.empty() && !options.probe.empty()
                     : (options.flash && options.board.empty()) ||
                           (!options.flash && !options.probe.empty())) {
    llvm::errs() << (mode == "test"
                         ? "--probe requires --board\n"
                         : "--flash requires --board and --probe requires "
                           "--flash\n");
    return 2;
  }
  bool onBoard = mode == "test" && !options.board.empty();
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
    return languageServer(target, cOptions);
  bool writes = mode == "build" || mode == "object";
  bool cross = target != Target::Host;
  bool valid = false;
  if (mode == "project")
    valid = argc == first || argc == first + 1;
  else if (writes)
    valid = mode == "object" ? argc == first + 2 : !cross && argc >= first + 2;
  else if (onBoard)
    valid = argc > first && !debug;
  else if (argc == first + 1)
    valid = mode == "ir" ||
            (!debug && (mode == "expand" || mode == "check" ||
                        (!cross && (mode == "test" || mode == "tokens" ||
                                    mode == "parse" || mode == "ast"))));
  if (!valid || (!options.optimization.empty() && !writes &&
                 mode != "project" && !onBoard)) {
    llvm::errs()
        << "usage: alloyc project [-g] [-OLEVEL] [--size] [--stack] "
           "[--no-cache] [--explain-cache] "
           "[budgets] [assumptions] "
           "[--target=TRIPLE | --board=frdm-mcxn947 "
           "[--flash [--probe=SERIAL]]] [build.alloy]\n"
           "       alloyc package [--locked] [directory]\n"
           "       alloyc cache {info|clear} [directory]\n"
           "       alloyc fmt [--check] {<file or directory>...|-}\n"
           "       alloyc lint [--target=TRIPLE] [headers] "
           "[--warnings-as-errors] "
           "[--{allow|warn|error}=RULE] {<file or directory>...|-}\n"
           "       alloyc doc [--target=TRIPLE] [headers] "
           "[--output=DIRECTORY] "
           "<file or directory>...\n"
           "       alloyc lsp [--target=TRIPLE] [headers]\n"
           "       alloyc size [budgets] <firmware.elf>\n"
           "       alloyc stack [--max-stack=N] [--max-tasks=N] [assumptions] "
           "[--json=PATH] <firmware.elf>\n"
           "       alloyc test [headers] <file.alloy|->\n"
           "       alloyc {parse|ast|tokens} <file.alloy|->\n"
           "       alloyc test --board=frdm-mcxn947 [--probe=SERIAL] "
           "[-OLEVEL] [headers] <file.alloy|-> [C, assembly, object, archive "
           "or header directory ...]\n"
           "       alloyc ir [-g] [--target=TRIPLE] [headers] <file.alloy|->\n"
           "       alloyc {check|expand} [--target=TRIPLE] [headers] "
           "<file.alloy|->\n"
           "       alloyc object [-g] [-OLEVEL] [--depfile=PATH] [cache] "
           "[--target=TRIPLE] [headers] <file.alloy|-> <output.o>\n"
           "       alloyc build [-g] [-OLEVEL] [--depfile=PATH] [cache] "
           "[headers] <file.alloy|-> <output> [driver.c|driver.o ...]\n"
           "       alloyc runtime --target=TRIPLE [--cpu=CPU] "
           "[--float-abi=ABI] "
           "<output.a>\n"
           "cache: --cache-dir=PATH --explain-cache\n"
           "headers: -I DIRECTORY -D NAME[=VALUE], for #c_import\n"
           "levels: 0, 1, 2, 3, s, z\n"
           "budgets: --max-image=N --max-flash=N --max-ram=N --max-stack=N "
           "--max-tasks=N (bytes)\n"
           "assumptions: --assume-stack=FUNCTION=BYTES "
           "--interrupt-nesting=N\n"
           "targets: thumbv6m-none-eabi, thumbv7m-none-eabi, "
           "thumbv7em-none-eabi, thumbv8m.base-none-eabi, "
           "thumbv8m.main-none-eabi, riscv32-unknown-elf\n"
           "--cpu=CPU and --float-abi=soft|hard go with any of these "
           "options. --cpu names the exact core, with extensions as in "
           "cortex-m33+nodsp, and hard uses its FPU\n"
           "--basepri=N lets interrupts with a priority value below N run "
           "during critical sections\n";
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
  std::vector<std::string> linkInputs;
  auto checkLinkInputs = [&] {
    for (int i = first + (writes ? 2 : 1); i < argc; ++i) {
      std::filesystem::path extra = argv[i];
      std::error_code ec;
      if (onBoard ? !isImageInput(argv[i])
                  : (extra.extension() != ".c" && extra.extension() != ".o") ||
                        !std::filesystem::is_regular_file(extra, ec) ||
                        llvm::sys::fs::equivalent(argv[i], output)) {
        llvm::errs() << (onBoard ? "invalid input for the board: "
                                 : "invalid C or object input: ")
                     << argv[i] << "\n";
        return false;
      }
      linkInputs.push_back(std::filesystem::absolute(extra).string());
    }
    return true;
  };
  auto checkDepfile = [&](const std::vector<std::string> &inputs) {
    for (auto &input : inputs)
      if (!deps.empty() && llvm::sys::fs::equivalent(input, deps)) {
        llvm::errs() << "dependency file would overwrite " << input << "\n";
        return false;
      }
    return true;
  };
  // With a cache, `build` compiles to an object and links it separately.
  std::unique_ptr<Cache> cache;
  std::optional<CompileCache> compile;
  llvm::SmallString<128> object;
  llvm::FileRemover removeObject;
  auto finish = [&](std::vector<std::string> inputs) {
    if (mode == "build") {
      if (int status = linkProgram(options, object.str().str(), linkInputs,
                                   cOptions, output))
        return status;
      inputs.insert(inputs.end(), linkInputs.begin(), linkInputs.end());
    }
    return deps.empty() ? 0 : writeDependencies(deps, output, inputs);
  };
  if (!cacheDir.empty())
    try {
      object = output;
      if (mode == "build") {
        if (auto ec =
                llvm::sys::fs::createTemporaryFile("alloy", "o", object)) {
          llvm::errs() << ec.message() << "\n";
          return 2;
        }
        removeObject.setFile(object);
      }
      cache =
          std::make_unique<Cache>(std::string(cacheDir), options.explainCache);
      Text name = path;
      auto full = std::filesystem::absolute(name).string();
      Facts facts{
          {"compiler", cache->tool(llvm::sys::fs::getMainExecutable(
                           argv[0], reinterpret_cast<void *>(&lex)))},
          {"clang", cache->tool("clang")},
          {"environment", Cache::environment()},
          {"target", std::string(targetName(target))},
          {"float ABI", hardFloat(target) ? "hard" : "soft"},
          {"cpu", target.cpu},
          {"basepri", std::to_string(target.basepri)},
          // An option can contain spaces, but no zero byte.
          {"C import options", llvm::join(cOptions, llvm::StringRef("\0", 1))},
          {"optimization", std::string(options.optimization)},
          {"debug information", debug ? "yes" : "no"},
          {"directory", debug || !std::filesystem::path(name).is_absolute()
                            ? std::filesystem::current_path().string()
                            : ""},
          {"source path", std::string(name)}};
      auto kind = std::string(mode) + " " + std::string(targetName(target));
      if (!target.cpu.empty())
        kind += " " + target.cpu;
      if (hardFloat(target))
        kind += "-hard";
      if (target.basepri)
        kind += "-basepri" + std::to_string(target.basepri);
      compile.emplace(*cache, cache->action(kind, full, std::move(facts)));
      if (name == "-") {
        compile->action.direct = "source is standard input";
      } else if (auto inputs =
                     cache->reuse(compile->action, object.str().str())) {
        if (!checkLinkInputs() || !checkDepfile(*inputs) ||
            !checkDepfile(linkInputs))
          return 2;
        return finish(std::move(*inputs));
      }
    } catch (const std::runtime_error &error) {
      llvm::errs() << "cache: " << error.what() << "\n";
      return 2;
    }
  auto file = llvm::MemoryBuffer::getFileOrSTDIN(path);
  if (!file) {
    llvm::errs() << path << ": " << file.getError().message() << "\n";
    return 2;
  }
  auto printed = llvm::errs().tell();
  llvm::SourceMgr source;
  Text input = (*file)->getBuffer();
  source.AddNewSourceBuffer(std::move(*file), {});
  Diagnostics diag{source};
  auto tokens = lex(input, diag);
  if (diag.errors)
    return 1;
  if (mode == "tokens") {
    constexpr const char *names[] = {"name",   "keyword", "int",
                                     "float",  "string",  "directive",
                                     "symbol", "comment", "end"};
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
      tree = loadImports(std::move(tree), path, target, diag, cOptions);
      if (diag.errors)
        return 1;
      if (mode == "project")
        return project(tree, diag, target, path, argv[0], options);
      tree.whole = mode == "test";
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
      analysis.probe = options.probe;
      analysis.object = mode == "object";
      if (diag.errors)
        return 1;
      if (!checkLinkInputs())
        return 2;
      if (mode == "check")
        return 0;
      if (!checkDepfile(tree.inputs) || !checkDepfile(linkInputs))
        return 2;
      if (compile) {
        analysis.cache = &*compile;
        int status = generate(tree, analysis, diag, mode, object.str().str());
        if (status)
          return status;
        auto &action = compile->action;
        if (action.direct.empty())
          action.direct = tree.untracked;
        // Warnings and #print output have to appear in every build.
        if (action.direct.empty() && llvm::errs().tell() != printed)
          action.direct = "the build prints messages";
        if (!compile->artifact.empty())
          cache->record(action, compile->artifact,
                        {tree.inputs, tree.consulted});
        if (!action.direct.empty())
          action.reason = action.reason == "first build"
                              ? action.direct
                              : action.reason + ", " + action.direct;
        cache->report(action,
                      (compile->unchangedCode
                           ? "part (" + action.reason + ", same generated code)"
                           : "miss (" + action.reason + ")"));
        return finish(tree.inputs);
      }
      analysis.linkInputs = linkInputs;
      analysis.cOptions = cOptions;
      for (auto &input : linkInputs)
        tree.addInput(input);
      int status = generate(tree, analysis, diag, mode, output);
      if (status || deps.empty())
        return status;
      return writeDependencies(deps, output, tree.inputs);
    }
  }
}
