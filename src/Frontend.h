#pragma once
#include <cstdint>
#include <functional>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

namespace llvm {
class Module;
}
namespace alloy {
using Text = std::string_view;

// All slices point into a single immutable SourceMgr buffer.
struct Diagnostics {
  llvm::SourceMgr &source;
  unsigned errors = 0;
  const std::map<std::string, std::string> *documents = nullptr;
  bool silent = false;
  // Generators can read only `documents`, by name, and no files.
  bool isolated = false;
  size_t generatorSteps = 2000000;
  // Where generated source came from. Inputs map copied bytes to the file
  // they were read from. Parts hold the generation site of each declaration,
  // innermost call first.
  struct Generated {
    struct Input {
      size_t at, size;
      const char *from;
    };
    struct Part {
      size_t at;
      std::vector<Text> sites;
    };
    Text text;
    std::vector<Input> inputs = {};
    std::vector<Part> parts = {};
  };
  std::map<const char *, Generated, std::less<>> generated = {};
  // Other spellings of names in the source. Messages about one of them point
  // to the original.
  struct Renamed {
    std::string text;
    Text original;
  };
  std::map<const char *, std::unique_ptr<Renamed>, std::less<>> renamed = {};
  Text rename(Text original, std::string text);
  Text original(Text name) const;
  void error(Text span, const llvm::Twine &message);
  void note(const char *at, const llvm::Twine &message);
  void previous(Text span);

private:
  void explain(Text span);
};

enum class Kind {
  Name,
  Keyword,
  Integer,
  Float,
  String,
  Directive,
  Symbol,
  Comment,
  End
};
struct Token {
  Kind kind;
  Text text;
};
bool isIdentifier(Text text);
// Whether the text has the form of a name in C, which may be a keyword.
bool isCName(Text text);
std::string decodeString(Text literal);
// Comments become tokens only on request, since the parser has no use for them.
std::vector<Token> lex(Text input, Diagnostics &diag, bool comments = false);
// Both work on one file without its imports. Nothing is returned if the file
// has errors, which are reported.
std::optional<std::string> format(Text input, Diagnostics &diag);
// Joins tokens on one line with the usual spacing.
std::string
joinTokens(const std::vector<Token> &tokens,
           llvm::function_ref<std::string(const Token &, size_t)> write);
int formatFiles(const std::vector<std::string> &paths, bool check);

using Id = size_t;
struct Node {
  Text kind;
  Text value;
  Text span;
  std::vector<Id> children;
  bool reflected = false;
  bool opaque = false;
  bool async = false;
  // A global symbol that C and startup code can call, see #export.
  bool exported = false;
  // An #interrupt that a critical section does not delay.
  bool urgent = false;
  // A trait or generic function that only #unsafe code can call.
  bool unsafe = false;
  // From a module whose object is linked separately, see Scope.
  bool elsewhere = false;
  // The linker's name of an exported function that Alloy knows by another one.
  Text symbol = {};
  // Source file the code was written in, numbered while merging imports.
  unsigned module = 0;
};
// What the names in a file stand for, if it or its importer uses `#import
// name`. Such a module has names of its own: its `twice` becomes
// `angles.twice`.
struct Scope {
  // Goes before each name that the file declares. Empty for files that are
  // compiled as part of the program.
  std::string prefix;
  // Goes before names that only generated code can declare, if any does.
  std::optional<std::string> generated;
  // Names of modules, as in `angles.twice`.
  std::set<std::string, std::less<>> modules;
  std::map<std::string, std::string, std::less<>> names;
  // Modules in which a generator can declare more names, and their prefix.
  std::map<std::string, std::string, std::less<>> open;
  bool elsewhere = false;
};
// What the C headers of a module make of a name.
struct Macro {
  enum Kind { Unimported, Undefined, Function, Other, Integer } kind;
  // The value of an integer. Negative ones are sign-extended to 64 bits.
  uint64_t bits = 0;
  bool negative = false;
  // This is no macro but a member of an enum.
  bool enumerator = false;
  // Why it has no single meaning, if two headers disagree.
  std::string conflict = {};
  std::string text() const {
    return negative ? std::to_string(static_cast<int64_t>(bits))
                    : std::to_string(bits);
  }
  bool operator==(const Macro &) const = default;
};
struct Tree {
  std::vector<Node> nodes;
  Id root;
  // Files that determined this tree, in the order they were first read.
  std::vector<std::string> inputs = {};
  // Paths whose absence or symlink target affected the result as well.
  std::vector<std::string> consulted = {};
  // Why these lists may be incomplete.
  std::string untracked = {};
  // Mistakes in generic code without an instance. Expansion drops that code,
  // so it finds them, and check() reports them.
  struct Problem {
    Text span;
    std::string message;
  };
  std::vector<Problem> problems = {};
  // Other names that C typedefs give imported structs, and the name of each
  // struct. Uses of them name the struct itself.
  std::map<std::string, Text, std::less<>> aliases = {};
  // Names that C headers declare but Alloy cannot import, and why. Using one
  // is an error.
  std::map<std::string, std::string, std::less<>> unavailable = {};
  // What names mean in modules that use `#import name`, by module number.
  std::map<unsigned, std::shared_ptr<const Scope>> scopes = {};
  // Compile what belongs to other objects as well, since a test has only one.
  bool whole = false;
  // Looks up a macro in the headers that a module imports itself. Empty if
  // the program imports none.
  std::function<Macro(unsigned module, Text name)> macro = {};
  // What the headers of #c_import declare, for pairPrototypes.
  struct Headers {
    // The #c_import of each module that is a header, and which of these
    // headers belong to the system.
    std::map<unsigned, Text> sites;
    std::set<unsigned> system;
    // Functions that cannot be imported.
    std::set<std::string, std::less<>> missing, systemMissing;
  } headers = {};
  void addInput(const std::string &path);
  void dump() const;
};
// Generated code has the scope of the file that its generator is in.
Tree parse(const std::vector<Token> &tokens, Diagnostics &diag,
           const Scope *scope = nullptr);
// Indexed by syntax node. Functions carry their result type, names their
// resolved declaration, and scalar expressions their canonical type.
inline bool dynamicRef(Text name) {
  return name == "&dyn" || name == "&mut dyn";
}
struct Shape {
  Text name;
  Id element = 0;
  uint64_t length = 0;
  bool soa = false;
  Text trait = {};
  auto operator<=>(const Shape &) const = default;
};
// Spells a structural type the way the source does.
std::string displayType(const std::vector<Shape> &shapes, Id type);
// What code is for: a family of cores, which gives the triple, and the
// options of the exact core.
struct Target {
  enum Kind {
    Host,
    CortexM33,
    CortexM23,
    CortexM4,
    CortexM3,
    CortexM0,
    RV32IM
  };
  Kind kind = Host;
  // --float-abi=hard: floating-point values pass in FPU registers.
  bool hardFloat = false;
  // Clang's -mcpu, with extensions as in cortex-m33+nodsp. Arm only.
  std::string cpu;
  // --basepri: critical sections delay interrupts of this priority value and
  // above, which are less urgent. Zero delays all of them with PRIMASK.
  unsigned basepri = 0;
  Target() = default;
  Target(Kind kind) : kind(kind) {}
  bool operator==(Kind other) const { return kind == other; }
  bool operator==(const Target &) const = default;
};
inline bool hardFloat(const Target &target) { return target.hardFloat; }
inline bool cortexM(const Target &target) {
  return target == Target::CortexM0 || target == Target::CortexM3 ||
         target == Target::CortexM23 || target == Target::CortexM4 ||
         target == Target::CortexM33;
}
// The core that --cpu names when it is not given, which runs on every core of
// the family. A board knows its core.
std::string defaultCpu(Target::Kind kind, llvm::StringRef board = {});
// Checks a --cpu value against the family of the target, and stores it. The
// error says what is wrong, or is empty.
std::string selectCpu(Target &target, llvm::StringRef cpu);
int languageServer(Target target, std::vector<std::string> cOptions);
struct Variant {
  uint64_t tag;
  Id payload = 0;
};
struct Register {
  uint64_t address;
  Text access;
};
struct TypeLayout {
  std::string name;
  uint64_t size = 0, alignment = 0;
};
// A value computed by #run. Aggregates hold their elements or fields in order,
// also for #soa arrays. A variant holds its tag and at most one payload.
struct Folded {
  enum Form { Scalar, Aggregate, Variant } form = Scalar;
  llvm::APInt number;
  std::vector<Folded> items = {};
};
// Part of an unsigned integer, as in x.u8[2] or x.bits[4..12]. Counts from the
// least significant bit.
struct Part {
  // Width in bits. An index selects one of several parts of this width.
  unsigned width;
  // The lowest bit of a constant range. Unused for an index.
  unsigned first = 0;
};
struct CompileCache;
struct Analysis {
  CompileCache *cache = nullptr;
  // Serial number of the debug probe for tests on a board, if one was chosen.
  Text probe;
  Text optimization;
  bool debug = false;
  // A relocatable object rather than a program. On the host it is
  // position-independent, for shared libraries as well as programs.
  bool object = false;
  std::vector<TypeLayout> layouts;
  std::map<Id, uint64_t> offsets, discriminants;
  std::map<Text, Id> namedTypes;
  std::map<Id, std::string> fieldTypes;
  std::map<Id, Register> registers;
  std::map<Id, unsigned> interrupts;
  // Handlers that a critical section does not delay, and the other ones that
  // can reach a section.
  std::set<Id> urgent, sectioned;
  std::map<Id, uint32_t> shared;
  std::set<Id> events;
  // Task slots of the executor, and the async functions that can fill them.
  unsigned capacity = 0;
  // The declaration, which can be in a module with an object of its own.
  Id executor = 0;
  std::set<Id> spawned;
  // Interned type names outlive the checker. Values point to the first use
  // for diagnostics, since the generated spelling has no source location.
  std::map<std::string, Id, std::less<>> applied;
  std::map<Id, Id> propagatedErrors;
  std::map<Text, std::map<Text, Variant>> sums;
  // Constructor expressions and match arms use the same resolved tag.
  std::map<Id, Variant> cases;
  // A conversion selects a table. A method call selects a slot in it.
  using Table = std::pair<Text, Text>;
  std::map<Table, std::vector<Id>> vtables;
  std::map<Id, Table> objects;
  std::map<Id, unsigned> dynamicCalls;
  // Calls through a function pointer, which is their first child.
  std::set<Id> pointerCalls;
  Target target = Target::Host;
  unsigned pointerBits() const {
    return target == Target::Host ? sizeof(void *) * 8 : 32;
  }
  // Custom drop functions and the transitive set of owning aggregates.
  std::map<Text, Id> destructors;
  std::set<Text> owning;
  std::set<Id> moves;
  bool needsDrop(Id t) const {
    if (owning.empty())
      return false;
    while (shapes[t].name == "[]<fixed>")
      t = shapes[t].element;
    return owning.contains(shapes[t].name);
  }
  std::vector<Shape> shapes;
  std::vector<Id> typeIds;
  std::map<Text, Id> records;
  std::map<Text, unsigned> enumWidths;
  // Non-contiguous row expressions map to the index that selects the row.
  std::map<Id, Id> soaRows;
  // Index and slice expressions that select part of an integer. The integer
  // is the operand of their first child, a member like x.u8.
  std::map<Id, Part> parts;
  std::vector<Text> types;
  std::vector<Id> declarations;
  std::vector<Id> tests;
  std::vector<std::string> linkInputs;
  // The -I and -D options of #c_import, which C drivers get as well.
  std::vector<std::string> cOptions;
  std::map<Id, uint64_t> computed;
  std::map<Id, std::vector<uint64_t>> tables;
  // Results other than scalars and flat arrays of them.
  std::map<Id, Folded> statics;
  // Expressions of constants alone, which module storage can hold.
  std::set<Id> constants;
  // Borrows of a trait object, as in &mut *object.
  std::set<Id> reborrows;
  // Function types by their spelling, with the parameter types and then the
  // result type.
  std::map<std::string, std::vector<Id>, std::less<>> signatures;
  // Expressions like &name that give the address of a function.
  std::map<Id, Id> addresses;
};
// Whether an array repeats a variant without payload, at any depth.
inline bool repeatsVariant(const std::vector<Node> &nodes, const Analysis &a,
                           Id id) {
  while (nodes[id].kind == "repeat") {
    id = nodes[id].children.front();
    if (a.cases.contains(id))
      return true;
  }
  return false;
}
// The value of a constant expression that can size an array. Computes with 64
// bits and gives up on negative values. Asks `name` for the value of a name.
std::optional<uint64_t>
constantLength(const std::vector<Node> &nodes, Id id,
               llvm::function_ref<std::optional<uint64_t>(Id, unsigned)> name,
               unsigned depth = 0);
// The largest value that `narrow` accepts, for a comparison without sign. That
// also rejects negative values, except between signed integers.
inline llvm::APInt narrowLimit(Text from, unsigned width, Text to,
                               unsigned bits) {
  bits -= to.starts_with('i');
  return llvm::APInt::getLowBitsSet(
      width, std::min(bits, width - from.starts_with('i')));
}
// The integer that a C compiler for the target uses for `long`, or the name
// itself if it is another one.
inline Text sizedType(Text name, Target target) {
  bool wide = target == Target::Host && sizeof(long) == 8;
  if (name == "c_long")
    return wide ? "i64" : "i32";
  if (name == "c_ulong")
    return wide ? "u64" : "u32";
  return name;
}
// Whether a `while` only ends by leaving the function: its condition is the
// literal true, and no break belongs to it.
bool endless(const std::vector<Node> &nodes, Id loop);
void checkBorrows(const Tree &tree, const Analysis &analysis,
                  Diagnostics &diag);
void dropTargets(const Tree &tree, const Analysis &a, Id type,
                 std::set<Id> &out);
void callTargets(const Tree &tree, const Analysis &a, Id id, std::set<Id> &out);
void checkTasks(const Tree &tree, Analysis &analysis, Diagnostics &diag);
void checkElsewhere(const Tree &tree, const Analysis &analysis,
                    Diagnostics &diag);
void checkOwnership(const Tree &tree, Analysis &analysis, Diagnostics &diag);
Analysis probeCalls(const Tree &, Diagnostics &, Target);
Analysis inspectTypes(const Tree &, Diagnostics &, Target);
void measureTypes(const Tree &, Analysis &, Diagnostics &);
void reflect(const Tree &tree, Analysis &analysis, Diagnostics &diag);
void evaluate(const Tree &tree, Analysis &analysis, Diagnostics &diag);
struct BuildStep {
  Text action, span;
  std::vector<std::string> args;
};
struct Budget {
  std::optional<uint64_t> image, flash, ram, stack, tasks;
  bool enabled() const { return image || flash || ram; }
};
bool reportSize(Text path, Text name, const Budget &limits);
struct StackOptions {
  // Bounds supplied by the user, each covering a function and its callees.
  std::map<std::string, uint64_t> assumed;
  std::optional<uint64_t> nesting;
  bool functions = false;
};
// Writes a JSON report as well, unless its path is empty.
bool reportStack(Text path, Text name, const Budget &limits,
                 const StackOptions &options, const std::string &json);
struct ProjectOptions {
  Budget budget;
  Text optimization;
  bool size = false, stack = false;
  StackOptions stackOptions;
  Text board, probe;
  bool debug = false, flash = false;
  bool cache = true, explainCache = false;
};
struct BuildPlan {
  Text board;
  std::vector<BuildStep> steps;
};
Text targetName(const Target &target);
// The CPU that Clang compiles for, as in -mcpu=cortex-m4.
std::string targetCpu(const Target &target);
std::vector<std::string> compilerOptions(std::string clang, Text optimization,
                                         bool debug, Target target);
// Additions to an image: C, assembly, objects, archives and directories with
// headers.
bool isImageInput(const std::string &path);
// The command that compiles or assembles a file for an embedded target, up to
// the name of the output. Empty for objects and archives.
std::vector<std::string> inputCommand(const std::string &source,
                                      const std::vector<std::string> &inputs,
                                      Text optimization, bool debug,
                                      Target target);
// Finds a program of LLVM. Copies that came with this compiler match its
// version and come before others on PATH.
llvm::ErrorOr<std::string> findTool(llvm::StringRef name);
// A folder of the source tree that is installed in share/alloy, such as std,
// or an empty path.
std::string sharedFolder(llvm::StringRef name);
// Builds the helpers of compiler-rt, such as __aeabi_uidiv, as an archive.
int buildRuntime(Target target, const std::string &output);
// Returns 0 or 1. With `quiet`, also tells whether the tool printed nothing.
int runTool(const std::vector<std::string> &command, bool *quiet = nullptr);
// Clang marks every ELF object with an empty .note.GNU-stack, which GCC leaves
// out for bare metal. When objects of both meet, GNU ld warns of each one
// without it and makes the stack of the image executable. Alloy removes it from
// what it builds for a microcontroller, whose stack has no such permissions.
llvm::Error removeStackNote(llvm::StringRef path);
void runGenerators(Tree &tree, Diagnostics &diag, Target target,
                   BuildPlan *plan = nullptr);
int project(Tree &tree, Diagnostics &diag, Target target, Text path,
            const char *argv0, ProjectOptions options);
Tree expand(Tree tree, Diagnostics &diag, Target target);
// `cOptions` are -I and -D options for the headers of #c_import, with absolute
// directories.
Tree loadImports(Tree tree, Text path, Target target, Diagnostics &diag,
                 const std::vector<std::string> &cOptions = {});
// An Alloy function that a C header declares takes the place of the prototype,
// and the checker compares the two. Does so for the functions among `items`
// from the node `first` on, as generated ones come later.
void pairPrototypes(Tree &tree, std::vector<Id> &items, Id first,
                    Diagnostics &diag);
// The files that `tree` imports by name, and their imports in turn, as far as
// the program needs an object of them. Leaves out files that belong to the
// program or to another module in the list. Does not read C headers.
std::vector<std::string> separateModules(Tree tree, Text path, Target target,
                                         Diagnostics &diag);
// Makes uses of a C typedef name the name of its struct.
void resolveAliases(Tree &tree);
// The builtins whose names a program can use for its own functions: copy,
// leading_zeros and the roundings trunc, floor, ceil and round.
bool isBuiltin(Text name);
// Makes trunc(x) a call again if the program declares a trunc of its own, and
// likewise for the other builtins.
void preferDeclared(Tree &tree);
Analysis check(const Tree &tree, Diagnostics &diag, Target target);
// Rules have stable names. Only code written in the file itself is examined,
// and only if the program instantiates it.
struct Finding {
  Text rule, span;
  std::string message;
};
enum class Severity { Allow, Warning, Error };
inline constexpr Text lintRules[] = {"redundant-mut", "unreachable-code",
                                     "unused-local"};
std::vector<Finding> lint(const std::vector<Token> &tokens, const Tree &tree,
                          const Analysis &analysis);
int lintFiles(const std::vector<std::string> &paths, Target target,
              const std::map<Text, Severity> &levels,
              const std::vector<std::string> &cOptions);
bool isBuildScript(Text path);
// Writes one HTML page per file and an index.
int documentFiles(const std::vector<std::string> &paths, Target target,
                  const std::string &output,
                  const std::vector<std::string> &cOptions);
// Produces a verified LLVM module for the program, or for one of its tests.
bool lower(const Tree &tree, const Analysis &analysis, Diagnostics &diag,
           Id test, std::string &code);
// Improves the checks in optimized code. False if the module is not valid.
bool tune(llvm::Module &module, const Target &target);
// Compiles a module with Clang, or runs it as a test with lli.
int execute(llvm::Module &module, const Analysis &analysis, bool testing,
            Text output);
// The object of one test for a board. A failing check reports the number of
// its message. A test that only works on the host gives a reason instead.
struct BoardTest {
  int status = 0;
  std::vector<std::string> messages = {};
  std::string skipped = {};
};
int testOnBoard(const Analysis &analysis, const std::vector<Text> &names,
                llvm::function_ref<BoardTest(size_t, Text)> compile);
int generate(const Tree &tree, const Analysis &analysis, Diagnostics &diag,
             Text mode, Text output);
} // namespace alloy
