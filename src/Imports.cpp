#include "Cache.h"
#include "Frontend.h"
#include "Packages.h"
#include <clang-c/Index.h>
#include <filesystem>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>
#include <set>

namespace alloy {
namespace {
namespace fs = std::filesystem;
std::string str(CXString text) {
  std::string out = clang_getCString(text) ? clang_getCString(text) : "";
  clang_disposeString(text);
  return out;
}

std::string cType(CXType input);
// A function pointer, as in *(u32, *mut void) -> bool.
std::string functionType(CXType function) {
  if (clang_isFunctionTypeVariadic(function))
    return {};
  std::string out = "*(";
  for (int i = 0; i < clang_getNumArgTypes(function); ++i) {
    auto arg = cType(clang_getArgType(function, i));
    if (arg.empty() || arg == "void")
      return {};
    out += (i ? ", " : "") + arg;
  }
  out += ")";
  auto result = cType(clang_getResultType(function));
  if (result.empty())
    return {};
  return result == "void" ? out : out + " -> " + result;
}
// Use the target C compiler's canonical widths even for typedefs.
std::string cType(CXType input) {
  auto t = clang_getCanonicalType(input);
  if (clang_isVolatileQualifiedType(t))
    return {};
  switch (t.kind) {
  case CXType_Void:
    return "void";
  case CXType_Bool:
    return "bool";
  case CXType_Float:
    return "f32";
  case CXType_Double:
    return "f64";
  case CXType_Pointer: {
    auto pointee = clang_getPointeeType(t);
    if (pointee.kind == CXType_FunctionProto)
      return functionType(pointee);
    auto inner = cType(pointee);
    if (inner.empty())
      return {};
    return (clang_isConstQualifiedType(pointee) ? "*" : "*mut ") + inner;
  }
  default:
    break;
  }
  bool sign = t.kind >= CXType_Char_S && t.kind <= CXType_LongLong;
  bool unsign = t.kind >= CXType_Char_U && t.kind <= CXType_ULongLong;
  if (!sign && !unsign)
    return {};
  auto size = clang_Type_getSizeOf(t);
  if (size != 1 && size != 2 && size != 4 && size != 8)
    return {};
  return (sign ? "i" : "u") + std::to_string(size * 8);
}
struct Bindings {
  std::string code = "#foreign \"C\" {\n";
  std::string error;
  std::set<std::string> seen;
  void add(CXCursor cursor) {
    if (clang_getCursorKind(cursor) != CXCursor_FunctionDecl ||
        !clang_Location_isFromMainFile(clang_getCursorLocation(cursor)) ||
        clang_getCursorLinkage(cursor) != CXLinkage_External)
      return;
    auto name = str(clang_getCursorSpelling(cursor));
    if (!seen.insert(name).second)
      return;
    auto type = clang_getCursorType(cursor);
    auto result = cType(clang_getResultType(type));
    if (type.kind != CXType_FunctionProto ||
        clang_isFunctionTypeVariadic(type) ||
        clang_getFunctionTypeCallingConv(type) != CXCallingConv_C ||
        result.empty()) {
      error = "unsupported C prototype for " + name;
      return;
    }
    code += name + " :: (";
    for (int i = 0; i < clang_Cursor_getNumArguments(cursor); ++i) {
      auto arg =
          cType(clang_getCursorType(clang_Cursor_getArgument(cursor, i)));
      if (arg.empty()) {
        error = "unsupported C parameter for " + name;
        return;
      }
      if (i)
        code += ", ";
      code += "arg" + std::to_string(i) + ": " + arg;
    }
    code += ") -> " + result + ";\n";
  }
};
std::unique_ptr<llvm::MemoryBuffer> header(const fs::path &path, Target target,
                                           Text site, Diagnostics &diag,
                                           Tree &tree) {
  // Clang finds headers of its own, such as stdbool.h, relative to itself.
  auto clang = findTool("clang");
  auto program = clang ? *clang : "clang";
  std::vector<const char *> args{program.c_str(), "-x", "c", "-std=c17",
                                 "-ffreestanding"};
  // As Clang compiles C for the target, so that headers see the same core.
  std::vector<std::string> options;
  if (target != Target::Host) {
    auto all = compilerOptions("clang", {}, false, target);
    for (auto &option : all)
      if (llvm::StringRef(option).starts_with("--target=") ||
          llvm::StringRef(option).starts_with("-mcpu=") ||
          llvm::StringRef(option).starts_with("-march=") ||
          llvm::StringRef(option).starts_with("-mabi=") ||
          llvm::StringRef(option).starts_with("-mfloat-abi="))
        options.push_back(option);
  }
  for (auto &option : options)
    args.push_back(option.c_str());
  auto index = clang_createIndex(0, 0);
  CXTranslationUnit unit = nullptr;
  clang_parseTranslationUnit2FullArgv(
      index, path.string().c_str(), args.data(), args.size(), nullptr, 0,
      CXTranslationUnit_SkipFunctionBodies, &unit);
  Bindings bindings;
  auto first = tree.inputs.size();
  if (!unit)
    diag.error(site, "unable to parse C header " + path.string());
  else {
    for (unsigned i = 0; i < clang_getNumDiagnostics(unit); ++i) {
      auto d = clang_getDiagnostic(unit, i);
      if (clang_getDiagnosticSeverity(d) >= CXDiagnostic_Error)
        diag.error(site, str(clang_formatDiagnostic(
                             d, clang_defaultDiagnosticDisplayOptions())));
      clang_disposeDiagnostic(d);
    }
    clang_getInclusions(
        unit,
        [](CXFile file, CXSourceLocation *, unsigned, CXClientData data) {
          static_cast<Tree *>(data)->addInput(str(clang_getFileName(file)));
        },
        &tree);
    for (size_t i = first; i < tree.inputs.size(); ++i)
      if (!includeProbes(tree.inputs[i], tree.consulted))
        tree.untracked = "includes of " +
                         fs::path(tree.inputs[i]).filename().string() +
                         " cannot be tracked";
    if (!diag.errors) {
      clang_visitChildren(
          clang_getTranslationUnitCursor(unit),
          [](CXCursor c, CXCursor, CXClientData data) {
            auto &b = *static_cast<Bindings *>(data);
            b.add(c);
            return b.error.empty() ? CXChildVisit_Continue : CXChildVisit_Break;
          },
          &bindings);
      if (!bindings.error.empty())
        diag.error(site, bindings.error);
    }
    clang_disposeTranslationUnit(unit);
  }
  clang_disposeIndex(index);
  return llvm::MemoryBuffer::getMemBufferCopy(bindings.code + "}\n",
                                              path.string() + " (C imports)");
}

class Loader {
  Diagnostics &diag;
  Target target;
  std::set<fs::path> active, loaded;
  Tree merged;
  fs::path entryDir;
  PackageImports packages;
  fs::path dependency(fs::path dir, Text name) {
    if (packages.empty()) {
      packages =
          resolvePackages(entryDir, PackageMode::Import, &merged.consulted);
      // Only the root package has a lockfile that affects resolution.
      for (auto &[dir, edges] : packages) {
        merged.addInput((dir / "alloy.json").string());
        if (fs::exists(dir / "alloy.lock"))
          merged.addInput((dir / "alloy.lock").string());
      }
    }
    while (!packages.contains(dir) && dir.has_relative_path())
      dir = dir.parent_path();
    if (!packages.contains(dir) || !packages.at(dir).contains(name))
      throw std::runtime_error("undeclared package dependency @" +
                               std::string(name));
    return packages.at(dir).find(name)->second;
  }
  std::vector<Id> items;
  unsigned modules = 0;
  void visit(Tree tree, fs::path path) {
    active.insert(path);
    for (Id id : tree.nodes[tree.root].children) {
      auto &n = tree.nodes[id];
      if (n.kind != "import" && n.kind != "c-import")
        continue;
      auto name = n.value.substr(1, n.value.size() - 2);
      if (name.empty() || name.contains('\\') || name.contains('\0')) {
        diag.error(n.span, "expected a plain import path");
        return;
      }
      std::error_code ec;
      fs::path file;
      if (n.kind == "import" && name.starts_with("@std/")) {
        auto folder = sharedFolder("std");
        if (folder.empty()) {
          diag.error(n.span, "cannot find the standard library");
          return;
        }
        auto inside = fs::path(folder) / name.substr(5);
        merged.consulted.push_back(inside.string());
        std::error_code outside;
        auto root = fs::canonical(folder, outside);
        file = fs::canonical(inside, ec);
        if (!ec && !outside &&
            std::ranges::mismatch(root, file).in1 != root.end()) {
          diag.error(n.span, "the import leaves the standard library");
          return;
        }
      } else if (n.kind == "import" && name.starts_with('@')) {
        try {
          file = dependency(path.parent_path(), name.substr(1));
        } catch (const std::runtime_error &error) {
          diag.error(n.span, error.what());
          return;
        }
      } else {
        merged.consulted.push_back((path.parent_path() / name).string());
        file = fs::canonical(path.parent_path() / name, ec);
      }
      if (ec || !fs::is_regular_file(file, ec)) {
        diag.error(n.span, "cannot read import " + std::string(name));
        return;
      }
      if (active.contains(file)) {
        diag.error(n.span, "cyclic import");
        return;
      }
      if (loaded.contains(file))
        continue;
      if (active.size() >= 64) {
        diag.error(n.span, "import nesting limit exceeded");
        return;
      }
      std::unique_ptr<llvm::MemoryBuffer> buffer;
      if (n.kind == "c-import")
        buffer = header(file, target, n.span, diag, merged);
      else if (diag.documents && diag.documents->contains(file.string()))
        buffer = llvm::MemoryBuffer::getMemBufferCopy(
            diag.documents->at(file.string()), file.string());
      else {
        auto input = llvm::MemoryBuffer::getFile(file.string());
        if (!input) {
          diag.error(n.span, input.getError().message());
          return;
        }
        buffer = std::move(*input);
      }
      if (n.kind == "import")
        merged.addInput(file.string());
      if (diag.errors)
        return;
      Text input = buffer->getBuffer();
      diag.source.AddNewSourceBuffer(
          std::move(buffer), llvm::SMLoc::getFromPointer(n.span.data()));
      auto tokens = lex(input, diag);
      if (diag.errors)
        return;
      auto sub = parse(tokens, diag);
      if (diag.errors)
        return;
      visit(std::move(sub), file);
      if (diag.errors)
        return;
    }
    active.erase(path);
    loaded.insert(path);
    // Preserve postorder node IDs within each module. Every span stays in
    // its own SourceMgr buffer, so diagnostics point at the imported file.
    Id base = merged.nodes.size();
    ++modules;
    for (Id child : tree.nodes[tree.root].children)
      if (tree.nodes[child].kind != "import" &&
          tree.nodes[child].kind != "c-import")
        items.push_back(base + child);
    for (auto &n : tree.nodes) {
      for (auto &child : n.children)
        child += base;
      n.module = modules;
      merged.nodes.push_back(std::move(n));
    }
  }

public:
  Loader(Diagnostics &diag, Target target) : diag(diag), target(target) {}
  Tree load(Tree tree, Text path) {
    auto span = tree.nodes[tree.root].span;
    std::error_code ec;
    auto file = fs::weakly_canonical(fs::absolute(path, ec), ec);
    entryDir = file.parent_path();
    if (path != "-") {
      merged.addInput(file.string());
      merged.consulted.push_back(fs::absolute(path, ec).string());
    }
    visit(std::move(tree), file);
    merged.root = merged.nodes.size();
    merged.nodes.push_back({"module", {}, span, std::move(items)});
    return std::move(merged);
  }
};
} // namespace
Tree loadImports(Tree tree, Text path, Target target, Diagnostics &diag) {
  return Loader(diag, target).load(std::move(tree), path);
}
} // namespace alloy
