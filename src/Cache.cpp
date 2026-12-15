#include "Cache.h"
#include <algorithm>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#ifdef __linux__
extern char **environ;
#endif

namespace alloy {
namespace {
namespace fs = std::filesystem;
namespace json = llvm::json;
using llvm::StringRef;
constexpr const char *marker = ".alloy-cache";
constexpr StringRef magic = "alloy-cache 1\n";
constexpr const char *folders[] = {"objects", "index", "tools"};
constexpr uint64_t limit = 512ull << 20;
constexpr size_t remembered = 16;

bool entryName(StringRef name) {
  return name.size() == 64 && llvm::all_of(name, [](char c) {
           return llvm::isDigit(c) || (c >= 'a' && c <= 'f');
         });
}
bool temporaryName(StringRef name) { return name.starts_with("tmp-"); }

// What a path refers to, including the target of symbolic links.
std::string state(const std::string &path) {
  std::error_code ec;
  auto real = fs::canonical(path, ec);
  if (ec)
    return "missing";
  if (fs::is_directory(real, ec))
    return "directory " + real.string();
  auto content = Cache::hashFile(real.string());
  return content ? *content + " " + real.string() : "missing";
}
std::string changed(StringRef path, StringRef before, StringRef now) {
  auto name = fs::path(path.str()).filename().string();
  return name + (before == "missing" ? " appeared"
                 : now == "missing"  ? " was deleted"
                                     : " changed");
}
json::Array list(const Facts &facts) {
  json::Array out;
  for (auto &[name, value] : facts)
    out.push_back(json::Array{name, value});
  return out;
}
Facts facts(const json::Array *from) {
  Facts out;
  if (from)
    for (auto &item : *from)
      if (auto pair = item.getAsArray(); pair && pair->size() == 2)
        if (auto name = (*pair)[0].getAsString(),
            value = (*pair)[1].getAsString();
            name && value)
          out.emplace_back(*name, *value);
  return out;
}
} // namespace

std::string Cache::hash(StringRef bytes) {
  llvm::BLAKE3 hasher;
  hasher.update(bytes);
  auto digest = hasher.final();
  return llvm::toHex(llvm::ArrayRef<uint8_t>(digest), true);
}
// Lengths keep neighbouring values apart.
std::string Cache::hash(const Facts &facts) {
  std::string text;
  for (auto &[name, value] : facts)
    text += std::to_string(name.size()) + ":" + name +
            std::to_string(value.size()) + ":" + value;
  return hash(text);
}
std::optional<std::string> Cache::hashFile(const std::string &path) {
  auto input = llvm::MemoryBuffer::getFile(path, false, false);
  if (!input)
    return std::nullopt;
  return hash((*input)->getBuffer());
}

Cache::Cache(fs::path path, bool explain)
    : root(std::move(path)), explain(explain),
      began(fs::file_time_type::clock::now()) {
  std::error_code ec;
  root = fs::absolute(root);
  if (fs::is_symlink(root))
    throw std::runtime_error(root.string() + " cannot be a symlink");
  // Other builds may be creating the same cache. The marker is its first file,
  // so a folder that has files is checked for the marker afterwards.
  bool used =
      fs::exists(root, ec) && (!fs::is_directory(root) || !fs::is_empty(root));
  if (used && !fs::exists(root / marker))
    throw std::runtime_error(root.string() + " is not an Alloy build cache");
  fs::create_directories(root);
  if (!fs::exists(root / marker)) {
    llvm::raw_fd_ostream out((root / marker).string(), ec);
    out << "Build cache of alloyc. Use alloyc cache clear to empty it.\n";
    out.close();
    if (out.has_error()) {
      ec = out.error();
      out.clear_error();
      throw std::runtime_error(root.string() + ": " + ec.message());
    }
  }
  for (auto folder : folders) {
    if (fs::is_symlink(root / folder))
      throw std::runtime_error((root / folder).string() +
                               " cannot be a symlink");
    fs::create_directory(root / folder);
  }
}

// Any unreadable, truncated or altered entry counts as absent.
std::optional<std::string> Cache::load(const fs::path &file, bool *executable) {
  auto input = llvm::MemoryBuffer::getFile(file.string(), false, false);
  if (!input)
    return std::nullopt;
  auto text = (*input)->getBuffer();
  bool good = text.consume_front(magic) && text.size() >= 67;
  if (good) {
    auto payload = text.drop_front(67);
    good = (text[65] == 'x' || text[65] == '-') &&
           hash((text.substr(65, 1) + payload).str()) == text.take_front(64);
    if (good) {
      if (executable)
        *executable = text[65] == 'x';
      std::error_code ec;
      // Recently used entries survive the size limit.
      fs::last_write_time(file, fs::file_time_type::clock::now(), ec);
      return payload.str();
    }
  }
  std::error_code ec;
  fs::remove(file, ec);
  return std::nullopt;
}
// Readers see either no entry or a complete one. Failing to write only costs
// a later rebuild.
bool Cache::save(const fs::path &file, StringRef payload, bool executable) {
  llvm::SmallString<128> temp;
  int fd;
  auto pattern = (root / "tmp-%%%%%%%%%%%%").string();
  if (llvm::sys::fs::createUniqueFile(pattern, fd, temp))
    return false;
  std::string flag = executable ? "x" : "-";
  llvm::raw_fd_ostream out(fd, true);
  out << magic << hash(flag + payload.str()) << ' ' << flag << '\n' << payload;
  out.close();
  bool good = !out.has_error();
  out.clear_error();
  std::error_code ec;
  if (good)
    fs::rename(temp.str().str(), file, ec);
  if (!good || ec) {
    fs::remove(temp.str().str(), ec);
    return false;
  }
  return true;
}

std::string Cache::environment() {
  Facts values;
  for (auto name :
       {"CPATH", "C_INCLUDE_PATH", "COMPILER_PATH", "LIBRARY_PATH",
        "LD_LIBRARY_PATH", "LD_PRELOAD", "SDKROOT", "SOURCE_DATE_EPOCH",
        "CCC_OVERRIDE_OPTIONS", "GCC_EXEC_PREFIX", "CLANG_NO_DEFAULT_CONFIG"})
    if (auto value = std::getenv(name))
      values.emplace_back(name, value);
  return hash(values);
}

std::string Cache::tool(const std::string &name) {
  auto &known = tools[name];
  if (!known.empty())
    return known;
  std::string path = name;
  if (!fs::path(name).has_parent_path()) {
    auto found = findTool(name);
    if (!found)
      throw std::runtime_error("cannot locate " + name);
    path = *found;
  }
  // Hashing LLVM takes a while, so it is repeated only if a file was touched.
  auto stamp = [](const std::string &file) {
#ifdef _WIN32
    // Windows keeps no time of the last change to the file itself.
    llvm::sys::fs::file_status s;
    if (llvm::sys::fs::status(file, s))
      return std::string("missing");
    auto id = s.getUniqueID();
    return llvm::formatv("{0} {1} {2} {3}", id.getDevice(), id.getFile(),
                         s.getSize(),
                         s.getLastModificationTime().time_since_epoch().count())
        .str();
#else
    struct stat s;
    if (stat(file.c_str(), &s))
      return std::string("missing");
    return llvm::formatv("{0} {1} {2} {3}.{4} {5}.{6}", s.st_dev, s.st_ino,
                         s.st_size, s.st_mtim.tv_sec, s.st_mtim.tv_nsec,
                         s.st_ctim.tv_sec, s.st_ctim.tv_nsec)
        .str();
#endif
  };
  auto environment = Cache::environment();
  auto memo = root / "tools" / hash(path + '\0' + environment);
  if (auto text = load(memo)) {
    auto value = json::parse(*text);
    if (!value)
      llvm::consumeError(value.takeError());
    else if (auto object = value->getAsObject()) {
      auto stamps = facts(object->getArray("files"));
      auto content = object->getString("content");
      if (content && !stamps.empty() && llvm::all_of(stamps, [&](auto &file) {
            return stamp(file.first) == file.second;
          }))
        return known = content->str();
    }
  }
  std::vector<std::string> files{path};
#ifdef __linux__
  // Ask the dynamic loader for the libraries, as ldd does.
  llvm::SmallString<128> listing;
  if (!llvm::sys::fs::createTemporaryFile("alloy-tool", "txt", listing)) {
    std::vector<StringRef> env;
    for (auto entry = environ; *entry; ++entry)
      env.push_back(*entry);
    env.push_back("LD_TRACE_LOADED_OBJECTS=1");
    std::optional<StringRef> redirects[] = {StringRef(), StringRef(listing),
                                            StringRef()};
    llvm::sys::ExecuteAndWait(path, {path, "--version"}, env, redirects, 10);
    if (auto text = llvm::MemoryBuffer::getFile(listing)) {
      llvm::SmallVector<StringRef> lines;
      (*text)->getBuffer().split(lines, '\n');
      for (auto line : lines) {
        auto [left, right] = line.split(" => ");
        auto file = right.split(" (").first.trim();
        if (file.starts_with("/"))
          files.push_back(file.str());
      }
    }
    llvm::sys::fs::remove(listing);
  }
#endif
  // Configuration files next to Clang add options to every command.
  auto folder = fs::canonical(path).parent_path();
  for (auto place : {folder, fs::path("/etc/clang")})
    for (auto config :
         {"clang.cfg", "thumbv8m.main-none-eabi.cfg", "thumbv7em-none-eabi.cfg",
          "thumbv7m-none-eabi.cfg", "thumbv8m.base-none-eabi.cfg",
          "thumbv6m-none-eabi.cfg", "riscv32-unknown-elf.cfg",
          "thumbv8m.main-none-eabi-clang.cfg", "thumbv7em-none-eabi-clang.cfg",
          "thumbv7m-none-eabi-clang.cfg", "thumbv8m.base-none-eabi-clang.cfg",
          "thumbv6m-none-eabi-clang.cfg", "riscv32-unknown-elf-clang.cfg"})
      files.push_back((place / config).string());
  Facts stamps, contents;
  for (auto &file : files) {
    stamps.emplace_back(file, stamp(file));
    contents.emplace_back(file, hashFile(file).value_or("missing"));
  }
  known = hash(contents);
  std::string text;
  llvm::raw_string_ostream(text)
      << json::Value(json::Object{{"content", known}, {"files", list(stamps)}});
  save(memo, text);
  return known;
}

Cache::Action Cache::action(std::string kind, std::string label, Facts facts) {
  Action out{std::move(kind), std::move(label), {}, std::move(facts)};
  out.id = hash(Facts{{"kind", out.kind}, {"label", out.label}});
  return out;
}
void Cache::report(const Action &action, StringRef result) const {
  if (explain) {
    auto [word, reason] = result.split(' ');
    llvm::outs() << "cache " << llvm::left_justify(word, 5)
                 << StringRef(action.kind).split(' ').first << " "
                 << fs::path(action.label).filename().string()
                 << (reason.empty() ? "" : " ") << reason << "\n";
    llvm::outs().flush();
  }
}

std::optional<std::vector<std::string>>
Cache::reuse(Action &action, const std::string &output) {
  auto text = load(root / "index" / action.id);
  if (!text)
    return std::nullopt;
  auto value = json::parse(*text);
  if (!value) {
    llvm::consumeError(value.takeError());
    return std::nullopt;
  }
  auto results = value->getAsArray();
  if (!results)
    return std::nullopt;
  std::map<std::string, std::string> states;
  auto current = [&](const std::string &path) {
    auto [it, fresh] = states.try_emplace(path);
    if (fresh)
      it->second = state(path);
    return it->second;
  };
  // Explain a miss by the recorded result that came closest.
  size_t distance = SIZE_MAX;
  for (auto &item : *results) {
    auto object = item.getAsObject();
    if (!object)
      continue;
    std::string reason;
    auto before = facts(object->getArray("facts"));
    if (before != action.facts) {
      size_t count = 0;
      for (auto &[name, value] : action.facts)
        if (!llvm::is_contained(before, std::pair(name, value))) {
          reason += (reason.empty() ? "" : ", ") + name;
          ++count;
        }
      // Removed facts leave a count of zero.
      if (std::max<size_t>(count, 1) < distance) {
        distance = std::max<size_t>(count, 1);
        action.reason = (reason.empty() ? "inputs" : reason) + " changed";
      }
      continue;
    }
    for (auto &[path, then] : facts(object->getArray("files")))
      if (auto now = current(path); reason.empty() && now != then)
        reason = changed(path, then, now);
    auto key = object->getString("artifact");
    if (reason.empty() && key && fetch(key->str(), output)) {
      std::vector<std::string> read;
      if (auto names = object->getArray("read"))
        for (auto &name : *names)
          if (auto path = name.getAsString())
            read.push_back(path->str());
      report(action, "hit");
      return read;
    }
    if (distance)
      action.reason = reason.empty() ? "stored artifact is gone" : reason;
    distance = 0;
  }
  return std::nullopt;
}

bool Cache::fetch(const std::string &key, const std::string &output) {
  if (!entryName(key))
    return false;
  bool executable = false;
  auto payload = load(root / "objects" / key, &executable);
  if (!payload)
    return false;
  if (auto error = llvm::writeToOutput(output, [&](llvm::raw_ostream &out) {
        out << *payload;
        return llvm::Error::success();
      }))
    throw std::runtime_error(toString(std::move(error)));
  if (executable)
    llvm::sys::fs::setPermissions(
        output, static_cast<llvm::sys::fs::perms>(llvm::sys::fs::all_all &
                                                  ~llvm::sys::fs::getUmask()));
  return true;
}
void Cache::store(const std::string &key, const std::string &path) {
  auto input = llvm::MemoryBuffer::getFile(path, false, false);
  if (input)
    save(root / "objects" / key, (*input)->getBuffer(),
         llvm::sys::fs::can_execute(path));
}

void Cache::record(Action &action, const std::string &key, const Files &files) {
  if (!action.direct.empty())
    return;
  // A file edited while it was being compiled has no known content.
  auto settled = [&](const std::string &path) {
#ifdef _WIN32
    // Windows keeps no change time. The write time is on the clock of `began`.
    std::error_code ec;
    std::filesystem::path file(std::u8string(path.begin(), path.end()));
    if (std::filesystem::is_directory(file, ec))
      return true;
    auto edited = std::filesystem::last_write_time(file, ec);
    if (ec)
      return true;
#else
    struct stat s;
    if (stat(path.c_str(), &s))
      return true;
    auto edited = std::chrono::file_clock::from_sys(
        std::chrono::sys_time<std::chrono::nanoseconds>(
            std::chrono::seconds(s.st_ctim.tv_sec) +
            std::chrono::nanoseconds(s.st_ctim.tv_nsec)));
    if (S_ISDIR(s.st_mode))
      return true;
#endif
    return edited < began - std::chrono::milliseconds(5);
  };
  Facts states;
  std::set<std::string> seen;
  for (auto paths : {&files.read, &files.consulted})
    for (auto &path : *paths) {
      if (!seen.insert(path).second)
        continue;
      states.emplace_back(path, state(path));
      if ((paths == &files.read && states.back().second == "missing") ||
          !settled(path)) {
        action.direct =
            fs::path(path).filename().string() + " changed during the build";
        return;
      }
    }
  json::Array results;
  results.push_back(json::Object{{"facts", list(action.facts)},
                                 {"files", list(states)},
                                 {"read", json::Array(files.read)},
                                 {"artifact", key}});
  if (auto text = load(root / "index" / action.id)) {
    auto value = json::parse(*text);
    if (!value)
      llvm::consumeError(value.takeError());
    else if (auto old = value->getAsArray())
      for (auto &item : *old)
        if (auto object = item.getAsObject();
            object && results.size() < remembered &&
            (facts(object->getArray("facts")) != action.facts ||
             facts(object->getArray("files")) != states))
          results.push_back(std::move(item));
  }
  std::string text;
  llvm::raw_string_ostream(text) << json::Value(std::move(results));
  save(root / "index" / action.id, text);
}

void Cache::prune() {
  struct Entry {
    fs::file_time_type used;
    uint64_t size;
    fs::path path;
  };
  std::vector<Entry> entries;
  uint64_t total = 0;
  std::error_code ec;
  auto now = fs::file_time_type::clock::now();
  for (auto &file : fs::directory_iterator(root, ec))
    if (temporaryName(file.path().filename().string()) &&
        now - file.last_write_time(ec) > std::chrono::hours(24))
      fs::remove(file.path(), ec);
  for (auto folder : folders)
    for (auto &file : fs::directory_iterator(root / folder, ec)) {
      std::error_code gone;
      Entry e{file.last_write_time(gone), file.file_size(gone), file.path()};
      if (gone || !entryName(e.path.filename().string()))
        continue;
      total += e.size;
      entries.push_back(std::move(e));
    }
  if (total <= limit)
    return;
  std::ranges::sort(entries, {}, &Entry::used);
  for (auto &e : entries) {
    if (total <= limit / 4 * 3)
      break;
    if (fs::remove(e.path, ec))
      total -= e.size;
  }
}

int Cache::manage(Text command, const std::string &path) {
  fs::path root = path;
  std::error_code ec;
  if (!fs::exists(root, ec)) {
    llvm::outs() << path << ": no cache\n";
    return 0;
  }
  if (!fs::is_regular_file(root / marker, ec)) {
    llvm::errs() << path << " is not an Alloy build cache\n";
    return 1;
  }
  // Touch only files that carry the name and header of an entry.
  uint64_t count = 0, bytes = 0, failed = 0;
  auto visit = [&](const fs::path &folder, bool temporary) {
    if (fs::is_symlink(folder, ec))
      return;
    for (auto &file : fs::directory_iterator(folder, ec)) {
      auto name = file.path().filename().string();
      if (file.is_symlink(ec) || !file.is_regular_file(ec) ||
          !(temporary ? temporaryName(name) : entryName(name)))
        continue;
      if (!temporary) {
        auto head = llvm::MemoryBuffer::getFile(file.path().string());
        if (!head || !(*head)->getBuffer().starts_with(magic))
          continue;
      }
      std::error_code problem;
      auto size = file.file_size(problem);
      if (command == "clear" && !fs::remove(file.path(), problem)) {
        failed += bool(problem);
        continue;
      }
      count += !temporary;
      bytes += size;
    }
  };
  for (auto folder : folders)
    visit(root / folder, false);
  if (command == "clear") {
    visit(root, true);
    for (auto folder : folders)
      if (!fs::is_symlink(root / folder, ec))
        fs::remove(root / folder, ec);
    // Keep the marker while anything else remains.
    if (std::distance(fs::directory_iterator(root, ec), {}) == 1) {
      fs::remove(root / marker, ec);
      fs::remove(root, ec);
    }
  }
  llvm::outs() << path << ": " << (command == "clear" ? "removed " : "")
               << count << " entries, " << bytes << " bytes\n";
  if (failed)
    llvm::errs() << path << ": " << failed << " entries cannot be removed\n";
  return failed ? 1 : 0;
}

bool includeProbes(const std::string &file, std::vector<std::string> &paths,
                   const std::vector<std::string> &folders) {
  auto plain = llvm::sys::path::convert_to_slash(file);
  StringRef name = plain;
  bool system = name.starts_with("/usr/") || name.contains("/lib/clang/");
  auto input = llvm::MemoryBuffer::getFile(file);
  if (!input)
    return false;
  auto text = (*input)->getBuffer();
  if (!system)
    for (auto word : {"__DATE__", "__TIME__", "__TIMESTAMP__", "__has_include",
                      "__has_embed", "#embed", "# embed", "include\\", "#\\",
                      ".incbin", ".include", "%:"})
      if (text.contains(word))
        return false;
  auto folder = fs::path(file).parent_path();
  auto search = [&](const std::string &path) {
    for (auto &other : folders)
      paths.push_back((fs::path(other) / path).string());
    paths.push_back("/usr/local/include/" + path);
  };
  for (size_t at = 0; (at = text.find("include", at)) != StringRef::npos;) {
    auto line = text.rfind('\n', at);
    auto lead = text.slice(line == StringRef::npos ? 0 : line + 1, at).trim();
    at += 7;
    if (lead.starts_with("//") || !lead.contains('#'))
      continue;
    // Another directive, such as an #error that mentions an include.
    if (lead.starts_with("#") &&
        llvm::isAlpha((lead.substr(1).ltrim() + " ").str().front()))
      continue;
    if (lead.trim("# \t") != "" || lead.count('#') != 1) {
      if (system)
        continue;
      return false;
    }
    auto rest = text.substr(at).split('\n').first;
    rest.consume_front("_next");
    rest = rest.ltrim();
    if (rest.consume_front("\"")) {
      auto path = rest.split('"').first.str();
      paths.push_back((folder / path).string());
      search(path);
    } else if (rest.consume_front("<"))
      search(rest.split('>').first.str());
    else if (!system)
      return false;
  }
  return true;
}
} // namespace alloy
