// Everything that starts another program to compile, link or test. The fuzz
// targets leave this file out, so they cannot run what they generate.
#include "Cache.h"
#include "Frontend.h"
#include <llvm/IR/Module.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FileUtilities.h>
#include <llvm/Support/Program.h>

namespace alloy {
using namespace llvm;
namespace {
// The object depends only on the generated code, Clang and its options.
int compileCached(const Analysis &a, std::vector<std::string> args,
                  StringRef path, Text output) {
  auto &cache = a.cache->cache;
  auto code = MemoryBuffer::getFile(path);
  if (!code)
    return 2;
  Facts facts{{"clang", cache.tool("clang")},
              {"environment", Cache::environment()},
              {"code", (*code)->getBuffer().str()}};
  for (size_t i = 1; i < args.size(); ++i)
    facts.emplace_back("option", args[i]);
  auto key = Cache::hash(facts);
  try {
    if (cache.fetch(key, std::string(output))) {
      a.cache->unchangedCode = true;
      a.cache->artifact = key;
      return 0;
    }
  } catch (const std::runtime_error &error) {
    errs() << error.what() << "\n";
    return 2;
  }
  args.insert(args.end(), {"-c", path.str(), "-o", std::string(output)});
  bool quiet = false;
  auto status = runTool(args, &quiet);
  // Messages from Clang have to appear in every build.
  if (!status && quiet) {
    cache.store(key, std::string(output));
    a.cache->artifact = key;
  }
  return status;
}
} // namespace
int execute(Module &module, const Analysis &a, bool testing, Text output) {
  auto tool = sys::findProgramByName(testing ? "lli" : "clang");
  if (!tool) {
    errs() << "cannot find " << (testing ? "lli" : "clang") << " on PATH\n";
    return 2;
  }
  SmallString<128> path;
  int fd;
  if (auto ec = sys::fs::createTemporaryFile("alloy", "ll", fd, path)) {
    errs() << ec.message() << "\n";
    return 2;
  }
  FileRemover cleanup(path);
  raw_fd_ostream stream(fd, true);
  module.print(stream, nullptr);
  stream.close();
  if (stream.has_error()) {
    errs() << stream.error().message() << "\n";
    stream.clear_error();
    return 2;
  }
  if (!testing) {
    auto args = compilerOptions(*tool, a.optimization, a.debug, a.target);
    if (a.cache)
      return compileCached(a, args, path, output);
    if (a.target != Target::Host)
      args.push_back("-c");
    args.push_back(path.str().str());
    args.insert(args.end(), a.linkInputs.begin(), a.linkInputs.end());
    args.insert(args.end(), {"-o", std::string(output)});
    return runTool(args);
  }
  std::string error;
  int status = sys::ExecuteAndWait(*tool, {*tool, path}, std::nullopt, {}, 10,
                                   0, &error);
  if (status == 0)
    return 0;
  if (status != 1)
    errs() << "test execution failed (status " << status << ") " << error
           << "\n";
  return 1;
}

std::vector<std::string> compilerOptions(std::string clang, Text optimization,
                                         bool debug, Target target) {
  std::vector<std::string> args{std::move(clang), "-Wno-override-module"};
  if (debug)
    args.push_back("-g");
  if (!optimization.empty())
    args.emplace_back(optimization);
  else if (target != Target::Host)
    args.push_back(debug ? "-O0" : "-O2");
  if (target != Target::Host)
    args.insert(args.end(), {"-ffreestanding", "-ffunction-sections",
                             "-fstack-size-section",
                             "--target=" + std::string(targetName(target))});
  if (target == Target::RV32IM)
    args.insert(args.end(), {"-march=rv32im", "-mabi=ilp32"});
  else if (target != Target::Host)
    args.insert(args.end(), {target == Target::CortexM33 ? "-mcpu=cortex-m33"
                                                         : "-mcpu=cortex-m4",
                             "-mfloat-abi=soft"});
  return args;
}
int runTool(const std::vector<std::string> &command, bool *quiet) {
  std::vector<StringRef> args(command.begin(), command.end());
  SmallString<128> log;
  if (!quiet || sys::fs::createTemporaryFile("alloy", "log", log))
    return sys::ExecuteAndWait(command.front(), args) == 0 ? 0 : 1;
  FileRemover cleanup(log);
  // Keep the colours that Clang would use without the detour.
  if (errs().is_displayed() && errs().has_colors())
    args.push_back("-fcolor-diagnostics");
  std::optional<StringRef> redirects[] = {std::nullopt, std::nullopt,
                                          StringRef(log)};
  auto status =
      sys::ExecuteAndWait(command.front(), args, std::nullopt, redirects);
  if (auto text = MemoryBuffer::getFile(log)) {
    *quiet = (*text)->getBuffer().empty();
    errs() << (*text)->getBuffer();
  }
  return status == 0 ? 0 : 1;
}
} // namespace alloy
