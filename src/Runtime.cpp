// The helpers that code for a microcontroller calls instead of instructions
// the core lacks, such as division on Cortex-M0+ or floating point without an
// FPU. They come from compiler-rt, see runtime/README.md.
#include "Frontend.h"
#include <llvm/Object/ArchiveWriter.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FileUtilities.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/Threading.h>
#include <thread>

namespace alloy {
using namespace llvm;

int buildRuntime(Target target, const std::string &output) {
  auto folder = sharedFolder("runtime/compiler-rt");
  auto clang = findTool("clang");
  if (folder.empty() || !clang) {
    errs() << (folder.empty() ? "cannot find runtime/compiler-rt"
                              : "cannot find clang")
           << "\n";
    return 2;
  }
  // Generic C for every target, and the Arm EABI wrappers for Cortex-M.
  std::vector<std::string> sources;
  std::error_code ec;
  bool arm = target != Target::RV32IM;
  for (auto dir : {std::string(folder), folder + "/arm"}) {
    if (!arm && dir != folder)
      continue;
    for (sys::fs::directory_iterator it(dir, ec), end; it != end && !ec;
         it.increment(ec)) {
      auto kind = sys::path::extension(it->path());
      if (kind == ".c" || kind == ".S")
        sources.push_back(it->path());
    }
  }
  if (ec || sources.empty()) {
    errs() << "cannot read " << folder << "\n";
    return 2;
  }
  std::ranges::sort(sources);
  SmallString<128> work;
  if (auto error = sys::fs::createUniqueDirectory("alloy-runtime", work)) {
    errs() << error.message() << "\n";
    return 2;
  }
  struct Remove {
    SmallString<128> &path;
    ~Remove() { (void)sys::fs::remove_directories(path); }
  } remove{work};
  // The helpers are always optimized, also in a debug build of the program.
  auto options = compilerOptions(*clang, "-O2", false, target);
  options.insert(options.end(), {"-fno-builtin", "-std=c11", "-w",
                                 "-fdata-sections", "-I" + folder});
  std::vector<std::string> objects;
  std::vector<sys::ProcessInfo> running;
  int status = 0;
  auto wait = [&](sys::ProcessInfo &process) {
    std::string message;
    auto done = sys::Wait(process, std::nullopt, &message);
    if (done.ReturnCode) {
      errs() << "runtime: " << (message.empty() ? "clang failed" : message)
             << "\n";
      status = 1;
    }
  };
  unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
  for (auto &source : sources) {
    // Files in arm/ and the generic ones never share a name.
    objects.push_back(std::string(work) + "/" +
                      sys::path::filename(source).str() + ".o");
    auto args = options;
    args.insert(args.end(), {"-c", source, "-o", objects.back()});
    std::vector<StringRef> refs(args.begin(), args.end());
    std::string message;
    bool failed = false;
    running.push_back(sys::ExecuteNoWait(*clang, refs, std::nullopt, {}, 0,
                                         &message, &failed));
    if (failed) {
      errs() << "runtime: " << message << "\n";
      status = 1;
      running.pop_back();
    }
    if (running.size() == jobs) {
      wait(running.front());
      running.erase(running.begin());
    }
  }
  for (auto &process : running)
    wait(process);
  if (status)
    return status;
  std::vector<NewArchiveMember> members;
  for (auto &object : objects) {
    if (auto error = removeStackNote(object)) {
      errs() << object << ": " << toString(std::move(error)) << "\n";
      return 2;
    }
    auto member = NewArchiveMember::getFile(object, true);
    if (!member) {
      errs() << toString(member.takeError()) << "\n";
      return 2;
    }
    // Without the temporary folder, so that every build is the same.
    member->MemberName = sys::path::filename(object);
    members.push_back(std::move(*member));
  }
  if (auto error =
          writeArchive(output, members, SymtabWritingMode::NormalSymtab,
                       object::Archive::K_GNU, true, false)) {
    errs() << output << ": " << toString(std::move(error)) << "\n";
    return 2;
  }
  return 0;
}
} // namespace alloy
