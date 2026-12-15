// Fuzz targets for the compiler stages. FUZZ_STAGE selects one. Programs are
// checked and lowered to verified LLVM modules, but never compiled or run.
// Nothing here reads a file, apart from the SVD library at the start.
#include "../src/Frontend.h"
#include <algorithm>
#include <cstdlib>
#include <llvm/Support/MemoryBuffer.h>
#include <random>

using namespace alloy;
extern "C" size_t LLVMFuzzerMutate(uint8_t *data, size_t size, size_t max);

namespace alloy {
// Replaces src/Run.cpp, src/Board.cpp and src/Imports.cpp. Reaching one of
// these is a bug in its own right.
int execute(llvm::Module &, const Analysis &, bool, Text) { std::abort(); }
int runTool(const std::vector<std::string> &, bool *) { std::abort(); }
int testOnBoard(const Analysis &, const std::vector<Text> &,
                llvm::function_ref<BoardTest(size_t, Text)>) {
  std::abort();
}
std::vector<std::string> compilerOptions(std::string, Text, bool, Target) {
  std::abort();
}
Tree loadImports(Tree, Text, Target, Diagnostics &,
                 const std::vector<std::string> &) {
  std::abort();
}
} // namespace alloy

namespace {
enum Stage { Lexing, Parsing, Generating, Documents, Checking, Lowering };
constexpr Stage stage = FUZZ_STAGE;

[[noreturn]] void violated(Text property, Text detail = {}) {
  llvm::errs() << "PROPERTY VIOLATED: " << property << "\n" << detail << "\n";
  llvm::errs().flush();
  std::abort();
}
void expect(bool ok, Text property, Text detail = {}) {
  if (!ok)
    violated(property, detail);
}

// One compilation with its messages instead of printed ones.
struct Run {
  llvm::SourceMgr source;
  Diagnostics diag{source};
  std::vector<std::string> messages, texts;
  Text input;
  std::vector<Token> tokens;
  Tree tree;
  Analysis analysis;

  Run(Text text, const std::map<std::string, std::string> *documents) {
    source.setDiagHandler(
        [](const llvm::SMDiagnostic &d, void *self) {
          auto &run = *static_cast<Run *>(self);
          auto text = std::to_string(d.getKind()) + " " + d.getMessage().str();
          run.messages.push_back(d.getFilename().str() + ":" +
                                 std::to_string(d.getLineNo()) + ":" +
                                 std::to_string(d.getColumnNo()) + ": " + text);
          run.texts.push_back(std::move(text));
        },
        this);
    diag.isolated = true;
    diag.generatorSteps = 50000;
    diag.documents = documents;
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(
        llvm::StringRef(text.data(), text.size()), "input.alloy");
    input = buffer->getBuffer();
    source.AddNewSourceBuffer(std::move(buffer), {});
  }
  // Every rejected program has to say why.
  bool ok() const {
    expect(!diag.errors ==
               std::ranges::none_of(texts, [](auto &t) { return t[0] == '0'; }),
           "errors are reported");
    return !diag.errors;
  }
  bool syntax() {
    tokens = lex(input, diag);
    if (!ok())
      return false;
    tree = parse(tokens, diag);
    return ok();
  }
  // Imports need files, so programs with imports stop after parsing.
  bool imports() const {
    return std::ranges::any_of(tree.nodes[tree.root].children, [&](Id id) {
      auto kind = tree.nodes[id].kind;
      return kind == "import" || kind == "c-import";
    });
  }
  bool check(Target target) {
    if (!syntax() || imports())
      return false;
    tree = expand(std::move(tree), diag, target);
    if (!ok())
      return false;
    analysis = alloy::check(tree, diag, target);
    return ok();
  }
};

std::string join(const std::vector<std::string> &lines) {
  std::string out;
  for (auto &line : lines)
    out += line + "\n";
  return out;
}
std::string dump(const Tree &tree) {
  std::string out;
  std::vector<std::pair<Id, size_t>> stack{{tree.root, 0}};
  while (!stack.empty()) {
    auto &[id, next] = stack.back();
    auto &n = tree.nodes[id];
    if (!next)
      (out += "(") += std::string(n.kind) + " " + std::string(n.value);
    if (next < n.children.size())
      stack.emplace_back(n.children[next++], 0);
    else {
      out += ")";
      stack.pop_back();
    }
  }
  return out;
}

void fuzzLexer(Text text) {
  Run plain(text, nullptr), full(text, nullptr);
  plain.tokens = lex(plain.input, plain.diag);
  full.tokens = lex(full.input, full.diag, true);
  expect(plain.messages == full.messages, "comments do not change messages");
  if (!plain.ok())
    return;
  auto at = full.input.data(), end = at + full.input.size();
  for (auto &t : full.tokens) {
    expect(t.text.data() >= at && t.text.data() + t.text.size() <= end,
           "tokens are ordered and inside the input");
    at = t.text.data() + t.text.size();
    if (t.kind == Kind::String)
      decodeString(t.text);
  }
  expect(full.tokens.back().kind == Kind::End, "tokens end with a marker");
  std::erase_if(full.tokens, [](auto &t) { return t.kind == Kind::Comment; });
  expect(std::ranges::equal(plain.tokens, full.tokens,
                            [](auto &a, auto &b) {
                              return a.kind == b.kind && a.text == b.text;
                            }),
         "comments do not change tokens");
}

// Returns the formatted program, if it has no syntax errors.
std::optional<std::string> fuzzParser(Text text) {
  Run first(text, nullptr), second(text, nullptr), formatter(text, nullptr);
  bool valid = first.syntax();
  second.syntax();
  expect(first.messages == second.messages, "messages are deterministic");
  auto out = format(formatter.input, formatter.diag);
  expect(out.has_value() == valid, "the formatter accepts all valid syntax",
         join(formatter.messages));
  if (!valid)
    return {};
  Run again(*out, nullptr), reparsed(*out, nullptr);
  auto twice = format(again.input, again.diag);
  expect(twice == out, "formatting is idempotent",
         *out + "\n---\n" + twice.value_or("rejected"));
  expect(reparsed.syntax() && dump(reparsed.tree) == dump(first.tree),
         "formatting keeps the syntax tree", *out);
  return out;
}

void fuzzGenerator(Text text,
                   const std::map<std::string, std::string> *documents) {
  std::vector<std::string> results;
  for (int i = 0; i < 2; ++i) {
    Run run(text, documents);
    if (!run.syntax() || run.imports())
      return;
    BuildPlan plan{};
    runGenerators(run.tree, run.diag, Target::CortexM33, &plan);
    auto result = join(run.messages);
    if (run.ok())
      result += dump(run.tree);
    for (auto &step : plan.steps)
      result += std::string(step.action) + join(step.args);
    results.push_back(std::move(result));
  }
  expect(results[0] == results[1], "generators are deterministic",
         results[0] + "\n---\n" + results[1]);
}

std::string library;
void fuzzDocument(Text text) {
  std::map<std::string, std::string> documents{
      {"input.xml", std::string(text)}};
  static const auto walk = library + R"(
#meta walk :: (node, depth) {
    mut count := 1;
    if (depth < 8) {
        for child in xml_children(node, "register") { count += walk(child, depth + 1); }
    }
    return count;
}
#run {
    device := read_xml("input.xml");
    _ := walk(device, 0);
    #insert svd_registers(device, "TIMER0", [], 0);
}
)";
  fuzzGenerator(walk, &documents);
}

