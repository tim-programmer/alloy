#pragma once
#include "Frontend.h"
#include <filesystem>

namespace alloy {
// Named facts that an artifact depends on, such as flags and tool versions.
using Facts = std::vector<std::pair<std::string, std::string>>;

// Artifacts are stored under a hash of what determined them. An index per
// action remembers which facts and files led to which artifact, so that a
// repeated build can skip the work and a miss can be explained.
class Cache {
  std::filesystem::path root;
  bool explain;
  std::filesystem::file_time_type began;
  std::map<std::string, std::string> tools;

  std::optional<std::string> load(const std::filesystem::path &file,
                                  bool *executable = nullptr);
  bool save(const std::filesystem::path &file, llvm::StringRef payload,
            bool executable = false);

public:
  struct Action {
    std::string kind, label, id;
    Facts facts;
    std::string reason = "first build";
    // Why the index cannot be used, although the artifact might be.
    std::string direct = {};
  };
  struct Files {
    // Files that were read, and paths whose absence or target mattered.
    std::vector<std::string> read, consulted;
  };

  // Creates the directory. Throws std::runtime_error if it holds other files.
  Cache(std::filesystem::path root, bool explain);
  static std::string hash(llvm::StringRef bytes);
  static std::string hash(const Facts &facts);
  static std::optional<std::string> hashFile(const std::string &path);
  // Content hash of an executable found on PATH and the libraries it loads.
  std::string tool(const std::string &name);
  // Variables that change what Clang and LLD read.
  static std::string environment();

  Action action(std::string kind, std::string label, Facts facts);
  // Copies an artifact to the output and returns the files read to make it.
  std::optional<std::vector<std::string>> reuse(Action &action,
                                                const std::string &output);
  bool fetch(const std::string &key, const std::string &output);
  void store(const std::string &key, const std::string &path);
  void record(Action &action, const std::string &key, const Files &files);
  void report(const Action &action, llvm::StringRef result) const;
  void prune();
  static int manage(Text command, const std::string &path);
};
// Finds paths that could change what a C or assembly file includes. Returns
// false if this cannot be told from the text.
// `folders` are the directories given with -I.
bool includeProbes(const std::string &file, std::vector<std::string> &paths,
                   const std::vector<std::string> &folders = {});

// The part of a compilation shared between the driver and the backend.
struct CompileCache {
  Cache &cache;
  Cache::Action action;
  std::string artifact = {};
  bool unchangedCode = false;
};
} // namespace alloy
