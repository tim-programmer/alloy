#pragma once
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>
#include <string_view>
#include <vector>

namespace alloy {
using Text = std::string_view;

// All slices point into a single immutable SourceMgr buffer.
struct Diagnostics {
  llvm::SourceMgr &source;
  unsigned errors = 0;
  void error(Text span, const llvm::Twine &message) {
    if (++errors > 20)
      return;
    auto start = llvm::SMLoc::getFromPointer(span.data());
    auto end = llvm::SMLoc::getFromPointer(span.data() + span.size());
    source.PrintMessage(llvm::errs(), start, llvm::SourceMgr::DK_Error, message,
                        {llvm::SMRange(start, end)}, {}, false);
  }
};

enum class Kind {
  Name,
  Keyword,
  Integer,
  Float,
  String,
  Directive,
  Symbol,
  End
};
struct Token {
  Kind kind;
  Text text;
};
std::vector<Token> lex(Text input, Diagnostics &diag);

using Id = size_t;
struct Node {
  Text kind;
  Text value;
  Text span;
  std::vector<Id> children;
};
struct Tree {
  std::vector<Node> nodes;
  Id root;
  void dump() const;
};
Tree parse(const std::vector<Token> &tokens, Diagnostics &diag);
// Indexed by syntax node. Functions carry their result type, names their
// resolved declaration, and scalar expressions their canonical type.
struct Analysis {
  std::vector<Text> types;
  std::vector<Id> declarations;
  std::vector<Id> tests;
};
Analysis check(const Tree &tree, Diagnostics &diag);
int generate(const Tree &tree, const Analysis &analysis, Diagnostics &diag,
             Text mode, Text output);
} // namespace alloy
