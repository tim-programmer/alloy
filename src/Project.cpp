#include "Cache.h"
#include "Frontend.h"
#include "Platform.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <set>

namespace alloy {
namespace {
namespace fs = std::filesystem;
using Args = std::vector<std::string>;
struct Failed {};
struct Staging {
  fs::path path;
  ~Staging() {
    std::error_code ec;
    if (!path.empty())
      fs::remove_all(path, ec);
  }
};

class Project {
  Diagnostics &diag;
  Target target;
  ProjectOptions options;
  const BuildStep *flashStep = nullptr;
  fs::path root, output;
  std::string compiler;
  Staging staging;
  std::unique_ptr<Cache> cache;
  std::set<fs::path> inputs, outputs;
  Text span;

  [[noreturn]] void fail(const std::string &message) {
    diag.error(span, message);
    throw Failed{};
  }
  bool stackReport() const {
    return options.stack || options.budget.stack || options.budget.tasks;
  }
  void declareOutput(const std::string &name) {
    fs::path file = name;
    if (file.has_parent_path() || file == "." || file == ".." ||
        file == ".work")
      fail("expected a single artifact name");
    auto dest = output / file;
    if (!outputs.insert(dest).second)
      fail("duplicate project output " + name);
    if (fs::is_symlink(dest) ||
        (fs::exists(dest) && !fs::is_regular_file(dest)))
      fail("invalid output " + name);
  }
  void validate(BuildStep &step) {
    span = step.span;
    auto op = step.action;
    auto &args = step.args;
    bool host = target == Target::Host;
    if (op == "build_check" || op == "build_test") {
      if (args.size() != 1)
        fail("expected one Alloy source");
    } else if (op == "build_exe") {
      if (!host || args.size() < 2)
        fail("build_exe requires a host source and output name");
      declareOutput(args[1]);
    } else if (op == "build_object") {
      if (args.size() != 2)
        fail("build_object requires a source and output name");
      declareOutput(args[1]);
    } else if (op == "build_firmware" || op == "build_flash") {
      if (op == "build_flash") {
        if (options.board.empty() || flashStep)
          fail("build_flash requires --board and a single flash image");
        flashStep = &step;
      }
      if (host || args.size() < 4)
        fail(std::string(op) + " requires an embedded target, source, name, "
                               "assembly and linker script");
      declareOutput(args[1] + ".elf");
      declareOutput(args[1] + ".bin");
      if (stackReport())
        declareOutput(args[1] + ".resources.json");
    } else
      fail("unknown project action " + std::string(op));
    for (size_t i = 0; i < args.size(); ++i) {
      if (i == 1)
        continue;
      auto path = root / args[i];
      bool image = op == "build_firmware" || op == "build_flash";
      if (image && i >= 4 && fs::is_directory(path)) {
        args[i] = fs::canonical(path).string();
        continue;
      }
      if (!fs::is_regular_file(path))
        fail("missing project input " + args[i]);
      auto ext = path.extension();
      if (!i && ext != ".alloy")
        fail("expected .alloy source");
      if (i >= 2 && op == "build_exe" && ext != ".c" && ext != ".o")
        fail("expected C or object input");
      if (image && (i == 2 || i == 3) &&
          (i == 2 ? (ext != ".S" && ext != ".s") : ext != ".ld"))
        fail("expected startup assembly and .ld script");
      if (image && i >= 4 && !isImageInput(path.string()))
        fail("expected C, assembly, an object, an archive or a directory "
             "with headers, not " +
             args[i]);
      args[i] = fs::canonical(path).string();
      inputs.insert(args[i]);
    }
  }
  void run(Args command) {
    if (command.front() == compiler &&
        (command[1] == "object" || command[1] == "build")) {
      if (options.debug)
        command.insert(command.begin() + 2, "-g");
      if (!options.optimization.empty())
        command.insert(command.begin() + 2, std::string(options.optimization));
      if (cache) {
        command.insert(command.begin() + 2,
                       "--cache-dir=" + cacheDirectory().string());
        if (options.explainCache)
          command.insert(command.begin() + 2, "--explain-cache");
      }
    }
    auto tool = findTool(command.front());
    if (!tool)
      fail("cannot locate " + command.front());
    auto line = command;
    platform::runnable(*tool, line);
    std::vector<llvm::StringRef> args(line.begin(), line.end());
    std::string message;
    if (llvm::sys::ExecuteAndWait(*tool, args, std::nullopt, {}, 0, 0,
                                  &message) != 0)
      fail("project step failed running " + command.front() + " " + message);
  }
  fs::path cacheDirectory() const { return root / "build/alloy/.cache"; }
  // Names the output folder, and keeps cached results of each core and
  // float ABI apart.
  std::string variant() const {
    std::string name = options.board.empty() ? std::string(targetName(target))
                                             : std::string(options.board);
    if (target.cpu != defaultCpu(target.kind, options.board))
      name += "-" + target.cpu;
    if (target.basepri)
      name += "-basepri" + std::to_string(target.basepri);
    return hardFloat(target) ? name + "-hard" : name;
  }
  static std::string content(const std::string &path) {
    return Cache::hashFile(path).value_or("missing");
  }
  // Runs a command whose result depends only on the facts and the files that
  // `trace` lists afterwards. The last argument names its output.
  template <class Trace>
  void cached(std::string kind, const std::string &label, Facts facts,
              const Args &command, Trace trace, std::string direct = {}) {
    if (!cache)
      return run(command);
    facts.insert(facts.begin(),
                 {command.front(), cache->tool(command.front())});
    facts.emplace_back("environment", Cache::environment());
    auto action =
        cache->action(kind + " " + variant(), label, std::move(facts));
    action.direct = direct;
    auto &result = command.back();
    if (direct.empty() && cache->reuse(action, result))
      return;
    bool quiet = false;
    auto tool = findTool(command.front());
    auto args = command;
    args.front() = *tool;
    // Only Clang is asked for colours, and the linker finds out itself.
    if (command.front() == "clang" ? runTool(args, &quiet) : runTool(args))
      fail("project step failed running " + command.front() + " ");
    quiet |= command.front() != "clang";
    Cache::Files files;
    if (action.direct.empty())
      action.direct = quiet ? trace(files) : "the build prints messages";
    if (action.direct.empty()) {
      auto key = action.facts;
      // With the target, as results of other targets can have the same facts.
      key.emplace_back("kind", action.kind);
      for (auto list : {&files.read, &files.consulted})
        for (auto &path : *list)
          key.emplace_back(path, content(path));
      auto name = Cache::hash(key);
      cache->store(name, result);
      cache->record(action, name, files);
    }
    cache->report(action,
                  "miss (" +
                      (action.direct.empty() ? action.reason : action.direct) +
                      ")");
  }
  // Reads the Make rule that Clang writes for the headers of a source.
  static std::string headers(const std::string &source, const fs::path &rule,
                             const Args &folders, Cache::Files &files) {
    files.read.push_back(source);
    if (auto text = llvm::MemoryBuffer::getFile(rule.string())) {
      auto bytes = (*text)->getBuffer();
      bytes = bytes.substr(bytes.find(": ") + 1);
      std::string name;
      for (size_t i = 0; i <= bytes.size(); ++i) {
        char c = i < bytes.size() ? bytes[i] : ' ';
        char next = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        if ((c == '\\' && (next == ' ' || next == '#')) ||
            (c == '$' && next == '$')) {
          name += next;
          ++i;
        } else if (c == ' ' || c == '\n' || c == '\r' ||
                   (c == '\\' && (next == '\n' || next == '\r'))) {
          // Lines end in CR LF on Windows.
          if (!name.empty() && name != source)
            files.read.push_back(name);
          name.clear();
        } else
          name += c;
      }
    } else if (fs::path(source).extension() != ".s")
      return "its headers are unknown";
    for (size_t i = 0; i < files.read.size(); ++i)
      if (!includeProbes(files.read[i], files.consulted, folders))
        return "includes of " + fs::path(files.read[i]).filename().string() +
               " cannot be tracked";
    return {};
  }
  // Compiles or assembles one input of an image.
  void compile(const std::string &source, const Args &inputs,
               const std::string &object) {
    auto command = inputCommand(source, inputs, options.optimization,
                                options.debug, target);
    Facts flags;
    for (size_t i = 1; i + 3 < command.size(); ++i)
      flags.emplace_back("options", command[i]);
    flags.emplace_back("source path", source);
    // Debug information names the directory of the compilation.
    if (options.debug)
      flags.emplace_back("directory", fs::current_path().string());
    auto rule = fs::path(object).replace_extension(".d");
    fs::remove(rule);
    auto kind = fs::path(source).extension();
    if (cache && kind != ".s")
      command.insert(command.end() - 3, {"-MD", "-MF", rule.string()});
    command.push_back(object);
    Args folders;
    for (auto &input : inputs)
      if (fs::is_directory(input))
        folders.push_back(input);
    cached(kind == ".c" ? "compile" : "assemble", source, std::move(flags),
           command, [&](Cache::Files &files) {
             return headers(source, rule, folders, files);
           });
  }
  // The modules that a program imports by name, which have their own objects.
  std::vector<std::string> modules(const std::string &source) {
    auto file = llvm::MemoryBuffer::getFile(source);
    if (!file)
      fail(source + ": " + file.getError().message());
    Text input = (*file)->getBuffer();
    diag.source.AddNewSourceBuffer(std::move(*file), {});
    std::vector<std::string> found;
    auto tokens = lex(input, diag);
    if (!diag.errors)
      if (auto tree = parse(tokens, diag); !diag.errors)
        found = separateModules(std::move(tree), source, target, diag);
    if (diag.errors)
      throw Failed{};
    return found;
  }
  // The global symbols that an object defines. None if only the linker can
  // read it, such as one with LLVM bitcode.
  static std::set<std::string> definitions(const std::string &path) {
    namespace object = llvm::object;
    std::set<std::string> found;
    auto file = object::ObjectFile::createObjectFile(path);
    if (!file) {
      llvm::consumeError(file.takeError());
      return found;
    }
    for (auto &symbol : file->getBinary()->symbols()) {
      auto flags = llvm::expectedToOptional(symbol.getFlags());
      auto name = llvm::expectedToOptional(symbol.getName());
      if (flags && name && (*flags & object::SymbolRef::SF_Global) &&
          !(*flags & object::SymbolRef::SF_Undefined))
        found.insert(name->str());
    }
    return found;
  }
  // Another alloyc command for the target, core and float ABI.
  Args command(Text mode, Args rest) const {
    Args cmd{compiler, std::string(mode)};
    if (target != Target::Host)
      cmd.push_back("--target=" + std::string(targetName(target)));
    if (!target.cpu.empty())
      cmd.push_back("--cpu=" + target.cpu);
    if (hardFloat(target))
      cmd.push_back("--float-abi=hard");
    // Helpers of the runtime have no critical sections.
    if (target.basepri && mode != "runtime")
      cmd.push_back("--basepri=" + std::to_string(target.basepri));
    cmd.insert(cmd.end(), rest.begin(), rest.end());
    return cmd;
  }
  // A folder for files that are not published.
  fs::path workspace() const {
    auto folder = staging.path / ".work";
    fs::create_directory(folder);
    return folder;
  }
  // Compiles the modules of a program. An object among the other inputs takes
  // the place of a module if it was built from it before.
  Args moduleObjects(const std::string &source, const Args &inputs) {
    auto temp = workspace();
    std::vector<std::pair<std::string, std::set<std::string>>> given;
    for (auto &input : inputs)
      if (fs::path(input).extension() == ".o" && !fs::is_directory(input))
        given.emplace_back(input, definitions(input));
    Args objects;
    for (auto &module : modules(source)) {
      auto object =
          (temp / ("module" + std::to_string(objects.size() + 1) + ".o"))
              .string();
      run(command("object", {module, object}));
      auto own = definitions(object);
      auto same = std::ranges::find_if(given, [&](auto &other) {
        return !own.empty() && std::ranges::includes(other.second, own);
      });
      if (same == given.end())
        objects.push_back(object);
      else
        llvm::outs() << "using " << fs::path(same->first).filename().string()
                     << " for module " << fs::path(module).filename().string()
                     << "\n";
    }
    return objects;
  }
  void checkImage(const fs::path &path) {
    constexpr uint32_t base = 0x10000000;
    auto image = llvm::MemoryBuffer::getFile(path.string());
    if (!image || (*image)->getBufferSize() <= 0x400 ||
        (*image)->getBufferSize() > 128 * 1024)
      fail("invalid FRDM-MCXN947 flash image size");
    auto bytes = (*image)->getBuffer();
    auto word = [&](unsigned index) {
      return llvm::support::endian::read32le(bytes.data() + index * 4);
    };
    if (word(0) <= 0x30000000 || word(0) > 0x30008000 || (word(0) & 7))
      fail("invalid FRDM-MCXN947 initial stack pointer");
    for (unsigned i = 1; i < 172; ++i) {
      auto address = word(i);
      if (i == 8 || i == 9 || i == 10 || i == 13) {
        if (address)
          fail("expected plain unsigned FRDM-MCXN947 vectors");
      } else if (!(address & 1) || address < base + 0x400 ||
                 address >= base + bytes.size())
        fail("invalid FRDM-MCXN947 flash vector " + std::to_string(i));
    }
  }

