#pragma once
#include "Frontend.h"

namespace alloy {
// Expands directories to the .alloy files below them, in a stable order. Skips
// hidden directories, `build` directories and symbolic links. Files given by
// name are always included. Returns false after reporting a missing path.
bool collectFiles(const std::vector<std::string> &paths,
                  std::vector<std::string> &files);
// Replaces the target of a symbolic link and keeps the permissions.
bool replaceFile(const std::string &path, const std::string &text);
} // namespace alloy
