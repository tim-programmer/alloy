#include "Frontend.h"
#include <filesystem>
#include <iostream>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/JSON.h>
#include <set>

namespace alloy {
namespace {
using namespace llvm;
using namespace llvm::json;
using Documents = std::map<std::string, std::string>;

void send(Object message) {
  std::string bytes;
  raw_string_ostream out(bytes);
  out << Value(std::move(message));
  std::cout << "Content-Length: " << bytes.size() << "\r\n\r\n"
            << bytes << std::flush;
}

std::string pathFromURI(StringRef uri) {
  if (!uri.consume_front("file://") || !uri.starts_with("/"))
    return {};
  std::string path;
  while (!uri.empty()) {
    if (uri.front() == '%') {
      unsigned byte;
      if (uri.size() < 3 || uri.substr(1, 2).getAsInteger(16, byte) || !byte)
        return {};
      path.push_back(char(byte));
      uri = uri.drop_front(3);
    } else {
      path.push_back(uri.front());
      uri = uri.drop_front();
    }
  }
  if (!isUTF8(path))
    return {};
  std::error_code ec;
  auto canonical = std::filesystem::weakly_canonical(path, ec);
  return ec ? "" : canonical.string();
}
std::string fileURI(Text path) {
  std::string uri = "file://";
  for (unsigned char c : path) {
    if (isAlnum(c) || Text("/._~-").contains(c))
      uri += char(c);
    else {
      uri += '%';
      uri += hexdigit(c >> 4);
      uri += hexdigit(c & 15);
    }
  }
  return uri;
}
// SourceMgr columns count bytes. LSP positions count UTF-16 code units.
unsigned units(StringRef bytes) {
  unsigned n = 0;
  for (unsigned char c : bytes) {
    if ((c & 0xc0) != 0x80)
      n += c >= 0xf0 ? 2 : 1;
  }
  return n;
}
Object point(unsigned line, unsigned col) {
  return Object{{"line", line}, {"character", col}};
}
Object range(unsigned line, unsigned col, unsigned width) {
  return Object{{"start", point(line, col)}, {"end", point(line, col + width)}};
}
struct Session {
  SourceMgr source;
  Diagnostics diag{source};
  Array diagnostics;
  Tree tree;
  Analysis analysis;
  std::vector<Token> tokens;
  std::string path;
  static void diagnostic(const SMDiagnostic &d, void *opaque) {
    auto &s = *static_cast<Session *>(opaque);
    auto message = d.getMessage().str();
    unsigned line = 0, col = 0;
    if (d.getFilename() == s.path) {
      line = std::max(1, d.getLineNo()) - 1;
      col = units(d.getLineContents().take_front(std::max(0, d.getColumnNo())));
    } else {
      message = d.getFilename().str() + ":" + std::to_string(d.getLineNo()) +
                ": " + message;
    }
    s.diagnostics.push_back(
        Object{{"range", range(line, col, 0)},
               {"source", "alloy"},
               {"severity", d.getKind() == SourceMgr::DK_Error  ? 1
                            : d.getKind() == SourceMgr::DK_Note ? 3
                                                                : 2},
               {"message", fixUTF8(message)}});
  }
  Session(const Documents &docs, std::string file, Target target)
      : path(std::move(file)) {
    source.setDiagHandler(diagnostic, this);
    diag.documents = &docs;
    auto buffer = MemoryBuffer::getMemBufferCopy(docs.at(path), path);
    Text text = buffer->getBuffer();
    source.AddNewSourceBuffer(std::move(buffer), {});
    tokens = lex(text, diag);
    if (diag.errors)
      return;
    tree = parse(tokens, diag);
    if (diag.errors)
      return;
    tree = loadImports(std::move(tree), path, target, diag);
    if (diag.errors)
      return;
    if (isBuildScript(path)) {
      BuildPlan plan{};
      runGenerators(tree, diag, target, &plan);
      return;
    }
    // Expansion consumes trait declarations. Keep their names for navigation.
    std::vector<Node> traits;
    for (auto id : tree.nodes[tree.root].children)
      if (tree.nodes[id].kind == "trait") {
        auto &n = tree.nodes[id];
        traits.push_back({"trait", n.value, n.span, {}});
      }
    tree = expand(std::move(tree), diag, target);
    if (!diag.errors)
      analysis = check(tree, diag, target);
    if (!diag.errors)
      for (auto &f : lint(tokens, tree, analysis)) {
        Object item{{"range", wordRange(f.span, 1)},
                    {"source", "alloy"},
                    {"severity", 2},
                    {"code", f.rule.data()},
                    {"message", f.message}};
        // Editors can fade out what has no effect.
        if (f.rule != "redundant-mut")
          item["tags"] = Array{1};
        diagnostics.push_back(std::move(item));
      }
    tree.nodes.insert(tree.nodes.end(), traits.begin(), traits.end());
  }

