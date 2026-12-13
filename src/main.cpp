#include "Frontend.h"
#include <filesystem>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>

using namespace alloy;

int main(int argc, char **argv) {
  Text mode = argc > 1 ? argv[1] : "";
  Target target = Target::Host;
  int first = 2;
  bool debug = false;
  while (first < argc) {
    Text option = argv[first];
    if (option == "-g") {
      debug = true;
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
  if (!valid) {
    llvm::errs()
        << "usage: alloyc project [-g] [--target=TRIPLE] [build.alloy]\n"
           "       alloyc {test|parse|ast|tokens} <file.alloy|->\n"
           "       alloyc ir [-g] [--target=TRIPLE] <file.alloy|->\n"
           "       alloyc {check|expand} [--target=TRIPLE] <file.alloy|->\n"
           "       alloyc object [-g] --target=TRIPLE <file.alloy|-> "
           "<output.o>\n"
           "       alloyc build [-g] <file.alloy|-> <output> "
           "[driver.c|driver.o "
           "...]\n"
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
        return project(tree, diag, target, path, argv[0], debug);
      tree = expand(std::move(tree), diag, target);
      if (diag.errors)
        return 1;
      if (mode == "expand") {
        tree.dump();
        return 0;
      }
      auto analysis = check(tree, diag, target);
      analysis.debug = debug;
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
      }
      if (mode != "check")
        return generate(tree, analysis, diag, mode, output);
    }
  }
}
