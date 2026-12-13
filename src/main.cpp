#include "Frontend.h"
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>

using namespace alloy;

int main(int argc, char **argv) {
  Text mode = argc > 1 ? argv[1] : "";
  if ((mode == "build" ? argc != 4 : argc != 3) ||
      (mode != "test" && mode != "ir" && mode != "build" && mode != "check" &&
       mode != "parse" && mode != "ast" && mode != "tokens")) {
    llvm::errs()
        << "usage: alloyc {test|ir|check|parse|ast|tokens} <file.alloy|->\n    "
           "   alloyc build <file.alloy|-> <output>\n";
    return mode == "--help" && argc == 2 ? 0 : 2;
  }
  if (mode == "build" && llvm::sys::fs::equivalent(argv[2], argv[3])) {
    llvm::errs() << "output must differ from the input file\n";
    return 2;
  }
  auto file = llvm::MemoryBuffer::getFileOrSTDIN(argv[2]);
  if (!file) {
    llvm::errs() << argv[2] << ": " << file.getError().message() << "\n";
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
      auto analysis = check(tree, diag);
      if (diag.errors)
        return 1;
      if (mode != "check")
        return generate(tree, analysis, diag, mode,
                        mode == "build" ? argv[3] : "");
    }
  }
}
