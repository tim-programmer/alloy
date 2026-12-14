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
  // For each member, what its base refers to: a struct, enum, union, trait or
  // type parameter, or the syntax of an array, slice or trait object type.
  std::map<Id, Id> owners;
};
// Reads the module at `root`. Names declared nowhere in it, such as generated
// ones, are looked up in `known`.
Names resolveNames(const std::vector<Node> &nodes, Id root,
                   const std::map<Text, Id> &known);
// The declarations that plain names and named types refer to.
std::map<Id, Id> declarationsOf(const std::vector<Node> &nodes, Id root);
// Checks generic declarations and default trait methods that nothing uses.
// Finds only what is wrong for any type argument, such as unknown names.
std::vector<Tree::Problem> checkTemplates(const std::vector<Node> &nodes,
                                          Id root, std::vector<Id> unused);
// A field, variant, method or associated type of a declaration.
Id findMember(const std::vector<Node> &nodes, Id owner, Text name);
} // namespace alloy
