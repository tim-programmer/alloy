#include "Frontend.h"
#include <algorithm>

namespace alloy {
void Tree::addInput(const std::string &path) {
  if (std::ranges::find(inputs, path) == inputs.end())
    inputs.push_back(path);
}
Text Diagnostics::rename(Text original, std::string text) {
  auto entry = std::make_unique<Renamed>(Renamed{std::move(text), original});
  Text name = entry->text;
  renamed.emplace(name.data(), std::move(entry));
  return name;
}
Text Diagnostics::original(Text name) const {
  auto it = renamed.find(name.data());
  return it == renamed.end() ? name : it->second->original;
}
void Diagnostics::error(Text span, const llvm::Twine &message) {
  if (++errors > 20 || silent)
    return;
  span = original(span);
  auto start = llvm::SMLoc::getFromPointer(span.data());
  auto end = llvm::SMLoc::getFromPointer(span.data() + span.size());
  source.PrintMessage(llvm::errs(), start, llvm::SourceMgr::DK_Error, message,
                      {llvm::SMRange(start, end)}, {}, false);
  explain(span);
}

void Diagnostics::note(const char *at, const llvm::Twine &message) {
  if (errors > 20 || silent)
    return;
  at = original(Text(at, 0)).data();
  auto loc = llvm::SMLoc::getFromPointer(at);
  auto buffer = source.FindBufferContainingLoc(loc);
  if (!buffer)
    return;
  auto [line, column] = source.getLineAndColumn(loc, buffer);
  auto input = source.getMemoryBuffer(buffer);
  auto first = at - (column - 1);
  auto text = llvm::StringRef(first, input->getBufferEnd() - first)
                  .take_until([](char c) { return c == '\n' || c == '\r'; });
  // Generator inputs can hold very long lines. Name the place without them.
  bool show = text.size() <= 512;
  source.PrintMessage(
      llvm::errs(),
      llvm::SMDiagnostic(source, loc, input->getBufferIdentifier(), line,
                         show ? static_cast<int>(column) - 1 : -1,
                         llvm::SourceMgr::DK_Note, message.str(),
                         show ? text : llvm::StringRef(), {}),
      false);
}

void Diagnostics::previous(Text span) {
  span = original(span);
  note(span.data(), "previous declaration is here");
  explain(span);
}

void Diagnostics::explain(Text span) {
  auto next = generated.upper_bound(span.data());
  if (next == generated.begin())
    return;
  auto &code = std::prev(next)->second;
  size_t at = span.data() - code.text.data();
  if (std::less<>{}(code.text.data() + code.text.size(), span.data()))
    return;
  auto part =
      std::ranges::upper_bound(code.parts, at, {}, &Generated::Part::at);
  size_t limit = part == code.parts.end() ? code.text.size() : part->at;
  if (part == code.parts.begin())
    return;
  --part;
  // Show the inputs copied into the reported text. A position between them
  // still belongs to the first input of the same declaration.
  std::vector<const char *> inputs;
  const char *fallback = nullptr;
  for (auto &piece : code.inputs) {
    if (piece.at < part->at || piece.at >= limit)
      continue;
    if (!fallback)
      fallback = piece.from;
    if (piece.at < at + std::max<size_t>(span.size(), 1) &&
        at < piece.at + piece.size && inputs.size() < 3 &&
        std::ranges::find(inputs, piece.from) == inputs.end())
      inputs.push_back(piece.from);
  }
  if (inputs.empty() && fallback)
    inputs.push_back(fallback);
  for (auto input : inputs)
    note(input, "generated from this input");
  for (size_t i = 0; i < part->sites.size(); ++i)
    note(part->sites[i].data(), i ? "called from here" : "generated here");
}
} // namespace alloy