  unsigned buffer(Text word) {
    if (word.empty())
      return 0;
    return source.FindBufferContainingLoc(SMLoc::getFromPointer(word.data()));
  }
  Object wordRange(Text word, unsigned id) {
    auto [line, col] =
        source.getLineAndColumn(SMLoc::getFromPointer(word.data()), id);
    auto before = StringRef(word.data() - (col - 1), col - 1);
    return range(line - 1, units(before), units(StringRef(word)));
  }
  static int kind(Text k) {
    if (k == "function" || k == "prototype")
      return 12;
    if (k == "trait")
      return 11;
    if (k == "struct")
      return 23;
    if (k == "enum" || k == "union")
      return 10;
    if (k == "constant")
      return 14;
    if (k == "binding" || k == "mut" || k == "item" || k == "param" ||
        k == "mut-param" || k == "shared" || k == "protected" ||
        k == "register" || k == "event")
      return 13;
    return 0;
  }
  std::string detail(Id id) {
    auto &n = tree.nodes[id];
    if (n.kind == "function" || n.kind == "prototype")
      return fixUTF8(StringRef(n.span.substr(0, n.span.find('{'))).trim());
    std::string result(n.value);
    if (id < analysis.types.size() && !analysis.types[id].empty())
      result += ": " + std::string(analysis.types[id]);
    else
      result += " (" + std::string(n.kind) + ")";
    return result;
  }
  Value query(StringRef method, const Object &params) {
    Array list;
    if (method == "textDocument/documentSymbol") {
      for (auto &n : tree.nodes) {
        int k = kind(n.kind);
        if (!k || k == 13 || buffer(n.value) != 1)
          continue;
        list.push_back(Object{{"name", std::string(n.value)},
                              {"kind", k},
                              {"range", wordRange(n.value, 1)},
                              {"selectionRange", wordRange(n.value, 1)}});
      }
      return list;
    }
    auto pos = params.getObject("position");
    if (!pos)
      return nullptr;
    auto line = pos->getInteger("line").value_or(-1),
         col = pos->getInteger("character").value_or(-1);
    if (line < 0 || col < 0)
      return nullptr;
    auto text = source.getMemoryBuffer(1)->getBuffer();
    for (; line; --line) {
      auto nl = text.find('\n');
      if (nl == StringRef::npos)
        return nullptr;
      text = text.drop_front(nl + 1);
    }
    text = text.split('\n').first;
    size_t offset = 0;
    while (offset < text.size() && col > 0) {
      col -= (unsigned char)text[offset] >= 0xf0 ? 2 : 1;
      ++offset;
      while (offset < text.size() && (text[offset] & 0xc0) == 0x80)
        ++offset;
    }
    auto cursor = text.data() + offset;
    if (method == "textDocument/completion") {
      std::set<Text> labels;
      auto add = [&](Text label, int k, std::string info) {
        if (label.empty() || !labels.insert(label).second)
          return;
        list.push_back(Object{{"label", std::string(label)},
                              {"kind", k},
                              {"detail", std::move(info)}});
      };
      // Only expose parameters and block locals in their enclosing scope.
      std::vector<bool> hidden(tree.nodes.size());
      for (auto &scope : tree.nodes) {
        if (scope.kind != "block" && scope.kind != "function" &&
            scope.kind != "prototype")
          continue;
        bool inside = buffer(scope.span) == 1 && scope.span.data() <= cursor &&
                      cursor <= scope.span.data() + scope.span.size();
        for (auto child : scope.children)
          if (kind(tree.nodes[child].kind) == 13)
            hidden[child] = !inside || buffer(tree.nodes[child].value) != 1 ||
                            tree.nodes[child].value.data() > cursor;
      }
      for (Id id = 0; id < tree.nodes.size(); ++id) {
        auto &n = tree.nodes[id];
        auto k = kind(n.kind);
        if (!k)
          continue;
        if (hidden[id])
          continue;
        add(n.value, k == 12 ? 3 : k == 23 ? 22 : 6, detail(id));
      }
      // Keep completion useful while the current declaration is incomplete.
      if (diag.errors)
        for (size_t i = 0; i + 1 < tokens.size(); ++i)
          if (tokens[i].kind == Kind::Name &&
              (tokens[i + 1].text == "::" || tokens[i + 1].text == ":=" ||
               tokens[i + 1].text == ":"))
            add(tokens[i].text, 6, "declaration");
      for (auto key :
           {"mut",    "return",   "if",      "else",     "while",   "match",
            "break",  "continue", "for",     "struct",   "defer",   "bool",
            "i32",    "u32",      "usize",   "#test",    "#unsafe", "#import",
            "#trait", "#impl",    "Drop",    "#generic", "#insert", "#exchange",
            "#trap",  "#run",     "#assert", "widen",    "narrow"})
        add(key, 14, "Alloy");
      return list;
    }
    Text word;
    for (auto &t : tokens)
      if (t.kind == Kind::Name && t.text.data() <= cursor &&
          cursor <= t.text.data() + t.text.size()) {
        word = t.text;
        break;
      }
    if (word.empty())
      return nullptr;
    std::optional<Id> found;
    for (Id id = 0; id < tree.nodes.size(); ++id) {
      auto &n = tree.nodes[id];
      if (n.value != word)
        continue;
      if (n.value.data() == word.data()) {
        if (kind(n.kind)) {
          found = id;
          break;
        }
        if (id < analysis.declarations.size() && analysis.declarations[id]) {
          found = analysis.declarations[id];
          break;
        }
      }
      if (kind(n.kind) && kind(n.kind) != 13)
        found = id;
    }
    if (!found)
      return nullptr;
    auto decl = tree.nodes[*found].value;
    if (method == "textDocument/hover")
      return Object{{"contents",
                     Object{{"kind", "plaintext"}, {"value", detail(*found)}}},
                    {"range", wordRange(word, 1)}};
    auto id = buffer(decl);
    if (!id)
      return nullptr;
    auto file = source.getMemoryBuffer(id)->getBufferIdentifier();
    if (!file.starts_with("/"))
      return nullptr;
    return Object{{"uri", fileURI(Text(file))}, {"range", wordRange(decl, id)}};
  }
};

struct Server {
  Documents docs;
  Target target;
  bool stopped = false;
  void process(const Object &request) {
    auto method = request.getString("method").value_or("");
    auto id = request.get("id");
    auto reply = [&](Value result) {
      if (id)
        send(Object{
            {"jsonrpc", "2.0"}, {"id", *id}, {"result", std::move(result)}});
    };
    auto error = [&](int code, const char *message) {
      if (id)
        send(Object{{"jsonrpc", "2.0"},
                    {"id", *id},
                    {"error", Object{{"code", code}, {"message", message}}}});
    };
    if (stopped)
      return error(-32600, "server shut down");
    if (method == "initialize")
      return reply(
          Object{{"capabilities", Object{{"textDocumentSync", 1},
                                         {"hoverProvider", true},
                                         {"definitionProvider", true},
                                         {"documentSymbolProvider", true},
                                         {"documentFormattingProvider", true},
                                         {"completionProvider", Object{}}}}});
    if (method == "shutdown") {
      stopped = true;
      return reply(nullptr);
    }
    auto params = request.getObject("params");
    auto doc = params ? params->getObject("textDocument") : nullptr;
    if (!doc)
      return error(-32601, "unsupported method");
    auto uri = doc->getString("uri").value_or("");
    auto path = pathFromURI(uri);
    if (path.empty())
      return error(-32602, "expected a file URI");
    auto publish = [&](Array items) {
      send(Object{
          {"jsonrpc", "2.0"},
          {"method", "textDocument/publishDiagnostics"},
          {"params", Object{{"uri", uri}, {"diagnostics", std::move(items)}}}});
    };
    if (method == "textDocument/didClose") {
      docs.erase(path);
      return publish({});
    }
    if (method == "textDocument/didOpen" ||
        method == "textDocument/didChange") {
      if (method == "textDocument/didChange") {
        auto edits = params->getArray("contentChanges");
        if (!edits || edits->empty() || !(doc = edits->back().getAsObject()) ||
            doc->get("range"))
          return;
      }
      auto text = doc->getString("text");
      if (!text)
        return;
      docs[path] = text->str();
      return publish(std::move(Session(docs, path, target).diagnostics));
    }
    if (!docs.contains(path))
      return reply(nullptr);
    if (method == "textDocument/formatting") {
      SourceMgr source;
      auto &text = docs.at(path);
      auto buffer = MemoryBuffer::getMemBufferCopy(text, path);
      Text input = buffer->getBuffer();
      source.AddNewSourceBuffer(std::move(buffer), {});
      Diagnostics quiet{source};
      quiet.silent = true;
      auto result = format(input, quiet);
      // Broken code stays as it is. Its errors are already on display.
      if (!result || *result == text)
        return reply(Array{});
      auto lines = unsigned(std::ranges::count(text, '\n'));
      return reply(Array{Object{{"range", Object{{"start", point(0, 0)},
                                                 {"end", point(lines + 1, 0)}}},
                                {"newText", *result}}});
    }
    if (method == "textDocument/hover" || method == "textDocument/definition" ||
        method == "textDocument/completion" ||
        method == "textDocument/documentSymbol") {
      Session session(docs, path, target);
      return reply(session.query(method, *params));
    }
    error(-32601, "unsupported method");
  }
};
} // namespace
int languageServer(Target target) {
  Server server{{}, target};
  std::string header;
  while (std::cin) {
    size_t size = 0;
    while (std::getline(std::cin, header) &&
           !StringRef(header).trim().empty()) {
      auto [key, value] = StringRef(header).split(':');
      if (key.equals_insensitive("Content-Length") &&
          value.trim().getAsInteger(10, size))
        return 1;
    }
    if (!std::cin)
      break;
    if (!size || size > 16 * 1024 * 1024)
      return 1;
    std::string body(size, '\0');
    if (!std::cin.read(body.data(), size))
      return 1;
    auto json = llvm::json::parse(body);
    if (!json) {
      consumeError(json.takeError());
      continue;
    }
    if (auto request = json->getAsObject()) {
      if (request->getString("method") == "exit")
        return server.stopped ? 0 : 1;
      server.process(*request);
    }
  }
  return server.stopped ? 0 : 1;
}
} // namespace alloy