// Returns whether the program is worth keeping as a base for others.
bool fuzzCheck(Text text, bool lowering) {
  static const Target targets[] = {Target::Host, Target::CortexM33,
                                   Target::RV32IM};
  auto formatted = lowering ? std::nullopt : fuzzParser(text);
  if (!lowering && !formatted)
    return false;
  bool useful = !lowering;
  for (auto &target : targets) {
    Run first(text, nullptr), second(text, nullptr);
    bool accepted = first.check(target);
    expect(second.check(target) == accepted &&
               first.messages == second.messages,
           "messages are deterministic",
           join(first.messages) + "---\n" + join(second.messages));
    // Generators can read the source text and position of declarations.
    if (formatted && !text.contains("line") && !text.contains("column") &&
        !text.contains("source")) {
      Run run(*formatted, nullptr);
      expect(run.check(target) == accepted && run.texts == first.texts,
             "formatting keeps the meaning",
             join(first.texts) + "---\n" + join(run.texts));
    }
    if (!accepted)
      continue;
    useful = true;
    auto findings = lint(first.tokens, first.tree, first.analysis);
    for (auto &f : findings)
      expect(f.span.data() >= first.input.data() &&
                 f.span.data() <= first.input.data() + first.input.size(),
             "lints point into the file");
    if (!lowering)
      break;
    std::vector<Id> tests{0};
    if (target == Target::Host)
      tests.insert(tests.end(), first.analysis.tests.begin(),
                   first.analysis.tests.end());
    for (auto test : tests) {
      std::string code, again;
      bool done = lower(first.tree, first.analysis, first.diag, test, code);
      expect(done || first.diag.errors, "accepted programs give valid modules");
      // The build cache relies on equal code for equal input.
      bool same = lower(second.tree, second.analysis, second.diag, test, again);
      expect(done == same && code == again, "lowering is deterministic");
    }
  }
  return useful;
}

