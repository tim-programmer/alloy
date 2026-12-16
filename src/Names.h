#pragma once
#include "Frontend.h"

namespace alloy {
// What the declarations in a file say about its names. Nothing is checked or
// expanded, so this covers generic code without an instance and code that has
// errors. The checker knows more where it got to.
struct Names {
  // Names in the source and the nodes that declare them.
  std::map<const char *, Id, std::less<>> targets;
  std::map<Text, Id> globals;
  // Like targets, but also where the declaration has another name, and names
  // that nothing declares. Those have no declaration.
  std::map<const char *, Id, std::less<>> uses;
  // For each member, what its base refers to: a struct, enum, union, trait or
  // type parameter, or the syntax of an array, slice or trait object type.
  std::map<Id, Id> owners;
  // Uses of a local that only some builds have, as an #if declares it, where
  // the name stands for something in the module otherwise.
  std::vector<Text> unclear;
};
// Reads the module at `root`. Names declared nowhere in it, such as generated
// ones, are looked up in `known`.
Names resolveNames(const std::vector<Node> &nodes, Id root,
                   const std::map<Text, Id> &known);
// Gives the names of a file the meaning that its scope says, and marks what
// another object provides. `root` holds the declarations.
void applyScope(std::vector<Node> &nodes, Id root, const Scope &scope,
                Diagnostics &diag);
// The module declarations of a file by name. Tests and handlers have no name
// that other code can use.
std::map<Text, Id> declaredNames(const std::vector<Node> &nodes, Id root);
// Whether an item only makes sense in the program it was written for.
bool leftOut(const Node &item);
// The declarations that plain names and named types refer to.
std::map<Id, Id> declarationsOf(const std::vector<Node> &nodes, Id root);
// Checks generic declarations and default trait methods that nothing uses.
// Finds only what is wrong for any type argument, such as unknown names.
std::vector<Tree::Problem> checkTemplates(const std::vector<Node> &nodes,
                                          Id root, std::vector<Id> unused);
// A field, variant, method or associated type of a declaration.
Id findMember(const std::vector<Node> &nodes, Id owner, Text name);
} // namespace alloy
