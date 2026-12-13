#pragma once
#include "Frontend.h"
#include <filesystem>

namespace alloy {
using PackageImports =
    std::map<std::filesystem::path,
             std::map<std::string, std::filesystem::path, std::less<>>>;
enum class PackageMode { Import, Update, Locked };
// Throws std::runtime_error with a manifest or resolution diagnostic.
PackageImports resolvePackages(std::filesystem::path dir, PackageMode mode);
int package(Text directory, bool locked);
} // namespace alloy