// Random bytes rarely get past the parser, so most changes work on tokens.
size_t mutateTokens(uint8_t *data, size_t size, size_t max, unsigned seed) {
  std::minstd_rand rng(seed);
  std::string text(reinterpret_cast<char *>(data), size);
  Run run(text, nullptr);
  auto tokens = lex(run.input, run.diag, true);
  if (run.diag.errors || tokens.size() < 3)
    return LLVMFuzzerMutate(data, size, max);
  auto pick = [&] { return rng() % (tokens.size() - 1); };
  auto from = [&](size_t i) -> size_t {
    return tokens[i].text.data() - run.input.data();
  };
  auto to = [&](size_t i) { return from(i) + tokens[i].text.size(); };
  // A range that ends at its own closing bracket is usually still valid.
  auto range = [&] {
    auto a = pick(), b = a;
    int depth = 0;
    for (; b + 1 < tokens.size() - 1; ++b) {
      auto t = tokens[b].text;
      depth += t == "{" || t == "(" || t == "[";
      depth -= t == "}" || t == ")" || t == "]";
      if (depth <= 0 && (t == ";" || t == "}" || t == ")" || rng() % 8 == 0))
        break;
    }
    return std::pair(from(a), to(b));
  };
  static constexpr const char *words[] = {"mut",
                                          "return",
                                          "if",
                                          "else",
                                          "else if",
                                          "narrow(u8,",
                                          "&mut *",
                                          "\"\\xA5\"",
                                          "while",
                                          "true",
                                          "false",
                                          "null",
                                          "struct",
                                          "enum",
                                          "union",
                                          "match",
                                          "defer",
                                          "#unsafe",
                                          "#run",
                                          "critical",
                                          "await",
                                          "until",
                                          "yield",
                                          "&",
                                          "&mut",
                                          "*",
                                          "?",
                                          "..",
                                          "=>",
                                          "u8",
                                          "i64",
                                          "f32",
                                          "usize",
                                          "bool",
                                          "Self",
                                          "dyn",
                                          ".None",
                                          "0",
                                          "1",
                                          "255",
                                          "-1",
                                          "0xFFFFFFFFFFFFFFFF",
                                          "{",
                                          "}",
                                          "(",
                                          ")",
                                          "[",
                                          "]",
                                          ";",
                                          ",",
                                          "_",
                                          "#test",
                                          "#async",
                                          "#soa",
                                          "#insert",
                                          "#opaque",
                                          "break;",
                                          "for (i in 0..n)",
                                          "for (x in &mut a)",
                                          "#exchange(&mut a, b)",
                                          "Pair(u8, 2)",
                                          "#trap(\"x\");",
                                          "continue;"};
  for (unsigned n = 1 + rng() % 3; n; --n) {
    auto [a, b] = range();
    if (b > text.size() || a > b)
      break;
    switch (rng() % 7) {
    case 0:
      text.erase(a, b - a);
      break;
    case 1:
      text.insert(std::min(from(pick()), text.size()),
                  " " + text.substr(a, b - a) + " ");
      break;
    case 2: {
      auto i = pick();
      if (to(i) <= text.size())
        text.replace(from(i), tokens[i].text.size(),
                     words[rng() % std::size(words)]);
      break;
    }
    case 3: {
      // Use some other name or literal of the program.
      auto i = pick(), j = pick();
      for (int k = 0; k < 8 && tokens[i].kind != tokens[j].kind; ++k)
        j = pick();
      if (to(i) <= text.size())
        text.replace(from(i), tokens[i].text.size(),
                     std::string(tokens[j].text));
      break;
    }
    case 5: {
      // Long or deeply nested programs reach the limits of every stage.
      auto piece = text.substr(a, b - a) + " ";
      std::string many;
      for (auto left = std::size_t(2) << rng() % 10;
           left && many.size() + text.size() + piece.size() < max; --left)
        many += piece;
      text.insert(a, many);
      break;
    }
    case 4:
      text.insert(std::min(from(pick()), text.size()),
                  std::string(words[rng() % std::size(words)]) + " ");
      break;
    default: {
      auto [c, d] = range();
      if (b <= c && d <= text.size())
        text = text.substr(0, a) + text.substr(c, d - c) +
               text.substr(b, c - b) + text.substr(a, b - a) + text.substr(d);
    }
    }
  }
  if (text.size() > max)
    text.resize(max);
  std::ranges::copy(text, data);
  return text.size();
}
} // namespace

extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  if (stage == Documents) {
    auto file = llvm::MemoryBuffer::getFile(FUZZ_SVD_LIBRARY);
    if (!file)
      violated("the SVD library is readable", FUZZ_SVD_LIBRARY);
    library = (*file)->getBuffer();
  }
  return 0;
}
extern "C" size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size,
                                          size_t max, unsigned seed) {
  if (stage == Lexing || stage == Documents ||
      seed % (stage < Checking ? 5 : 50) == 0)
    return LLVMFuzzerMutate(data, size, max);
  if (stage == Parsing)
    return mutateTokens(data, size, max, seed / 5);
  // Later stages learn little from yet another syntax error.
  std::vector<uint8_t> base(data, data + size);
  for (unsigned i = 0;; ++i) {
    std::ranges::copy(base, data);
    auto changed = mutateTokens(data, size, max, seed / 5 + i);
    Run run({reinterpret_cast<char *>(data), changed}, nullptr);
    if (i == 20 || run.syntax())
      return changed;
  }
}
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  Text text(reinterpret_cast<const char *>(data), size);
  switch (stage) {
  case Lexing:
    fuzzLexer(text);
    break;
  case Parsing:
    fuzzParser(text);
    break;
  case Generating:
    fuzzGenerator(text, nullptr);
    break;
  case Documents:
    fuzzDocument(text);
    break;
  case Checking:
    return fuzzCheck(text, false) ? 0 : -1;
  case Lowering:
    return fuzzCheck(text, true) ? 0 : -1;
  }
  return 0;
}