  void program(const fs::path &image) {
    auto overridePath = std::getenv("ALLOY_LINKSERVER");
    std::string tool =
        overridePath ? overridePath : "/opt/linkserver/LinkServer";
    auto invoke = [&](std::string action, Args tail) {
      Args cmd{tool, action, "--update-mode", "none"};
      if (!options.probe.empty())
        cmd.insert(cmd.end(), {"--probe", std::string(options.probe)});
      cmd.push_back("MCXN947:FRDM-MCXN947");
      cmd.insert(cmd.end(), tail.begin(), tail.end());
      llvm::outs() << "LinkServer " << (tail.empty() ? action : tail.front())
                   << "\n";
      llvm::outs().flush();
      run(cmd);
    };
    invoke("flash",
           {"load", "--no-reset", "--addr", "0x10000000", image.string()});
    invoke("flash", {"verify", "--addr", "0x10000000", image.string()});
    invoke("reset", {});
  }

  void execute(const BuildStep &step) {
    span = step.span;
    auto op = step.action;
    auto &args = step.args;
    llvm::outs() << op << " " << args.front() << "\n";
    llvm::outs().flush();
    if (op == "build_test") {
      run({compiler, "test", args.front()});
      return;
    }
    if (op == "build_exe") {
      Args cmd{compiler, "build", args[0], (staging.path / args[1]).string()};
      Args extra(args.begin() + 2, args.end());
      auto linked = moduleObjects(args[0], extra);
      cmd.insert(cmd.end(), linked.begin(), linked.end());
      cmd.insert(cmd.end(), extra.begin(), extra.end());
      run(cmd);
      return;
    }
    if (op == "build_check") {
      run(command("check", {args[0]}));
      return;
    }
    if (op == "build_object") {
      run(command("object", {args[0], (staging.path / args[1]).string()}));
      return;
    }
    auto temp = workspace();
    auto obj = (temp / "app.o").string(),
         startup = (temp / "startup.o").string();
    auto base = (staging.path / args[1]).string();
    run(command("object", {args[0], obj}));
    Args extra(args.begin() + 4, args.end());
    compile(args[2], extra, startup);
    Args objects{startup, obj};
    // Before the other inputs, so that no archive is searched for what the
    // modules define.
    auto linked = moduleObjects(args[0], extra);
    objects.insert(objects.end(), linked.begin(), linked.end());
    for (auto &input : extra) {
      if (fs::is_directory(input))
        continue;
      auto kind = fs::path(input).extension();
      objects.push_back(input);
      if (kind == ".o" || kind == ".a")
        continue;
      objects.back() =
          (temp / ("input" + std::to_string(objects.size()) + ".o")).string();
      compile(input, extra, objects.back());
    }
    std::string reads;
    if (auto script = llvm::MemoryBuffer::getFile(args[3]))
      for (auto word : {"INCLUDE", "INPUT", "GROUP", "SEARCH_DIR", "STARTUP"})
        if ((*script)->getBuffer().contains(word))
          reads = "the linker script names other files";
    auto nothing = [](Cache::Files &) { return std::string(); };
    Facts inputs;
    if (cache)
      inputs = {{"linker script", content(args[3])},
                {"startup object", content(startup)},
                {"program object", content(obj)}};
    // Last, so that a library among the inputs can replace its helpers.
    auto runtime = (temp / "runtime.a").string();
    cached("runtime", "compiler-rt", {}, command("runtime", {runtime}),
           [](Cache::Files &files) {
             auto folder = sharedFolder("runtime/compiler-rt");
             if (folder.empty())
               return std::string("the runtime is missing");
             for (auto &entry : fs::recursive_directory_iterator(folder))
               if (entry.is_regular_file())
                 files.read.push_back(entry.path().string());
             return std::string();
           });
    Args link{"ld.lld", "-T", args[3], "--gc-sections", "--no-undefined"};
    link.insert(link.end(), objects.begin(), objects.end());
    link.insert(link.end(), {runtime, "-o", base + ".elf"});
    if (cache) {
      for (size_t i = 2; i < objects.size(); ++i)
        inputs.emplace_back("linked input", content(objects[i]));
      inputs.emplace_back("runtime", content(runtime));
    }
    cached("link", (output / (args[1] + ".elf")).string(), inputs, link,
           nothing, reads);
    if ((options.size || options.budget.enabled()) &&
        !reportSize(base + ".elf", args[1], options.budget))
      throw Failed{};
    if (stackReport() &&
        !reportStack(base + ".elf", args[1], options.budget,
                     options.stackOptions, base + ".resources.json"))
      throw Failed{};
    if (cache)
      inputs = {{"linked image", content(base + ".elf")}};
    cached("image", (output / (args[1] + ".bin")).string(), inputs,
           {"llvm-objcopy", "-O", "binary", base + ".elf", base + ".bin"},
           nothing);
  }

public:
  Project(Diagnostics &diag, Target target, const char *argv0,
          ProjectOptions options)
      : diag(diag), target(target), options(options),
        compiler(llvm::sys::fs::getMainExecutable(
            argv0, reinterpret_cast<void *>(&project))) {}
  int build(std::vector<BuildStep> &plan, Text file, Text source) {
    span = source;
    try {
      if (plan.empty())
        fail("project has no actions for the selected target");
      root = fs::canonical(file).parent_path();
      output = root / "build" / "alloy" / variant();
      if (fs::weakly_canonical(output) != output)
        fail("project output directory cannot use symlinks");
      for (auto &step : plan)
        validate(step);
      if ((options.size || options.budget.enabled() || stackReport()) &&
          !flashStep && std::ranges::none_of(plan, [](auto &s) {
            return s.action == "build_firmware";
          }))
        fail("resource reporting requires a linked firmware image");
      if (options.flash && !flashStep)
        fail("--flash requires a build_flash action");
      for (auto &path : outputs)
        if (inputs.contains(path))
          fail("project output overwrites an input");
      if (!outputs.empty()) {
        fs::create_directories(output);
        llvm::SmallString<128> tmp;
        if (auto ec = llvm::sys::fs::createUniqueDirectory(
                (output / ".stage").string(), tmp))
          fail(ec.message());
        staging.path = tmp.str().str();
        if (options.cache)
          cache =
              std::make_unique<Cache>(cacheDirectory(), options.explainCache);
      }
      // Publish only after all checks, tests and tool invocations succeeded.
      for (auto &step : plan)
        execute(step);
      if (flashStep) {
        span = flashStep->span;
        auto image = staging.path / (flashStep->args[1] + ".bin");
        checkImage(image);
        // Keep a private copy so another build cannot replace the bytes
        // between publication, programming and verification.
        if (options.flash)
          fs::copy_file(image, staging.path / ".work" / "flash.bin");
      }
      for (auto &path : outputs) {
        fs::rename(staging.path / path.filename(), path);
        llvm::outs() << "built " << path.string() << "\n";
      }
      if (options.flash)
        program(staging.path / ".work" / "flash.bin");
      if (cache)
        cache->prune();
      return 0;
    } catch (const fs::filesystem_error &error) {
      diag.error(span, error.what());
    } catch (const std::runtime_error &error) {
      diag.error(span, error.what());
    } catch (Failed &) {
    }
    return 1;
  }
};
} // namespace
int project(Tree &tree, Diagnostics &diag, Target target, Text path,
            const char *argv0, ProjectOptions options) {
  BuildPlan plan{options.board, {}};
  runGenerators(tree, diag, target, &plan);
  if (diag.errors)
    return 1;
  auto &module = tree.nodes[tree.root];
  if (!module.children.empty()) {
    diag.error(tree.nodes[module.children.front()].span,
               "project files accept only #run blocks and #meta helpers");
    return 1;
  }
  return Project(diag, target, argv0, options)
      .build(plan.steps, path, module.span);
}
} // namespace alloy
