#include "Packages.h"
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SHA256.h>
#include <set>

namespace alloy {
namespace {
namespace fs = std::filesystem;
using namespace llvm;

std::string read(const fs::path &file) {
  if (!fs::is_regular_file(file))
    throw std::runtime_error("missing " + file.string());
  auto buffer = MemoryBuffer::getFile(file.string());
  if (!buffer)
    throw std::runtime_error(file.string() + ": " +
                             buffer.getError().message());
  return (*buffer)->getBuffer().str();
}
bool version(StringRef v) {
  for (int i = 0; i < 3; ++i) {
    auto [part, rest] = v.split('.');
    if (part.empty() || (part.size() > 1 && part.front() == '0') ||
        part.find_first_not_of("0123456789") != StringRef::npos ||
        (i == 2 && part.size() != v.size()))
      return false;
    v = rest;
  }
  return true;
}
struct Package {
  std::string name, release, hash;
  fs::path entry;
};
struct Graph {
  PackageImports imports;
  std::map<fs::path, Package> packages;
  std::map<std::string, fs::path> names;
  std::set<fs::path> active;
  std::vector<std::string> paths;
  const Package &visit(const fs::path &dir) {
    auto file = dir / "alloy.json";
    auto fail = [&](std::string message) -> void {
      throw std::runtime_error(file.string() + ": " + message);
    };
    if (active.contains(dir))
      fail("cyclic package dependency");
    if (packages.contains(dir))
      return packages.at(dir);
    if (active.size() >= 64 || packages.size() >= 1024)
      fail("package graph limit exceeded");
    active.insert(dir);
    auto bytes = read(file);
    auto parsed = json::parse(bytes);
    if (!parsed)
      fail(toString(parsed.takeError()));
    auto obj = parsed->getAsObject();
    if (!obj)
      fail("expected package object");
    auto field = [&](const json::Object &object, StringRef key) {
      auto value = object.getString(key);
      if (!value || value->empty() || value->contains('\0'))
        fail("expected nonempty string for " + key.str());
      return value->str();
    };
    auto &pkg = packages[dir];
    pkg.name = field(*obj, "name");
    pkg.release = field(*obj, "version");
    if (!isIdentifier(pkg.name) || !version(pkg.release))
      fail("expected an Alloy identifier and exact major.minor.patch version");
    if (!names.emplace(pkg.name, dir).second)
      fail("conflicting sources for package " + pkg.name);
    auto entry = fs::path(field(*obj, "entry"));
    if (entry.is_absolute() || entry.extension() != ".alloy" ||
        !fs::is_regular_file(dir / entry))
      fail("expected a relative .alloy entry file");
    pkg.entry = fs::canonical(dir / entry);
    paths.insert(paths.end(), {file.string(), (dir / entry).string()});
    if (*pkg.entry.lexically_relative(dir).begin() == "..")
      fail("entry escapes its package");
    SHA256 sha;
    sha.update(StringRef(bytes));
    pkg.hash = toHex(sha.final(), true);
    auto &edges = imports[dir];
    if (obj->get("dependencies")) {
      auto deps = obj->getObject("dependencies");
      if (!deps)
        fail("expected dependencies object");
      for (auto &[name, value] : *deps) {
        auto spec = value.getAsObject();
        if (!spec)
          fail("expected dependency object");
        fs::path path = field(*spec, "path");
        auto required = field(*spec, "version");
        if (path.is_absolute() || !version(required))
          fail("dependency needs a relative path and exact major.minor.patch "
               "version");
        if (!fs::is_directory(dir / path))
          fail("missing dependency " + name.str());
        paths.push_back((dir / path).string());
        const auto &child = visit(fs::canonical(dir / path));
        if (child.name != name.str())
          fail("dependency name mismatch for " + name.str());
        if (child.release != required)
          fail("version mismatch for " + name.str() + ": expected " + required +
               ", found " + child.release);
        edges.emplace(child.name, child.entry);
      }
    }
    active.erase(dir);
    return pkg;
  }
  std::string lock(const fs::path &root) {
    json::Array nodes;
    for (auto &[name, dir] : names) {
      auto &pkg = packages.at(dir);
      nodes.push_back(
          json::Object{{"name", name},
                       {"version", pkg.release},
                       {"path", dir.lexically_relative(root).generic_string()},
                       {"manifest_sha256", pkg.hash}});
    }
    std::string text;
    raw_string_ostream out(text);
    out << formatv("{0:2}", json::Value(json::Object{
                                {"format", 1}, {"packages", std::move(nodes)}}))
        << "\n";
    return text;
  }
};
} // namespace

PackageImports resolvePackages(fs::path dir, PackageMode mode,
                               std::vector<std::string> *consulted) {
  dir = fs::canonical(dir);
  std::vector<std::string> paths;
  if (mode == PackageMode::Import) {
    while (!fs::exists(dir / "alloy.json")) {
      paths.push_back((dir / "alloy.json").string());
      if (!dir.has_relative_path())
        throw std::runtime_error(
            "package import requires an alloy.json manifest");
      dir = dir.parent_path();
    }
  }
  Graph graph;
  graph.visit(dir);
  auto lock = dir / "alloy.lock";
  if (consulted) {
    paths.push_back(lock.string());
    paths.insert(paths.end(), graph.paths.begin(), graph.paths.end());
    *consulted = std::move(paths);
  }
  if (fs::is_symlink(lock))
    throw std::runtime_error("alloy.lock must not be a symlink");
  auto bytes = graph.lock(dir);
  if (mode == PackageMode::Update) {
    if (auto error = writeToOutput(lock.string(), [&](raw_ostream &out) {
          out << bytes;
          return Error::success();
        }))
      throw std::runtime_error(toString(std::move(error)));
  } else if ((mode == PackageMode::Locked || fs::exists(lock)) &&
             (!fs::exists(lock) || read(lock) != bytes))
    throw std::runtime_error(lock.string() +
                             ": missing or stale lockfile, run alloyc package");
  if (mode != PackageMode::Import)
    for (auto &[name, path] : graph.names)
      outs() << name << " " << graph.packages.at(path).release << " "
             << path.lexically_relative(dir).generic_string() << "\n";
  return std::move(graph.imports);
}
int package(Text directory, bool locked) {
  try {
    resolvePackages(directory,
                    locked ? PackageMode::Locked : PackageMode::Update);
    return 0;
  } catch (const std::runtime_error &e) {
    llvm::errs() << "package: " << e.what() << "\n";
    return 1;
  }
}
} // namespace alloy
