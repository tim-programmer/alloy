// Everything that starts another program to compile, link or test. The fuzz
// targets leave this file out, so they cannot run what they generate.
#include "Cache.h"
#include "Frontend.h"
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/ObjCopy/ConfigManager.h>
#include <llvm/ObjCopy/ObjCopy.h>
#include <llvm/Object/Binary.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FileUtilities.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SourceMgr.h>

namespace alloy {
using namespace llvm;
namespace {
int finishObject(Target target, Text output) {
  if (target == Target::Host)
    return 0;
  if (auto error = removeStackNote(output)) {
    errs() << output << ": " << toString(std::move(error)) << "\n";
    return 2;
  }
  return 0;
}
// Whether Clang optimizes first, and generates code from what tune() leaves.
bool tuned(const Analysis &a) {
  return cortexM(a.target) && a.optimization != "-O0" &&
         (!a.debug || !a.optimization.empty());
}
// Compiles the generated code at `path` to an object.
int compileObject(const Analysis &a, std::vector<std::string> args,
                  StringRef path, Text output, bool *quiet = nullptr) {
  SmallString<128> code;
  if (tuned(a) && !sys::fs::createTemporaryFile("alloy", "bc", code)) {
    FileRemover cleanup(code);
    auto first = args;
    first.insert(first.end(), {"-emit-llvm", "-c", path.str(), "-o",
                               std::string(StringRef(code))});
    if (auto status = runTool(first, quiet))
      return status;
    LLVMContext context;
    SMDiagnostic error;
    auto module = parseIRFile(code, error, context);
    std::error_code ec;
    // Another version of Clang may write what this one cannot read. The code
    // is right without this, too.
    if (module && tune(*module, a.target)) {
      raw_fd_ostream stream(code, ec);
      if (!ec)
        WriteBitcodeToFile(*module, stream);
      stream.close();
      if (ec || stream.has_error()) {
        errs() << "cannot write " << code << "\n";
        stream.clear_error();
        return 2;
      }
      args.insert(args.end(),
                  {"-Xclang", "-disable-llvm-passes", "-c",
                   std::string(StringRef(code)), "-o", std::string(output)});
      bool silent = true;
      auto status = runTool(args, quiet ? &silent : nullptr);
      if (quiet)
        *quiet &= silent;
      return status;
    }
  }
  args.insert(args.end(), {"-c", path.str(), "-o", std::string(output)});
  return runTool(args, quiet);
}
// The object depends only on the generated code, Clang and its options.
int compileCached(const Analysis &a, std::vector<std::string> args,
                  StringRef path, Text output) {
  auto &cache = a.cache->cache;
  auto code = MemoryBuffer::getFile(path);
  if (!code)
    return 2;
  Facts facts{
      {"clang", cache.tool("clang")},
      {"environment", Cache::environment()},
      {"code", (*code)->getBuffer().str()},
      // Another version of the compiler may have another tune().
      {"compiler", tuned(a)
                       ? cache.tool(sys::fs::getMainExecutable(
                             nullptr, reinterpret_cast<void *>(&compileObject)))
                       : ""},
      {"stack note", a.target == Target::Host ? "kept" : "removed"}};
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
  bool quiet = false;
  auto status = compileObject(a, std::move(args), path, output, &quiet);
  if (!status)
    status = finishObject(a.target, output);
  // Messages from Clang have to appear in every build.
  if (!status && quiet) {
    cache.store(key, std::string(output));
    a.cache->artifact = key;
  }
  return status;
}
} // namespace
int execute(Module &module, const Analysis &a, bool testing, Text output) {
  auto tool = findTool(testing ? "lli" : "clang");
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
    // Code for Windows is position-independent anyway, and Clang refuses the
    // option there.
#ifndef _WIN32
    if (a.target == Target::Host && a.object)
      args.push_back("-fPIC");
#endif
    if (a.cache)
      return compileCached(a, args, path, output);
    if (a.target != Target::Host) {
      if (auto status = compileObject(a, std::move(args), path, output))
        return status;
      return finishObject(a.target, output);
    }
    if (a.object)
      args.push_back("-c");
    args.push_back(path.str().str());
    // A test on a board is linked with them later.
    if (std::ranges::any_of(a.linkInputs, [](auto &input) {
          return StringRef(input).ends_with(".c");
        }))
      args.insert(args.end(), a.cOptions.begin(), a.cOptions.end());
    args.insert(args.end(), a.linkInputs.begin(), a.linkInputs.end());
    args.insert(args.end(), {"-o", std::string(output)});
    if (auto status = runTool(args))
      return status;
    return finishObject(a.target, output);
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
    args.insert(args.end(),
                {"-mcpu=" + std::string(targetCpu(target)),
                 hardFloat(target) ? "-mfloat-abi=hard" : "-mfloat-abi=soft"});
  return args;
}
ErrorOr<std::string> findTool(StringRef name) {
  // Installed next to this program, see cmake/Install.cmake.
  SmallString<128> own(sys::fs::getMainExecutable(
      nullptr, reinterpret_cast<void *>(&isImageInput)));
  sys::path::remove_filename(own);
  sys::path::append(own, "..", "lib", "alloy", "llvm");
  sys::path::append(own, "bin");
  std::vector<StringRef> folders{own};
#ifdef ALLOY_TOOLS
  folders.push_back(ALLOY_TOOLS);
#endif
  if (auto path = sys::findProgramByName(name, folders))
    return path;
  return sys::findProgramByName(name);
}
std::string sharedFolder(StringRef name) {
  // Installed beside this program, or else the source of this build.
  SmallString<128> own(sys::fs::getMainExecutable(
      nullptr, reinterpret_cast<void *>(&isImageInput)));
  sys::path::remove_filename(own);
  sys::path::append(own, "..", "share", "alloy", name);
  std::vector<std::string> folders{std::string(own)};
#ifdef ALLOY_SOURCE
  SmallString<128> source(ALLOY_SOURCE);
  sys::path::append(source, name);
  folders.push_back(std::string(source));
#endif
  for (auto &folder : folders)
    if (sys::fs::is_directory(folder))
      return folder;
  return {};
}
bool isImageInput(const std::string &path) {
  auto kind = sys::path::extension(path);
  return sys::fs::is_directory(path) ||
         (sys::fs::is_regular_file(path) &&
          (kind == ".c" || kind == ".S" || kind == ".s" || kind == ".o" ||
           kind == ".a"));
}
std::vector<std::string> inputCommand(const std::string &source,
                                      const std::vector<std::string> &inputs,
                                      Text optimization, bool debug,
                                      Target target) {
  auto kind = sys::path::extension(source);
  std::vector<std::string> args;
  if (kind == ".c") {
    args = compilerOptions("clang", optimization, debug, target);
    args.push_back("-fdata-sections");
  } else if (kind == ".S" || kind == ".s") {
    args = {"clang", "--target=" + std::string(targetName(target))};
    if (debug)
      args.push_back("-g");
    if (target == Target::RV32IM)
      args.insert(args.end(), {"-march=rv32im", "-mabi=ilp32"});
    else
      args.insert(args.end(), {"-mcpu=" + std::string(targetCpu(target)),
                               hardFloat(target) ? "-mfloat-abi=hard"
                                                 : "-mfloat-abi=soft"});
  } else
    return {};
  if (kind != ".s")
    for (auto &input : inputs)
      if (sys::fs::is_directory(input))
        args.push_back("-I" + input);
  args.insert(args.end(), {"-c", source, "-o"});
  return args;
}
Error removeStackNote(StringRef path) {
  auto buffer = MemoryBuffer::getFile(path);
  if (!buffer)
    return errorCodeToError(buffer.getError());
  auto binary = object::createBinary(**buffer);
  if (!binary)
    return binary.takeError();
  objcopy::ConfigManager config;
  config.Common.InputFilename = path;
  config.Common.OutputFilename = path;
  auto note = objcopy::NameOrPattern::create(".note.GNU-stack",
                                             objcopy::MatchStyle::Literal,
                                             [](Error error) { return error; });
  if (!note)
    return note.takeError();
  if (auto error = config.Common.ToRemove.addMatcher(std::move(*note)))
    return error;
  SmallString<0> data;
  raw_svector_ostream stream(data);
  if (auto error = objcopy::executeObjcopyOnBinary(config, **binary, stream))
    return error;
  // The input is still mapped while the result is written.
  buffer->reset();
  std::error_code ec;
  raw_fd_ostream out(path, ec);
  if (ec)
    return errorCodeToError(ec);
  out << data;
  out.close();
  if (out.has_error())
    return errorCodeToError(out.error());
  return Error::success();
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
