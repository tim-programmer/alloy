#include "Files.h"
#include <algorithm>
#include <filesystem>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>

namespace alloy {
namespace fs = std::filesystem;
bool collectFiles(const std::vector<std::string> &paths,
                  std::vector<std::string> &files) {
  std::set<fs::path> seen;
  auto add = [&](const fs::path &path) {
    std::error_code ec;
    if (seen.insert(fs::weakly_canonical(path, ec)).second)
      files.push_back(path.string());
  };
  for (auto &name : paths) {
    std::error_code ec;
    if (fs::is_regular_file(name, ec)) {
      add(name);
      continue;
    }
    if (!fs::is_directory(name, ec)) {
      llvm::errs() << name << ": no such file or directory\n";
      return false;
    }
    std::vector<fs::path> found;
    auto walk = fs::recursive_directory_iterator(name, ec);
    for (; !ec && walk != fs::recursive_directory_iterator();
         walk.increment(ec)) {
      auto &path = walk->path();
      auto leaf = path.filename().string();
      if (walk->is_symlink()) {
        walk.disable_recursion_pending();
        continue;
      }
      if (walk->is_directory()) {
        if (leaf.starts_with('.') || leaf == "build")
          walk.disable_recursion_pending();
      } else if (path.extension() == ".alloy" && walk->is_regular_file())
        found.push_back(path.lexically_normal());
    }
    if (ec) {
      llvm::errs() << name << ": " << ec.message() << "\n";
      return false;
    }
    std::ranges::sort(found);
    for (auto &path : found)
      add(path);
  }
  return true;
}
bool replaceFile(const std::string &path, const std::string &text) {
  std::error_code ec;
  auto real = fs::canonical(path, ec);
  auto mode = ec ? fs::perms::unknown : fs::status(real, ec).permissions();
  if (ec) {
    llvm::errs() << path << ": " << ec.message() << "\n";
    return false;
  }
  if (auto error =
          llvm::writeToOutput(real.string(), [&](llvm::raw_ostream &out) {
            out << text;
            return llvm::Error::success();
          })) {
    llvm::errs() << path << ": " << llvm::toString(std::move(error)) << "\n";
    return false;
  }
  fs::permissions(real, mode, ec);
  return true;
}
} // namespace alloy
