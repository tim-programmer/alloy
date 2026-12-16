#include "Cache.h"
#include "Names.h"
#include "Packages.h"
#include <algorithm>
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

// What the headers of one program have given Alloy so far. Two headers can
// include a third, whose structs then come in once.
struct Shared {
  std::map<std::string, std::string> structs, aliases;
  // Structs without a name in C: where each is, and its code.
  std::map<std::string, std::pair<std::string, std::string>> unnamed;
};
// Names in a C header, as Alloy sees them.
struct Imported {
  std::map<std::string, std::string> unavailable, aliases;
  // The unavailable names that are functions.
  std::set<std::string> functions;
  // Symbols of functions that the header gives another one than their name.
  std::map<std::string, std::string> symbols;
  // Where the structs are that have no name in C, by their name in Alloy.
  std::map<std::string, std::string> places;
  // Whether the declarations come from headers of the system.
  bool system = false;
  std::string conflict;
};

// Why something cannot be imported, because of `owner` if that is not empty.
std::string refusal(const std::string &what, const std::string &reason,
                    const std::string &owner) {
  return owner.empty() ? what + " cannot be imported: " + reason
                       : what + " cannot be imported, since " + owner +
                             " cannot: " + reason;
}
std::string takenName(const std::string &name) {
  return "its name in Alloy would be " + name + ", which something else has";
}
// Whether a struct can have this name.
bool isTypeName(const std::string &name) {
  static const std::set<std::string> types{
      "bool",  "i8",  "i16",  "i32",  "i64",    "u8",
      "u16",   "u32", "u64",  "f32",  "f64",    "isize",
      "usize", "int", "uint", "void", "c_long", "c_ulong"};
  return isIdentifier(name) && !types.contains(name);
}
uint64_t alignUp(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

// Reads the prototypes and structs of a header, and writes them as Alloy.
// Whatever cannot be imported is left out, with the reason, so that only
// using it is an error.
class Bindings {
  enum class Use { Value, Field, Pointee };
  struct Record {
    std::string name, code;
    // Why it cannot be imported, and the struct the reason belongs to if
    // another.
    std::string reason, owner;
    // Structs that it contains or points to, by USR.
    std::set<std::string> uses;
    // Where a struct without a name of its own is, as in "field 'ref' in s".
    std::string place = {};
    bool wanted = false, isUnion = false;
    // Whether something else already has the name.
    bool taken = false;
    std::string title() const {
      return place.empty() ? (isUnion ? "union " : "struct ") + name
                           : "the struct of " + place;
    }
  };
  struct Function {
    std::string name, code, reason, owner;
    std::set<std::string> uses;
  };
  std::string header;
  // Whether the header has no declarations, so that those of the headers of
  // the system that it includes count as its own.
  bool system = true;
  // By the USR of the declaration, in the order they were found.
  std::map<std::string, Record> records;
  std::vector<std::string> order;
  // Names that typedefs give structs, by the USR of the struct.
  std::map<std::string, std::vector<std::string>> typedefs;
  // The name and place of structs without a name, by USR. They come from the
  // first field that has such a type.
  std::map<std::string, std::pair<std::string, std::string>> places;
  std::map<const void *, size_t> unnamed;
  std::vector<Function> functions;
  std::set<std::string> seen;
  std::map<std::string, std::string> symbols;
  // Typedefs that give a struct another alignment, so do not mean the same.
  std::set<std::string> realigned;

  // Whether a typedef is the size_t of the target, which is usize in Alloy.
  static bool isSize(CXCursor decl, CXType t) {
    if (str(clang_getCursorSpelling(decl)) != "size_t")
      return false;
    auto kind = clang_getCanonicalType(t).kind;
    auto info = clang_getTranslationUnitTargetInfo(
        clang_Cursor_getTranslationUnit(decl));
    auto width = clang_TargetInfo_getPointerWidth(info);
    clang_TargetInfo_dispose(info);
    return kind >= CXType_Char_U && kind <= CXType_ULongLong &&
           clang_Type_getSizeOf(t) * 8 == width;
  }
  // Follows typedefs to the type that they name, but not further than size_t.
  static CXType resolve(CXType t, bool &size) {
    while (!size) {
      if (t.kind == CXType_Elaborated)
        t = clang_Type_getNamedType(t);
      else if (t.kind == CXType_Attributed)
        t = clang_Type_getModifiedType(t);
      else if (t.kind == CXType_Typedef) {
        auto decl = clang_getTypeDeclaration(t);
        size = isSize(decl, t);
        t = clang_getTypedefDeclUnderlyingType(decl);
      } else
        break;
    }
    bool nested = t.kind == CXType_Pointer || t.kind == CXType_ConstantArray ||
                  t.kind == CXType_IncompleteArray ||
                  t.kind == CXType_VariableArray;
    return nested ? t : clang_getCanonicalType(t);
  }
  // The Alloy spelling of a C type, or nothing and why not, as in "is a
  // union". Structs it names go to `uses`.
  std::string convert(CXType input, Use use, std::set<std::string> &uses,
                      std::string &why) {
    auto fail = [&](const std::string &noun) {
      why = (use == Use::Pointee ? "points to " : "is ") + noun;
      return std::string();
    };
    // A typedef of an array can be volatile, which its elements then are.
    for (auto item = clang_getCanonicalType(input);;
         item = clang_getArrayElementType(item)) {
      if (clang_isVolatileQualifiedType(item))
        return fail("a volatile value");
      if (item.kind != CXType_ConstantArray)
        break;
    }
    bool sized = false;
    auto t = resolve(input, sized);
    if (sized)
      return "usize";
    switch (t.kind) {
    case CXType_Void:
      return "void";
    case CXType_Bool:
      return "bool";
    case CXType_Float:
      return "f32";
    case CXType_Double:
      return "f64";
    case CXType_Pointer:
      return pointer(clang_getPointeeType(t),
                     clang_getCanonicalType(clang_getPointeeType(t)), uses,
                     why);
    case CXType_Record: {
      auto decl = clang_getTypeDeclaration(t);
      bool isUnion = clang_getCursorKind(decl) == CXCursor_UnionDecl;
      if (use == Use::Value)
        return fail(isUnion ? "a union by value" : "a struct by value");
      if (clang_Type_getAlignOf(input) != clang_Type_getAlignOf(t))
        return fail(std::string(isUnion ? "a union" : "a struct") +
                    " whose typedef changes its alignment");
      auto usr = record(t);
      auto &r = records.at(usr);
      if (r.name.empty() && isUnion && use == Use::Field) {
        auto type = block(t, why);
        return type.empty() ? fail("a union that " + why) : type;
      }
      if (r.name.empty())
        return fail(isUnion ? "a union without a name that Alloy can use"
                            : "a struct without a name that Alloy can use");
      uses.insert(usr);
      return r.name;
    }
    case CXType_ConstantArray: {
      auto count = clang_getArraySize(t);
      if (count <= 0)
        return fail("an array of length zero");
      auto element =
          convert(clang_getArrayElementType(t), Use::Field, uses, why);
      if (element.empty())
        return {};
      return "[" + std::to_string(count) + "]" + element;
    }
    case CXType_IncompleteArray:
      return fail(use == Use::Field ? "a flexible array member"
                                    : "an array without a length");
    case CXType_Enum: {
      // Compilers agree on how to pass one, but not on its size in memory. GCC
      // makes it as small as it can on Arm, and Clang does not.
      if (use != Use::Value)
        return fail("an enum");
      auto decl = clang_getCursorDefinition(clang_getTypeDeclaration(t));
      if (clang_Cursor_isNull(decl))
        return fail("an enum without a definition here");
      auto integer = clang_getEnumDeclIntegerType(decl);
      return convert(integer, use, uses, why);
    }
    default:
      break;
    }
    bool sign = t.kind >= CXType_Char_S && t.kind <= CXType_LongLong;
    bool unsign = t.kind >= CXType_Char_U && t.kind <= CXType_ULongLong;
    auto size = clang_Type_getSizeOf(t);
    if ((!sign && !unsign) ||
        (size != 1 && size != 2 && size != 4 && size != 8))
      return fail(
          (use == Use::Pointee ? "a value of the C type " : "of the C type ") +
          str(clang_getTypeSpelling(t)));
    return (sign ? "i" : "u") + std::to_string(size * 8);
  }
  // `plain` is the canonical pointee, with all of its qualifiers.
  std::string pointer(CXType pointee, CXType plain, std::set<std::string> &uses,
                      std::string &why) {
    if (plain.kind == CXType_FunctionProto)
      return function(pointee, uses, why);
    if (plain.kind == CXType_FunctionNoProto) {
      why = "points to a function without a prototype";
      return {};
    }
    if (clang_isVolatileQualifiedType(plain)) {
      why = "points to a volatile value";
      return {};
    }
    auto inner = convert(pointee, Use::Pointee, uses, why);
    if (inner.empty())
      return {};
    return (clang_isConstQualifiedType(plain) ? "*" : "*mut ") + inner;
  }
  // A parameter of a function. `plain` is its canonical type, in
  // which its own qualifiers are gone and an array or a function is a pointer.
  std::string parameter(CXType type, CXType plain, std::set<std::string> &uses,
                        std::string &why) {
    type = clang_getUnqualifiedType(type);
    if (plain.kind != CXType_Pointer ||
        clang_getCanonicalType(type).kind == CXType_Pointer)
      return convert(type, Use::Value, uses, why);
    bool size = false;
    auto element = clang_getArrayElementType(resolve(type, size));
    return pointer(element.kind == CXType_Invalid ? type : element,
                   clang_getPointeeType(plain), uses, why);
  }
  // A function pointer, as in *(u32, *mut void) -> bool.
  std::string function(CXType t, std::set<std::string> &uses,
                       std::string &why) {
    if (clang_isFunctionTypeVariadic(t)) {
      why = "points to a variadic function";
      return {};
    }
    std::string out = "*(";
    for (int i = 0; i < clang_getNumArgTypes(t); ++i) {
      auto arg =
          parameter(clang_getArgType(t, i),
                    clang_getArgType(clang_getCanonicalType(t), i), uses, why);
      if (arg.empty())
        return {};
      out += (i ? ", " : "") + arg;
    }
    out += ")";
    auto result = convert(clang_getResultType(t), Use::Value, uses, why);
    if (result.empty())
      return {};
    return result == "void" ? out : out + " -> " + result;
  }
  // Whether a type has a volatile part, which plain accesses would miss.
  static bool changes(CXType t) {
    for (t = clang_getCanonicalType(t);; t = clang_getArrayElementType(t)) {
      if (clang_isVolatileQualifiedType(t))
        return true;
      if (t.kind != CXType_ConstantArray && t.kind != CXType_IncompleteArray)
        break;
    }
    bool found = false;
    if (t.kind == CXType_Record)
      clang_Type_visitFields(
          t,
          [](CXCursor field, CXClientData data) {
            if (!changes(clang_getCursorType(field)))
              return CXVisit_Continue;
            *static_cast<bool *>(data) = true;
            return CXVisit_Break;
          },
          &found);
    return found;
  }
  // The array with the size and alignment of a union, whose members Alloy does
  // not know.
  static std::string block(CXType t, std::string &why) {
    auto size = clang_Type_getSizeOf(t), align = clang_Type_getAlignOf(t);
    if (changes(t))
      why = "has a volatile member";
    else if (size <= 0)
      why = "has no fields";
    else if (align > 8)
      why = "is aligned to " + std::to_string(align) + " bytes";
    else
      return "[" + std::to_string(size / align) + "]u" +
             std::to_string(align * 8);
    return {};
  }
  // The USR of a struct or union. Those without a name that one macro makes
  // share it, so they get a number as well.
  std::string key(CXCursor decl) {
    auto usr = str(clang_getCursorUSR(decl));
    if (!clang_Cursor_isAnonymous(decl))
      return usr;
    auto at = clang_getCanonicalCursor(decl).data[0];
    auto number = unnamed.try_emplace(at, unnamed.size()).first->second;
    return usr + "#" + std::to_string(number);
  }
  // Names the struct in struct s { struct { int a; } ref; } s_ref. The field
  // can also be an array of such structs or a pointer to one.
  void place(CXCursor field, const std::string &outer) {
    auto t = clang_getCanonicalType(clang_getCursorType(field));
    while (true) {
      if (t.kind == CXType_Pointer)
        t = clang_getPointeeType(t);
      else if (auto element = clang_getArrayElementType(t);
               element.kind != CXType_Invalid)
        t = element;
      else
        break;
    }
    auto decl = clang_getTypeDeclaration(t);
    if (t.kind != CXType_Record || !clang_Cursor_isAnonymous(decl) ||
        clang_getCursorKind(decl) != CXCursor_StructDecl)
      return;
    auto usr = key(decl);
    auto name = str(clang_getCursorSpelling(field));
    if (!typedefs.contains(usr))
      places.try_emplace(usr, outer + "_" + name,
                         "field '" + name + "' in " + outer);
  }
  // Finds a struct or union by the USR of its declaration. The first time,
  // names it and checks that Alloy can lay it out as C does.
  std::string record(CXType t) {
    auto decl = clang_getTypeDeclaration(t);
    auto usr = key(decl);
    auto [it, fresh] = records.try_emplace(usr);
    if (!fresh)
      return usr;
    order.push_back(usr);
    auto &r = it->second;
    r.isUnion = clang_getCursorKind(decl) == CXCursor_UnionDecl;
    auto name = str(clang_getCursorSpelling(decl));
    if (!clang_Cursor_isAnonymous(decl) && isTypeName(name))
      r.name = name;
    else if (typedefs.contains(usr)) {
      auto &names = typedefs.at(usr);
      auto same = std::ranges::find_if(
          names, [&](auto &name) { return !realigned.contains(name); });
      r.name = same == names.end() ? names.front() : *same;
    } else if (auto known = places.find(usr); known != places.end())
      std::tie(r.name, r.place) = known->second;
    auto def = clang_getCursorDefinition(decl);
    if (r.name.empty() || !isTypeName(r.name))
      r.reason = "it has no name that Alloy can use";
    else if (clang_Cursor_isNull(def))
      r.reason = "it has no definition here";
    else if (realigned.contains(r.name))
      r.reason = "its typedef changes its alignment";
    if (!r.reason.empty())
      return usr;
    if (r.isUnion) {
      std::string why;
      auto type = block(t, why);
      if (type.empty())
        r.reason = "it " + why;
      r.code = r.name + " :: struct { storage: " + type + "; }\n";
      return usr;
    }
    struct Scan {
      std::vector<CXCursor> fields;
      bool attribute = false, anonymous = false;
    } scan;
    auto visit = [](CXCursor c, CXCursor, CXClientData data) {
      auto &s = *static_cast<Scan *>(data);
      auto kind = clang_getCursorKind(c);
      if (kind == CXCursor_FieldDecl)
        s.fields.push_back(c);
      else if (kind == CXCursor_PackedAttr || kind == CXCursor_AlignedAttr)
        s.attribute = true;
      else if ((kind == CXCursor_StructDecl || kind == CXCursor_UnionDecl) &&
               clang_Cursor_isAnonymousRecordDecl(c))
        s.anonymous = true;
      return CXChildVisit_Continue;
    };
    clang_visitChildren(def, visit, &scan);
    if (scan.anonymous)
      r.reason = "it has an anonymous member";
    if (scan.fields.empty() && r.reason.empty())
      r.reason = "it has no fields";
    // The layout that Alloy gives the fields, which has to be C's. Attributes
    // only matter if they change it.
    std::string attribute =
        scan.attribute ? "it is packed or aligned by an attribute" : "";
    uint64_t offset = 0, alignment = 1;
    std::string code = r.name + " :: struct {";
    for (auto field : scan.fields) {
      if (!r.reason.empty())
        break;
      auto name = str(clang_getCursorSpelling(field));
      Scan inner;
      clang_visitChildren(field, visit, &inner);
      place(field, r.name);
      std::string why;
      auto type = convert(clang_getCursorType(field), Use::Field, r.uses, why);
      auto quoted = "field '" + name + "' ";
      if (name.empty() || clang_Cursor_isAnonymousRecordDecl(field))
        r.reason = "it has an anonymous member";
      else if (!isIdentifier(name))
        r.reason = quoted + "has a name that Alloy reserves";
      else if (clang_Cursor_isBitField(field))
        r.reason = quoted + "is a bitfield";
      else if (type.empty())
        r.reason = quoted + why;
      if (!r.reason.empty())
        break;
      auto fieldType = clang_getCursorType(field);
      auto size = clang_Type_getSizeOf(fieldType);
      // A typedef can have an alignment of its own, which Alloy types do not.
      auto align = clang_Type_getAlignOf(clang_getCanonicalType(fieldType));
      if (inner.attribute && attribute.empty() &&
          align == clang_Type_getAlignOf(fieldType))
        attribute = quoted + "is packed or aligned by an attribute";
      offset = alignUp(offset, align);
      if (size < 0 || align <= 0 ||
          clang_Cursor_getOffsetOfField(field) !=
              static_cast<long long>(offset * 8)) {
        r.reason = attribute.empty()
                       ? quoted + "is not where natural alignment puts it"
                       : attribute;
        break;
      }
      offset += size;
      alignment = std::max<uint64_t>(alignment, align);
      code += " " + name + ": " + type + ";";
    }
    if (r.reason.empty() &&
        (clang_Type_getSizeOf(t) !=
             static_cast<long long>(alignUp(offset, alignment)) ||
         clang_Type_getAlignOf(t) != static_cast<long long>(alignment)))
      r.reason = attribute.empty()
                     ? "its size or alignment differs from natural alignment"
                     : attribute;
    r.code = code + " }\n";
    return usr;
  }
  void prototype(CXCursor cursor) {
    auto name = str(clang_getCursorSpelling(cursor));
    // Such as int f(int) __asm__("f64"), in any of its declarations.
    std::string symbol;
    clang_visitChildren(
        cursor,
        [](CXCursor c, CXCursor, CXClientData data) {
          if (clang_getCursorKind(c) == CXCursor_AsmLabelAttr)
            *static_cast<std::string *>(data) = str(clang_getCursorSpelling(c));
          return CXChildVisit_Continue;
        },
        &symbol);
    if (!symbol.empty())
      symbols[name] = symbol;
    if (!seen.insert(name).second)
      return;
    auto &f = functions.emplace_back();
    f.name = name;
    auto type = clang_getCursorType(cursor);
    if (!isIdentifier(name)) {
      f.reason = "its name is reserved in Alloy";
      return;
    }
    if (type.kind != CXType_FunctionProto) {
      f.reason = "it has no prototype";
      return;
    }
    if (clang_isFunctionTypeVariadic(type)) {
      f.reason = "it is variadic";
      return;
    }
    if (clang_getFunctionTypeCallingConv(type) != CXCallingConv_C) {
      f.reason = "it does not use the C calling convention";
      return;
    }
    std::string why;
    f.code = name + " :: (";
    for (int i = 0; i < clang_Cursor_getNumArguments(cursor); ++i) {
      auto arg = parameter(
          clang_getCursorType(clang_Cursor_getArgument(cursor, i)),
          clang_getArgType(clang_getCanonicalType(type), i), f.uses, why);
      if (arg.empty()) {
        f.reason = "parameter " + std::to_string(i + 1) + " " + why;
        return;
      }
      f.code += (i ? ", arg" : "arg") + std::to_string(i) + ": " + arg;
    }
    auto result = convert(clang_getResultType(type), Use::Value, f.uses, why);
    if (result.empty())
      f.reason = "its result " + why;
    f.code += ") -> " + result + ";\n";
  }

  // Whether the header declares this, and not one that it includes.
  bool owns(CXCursor cursor) const {
    auto location = clang_getCursorLocation(cursor);
    return system ? clang_Location_isInSystemHeader(location)
                  : clang_Location_isFromMainFile(location);
  }

public:
  explicit Bindings(std::string header) : header(std::move(header)) {}
  // Looks for declarations in the header itself.
  void scan(CXCursor cursor) {
    auto kind = clang_getCursorKind(cursor);
    if (!clang_isDeclaration(kind) || kind == CXCursor_StaticAssert ||
        kind == CXCursor_UnexposedDecl)
      return;
    // Where the name is, or the macro that makes it.
    CXFile file, main = clang_getFile(clang_Cursor_getTranslationUnit(cursor),
                                      header.c_str());
    clang_getExpansionLocation(clang_getCursorLocation(cursor), &file, nullptr,
                               nullptr, nullptr);
    if (file && clang_File_isEqual(file, main))
      system = false;
  }
  // Typedefs come first, since they name structs that have no name of their
  // own.
  void name(CXCursor cursor) {
    if (clang_getCursorKind(cursor) != CXCursor_TypedefDecl)
      return;
    auto t = clang_getCanonicalType(clang_getTypedefDeclUnderlyingType(cursor));
    if (t.kind != CXType_Record)
      return;
    auto decl = clang_getTypeDeclaration(t);
    auto name = str(clang_getCursorSpelling(cursor));
    typedefs[key(decl)].push_back(name);
    if (clang_Type_getAlignOf(clang_getCursorType(cursor)) !=
        clang_Type_getAlignOf(t))
      realigned.insert(name);
  }
  void add(CXCursor cursor) {
    if (!owns(cursor))
      return;
    switch (clang_getCursorKind(cursor)) {
    case CXCursor_FunctionDecl:
      if (clang_getCursorLinkage(cursor) == CXLinkage_External)
        prototype(cursor);
      break;
    case CXCursor_StructDecl:
    case CXCursor_UnionDecl:
      if (clang_isCursorDefinition(cursor) && !clang_Cursor_isAnonymous(cursor))
        records.at(record(clang_getCursorType(cursor))).wanted = true;
      break;
    case CXCursor_TypedefDecl: {
      auto t =
          clang_getCanonicalType(clang_getTypedefDeclUnderlyingType(cursor));
      if (t.kind == CXType_Record)
        records.at(record(t)).wanted = true;
      break;
    }
    default:
      break;
    }
  }
  // Writes what can be imported, once per program, and lists the rest.
  std::string emit(Shared &shared, Imported &out) {
    out.system = system;
    out.symbols = symbols;
    std::set<std::string> functionNames;
    for (auto &f : functions)
      functionNames.insert(f.name);
    // Tags and typedefs are apart in C, but not in Alloy.
    std::map<std::string, std::string> named;
    for (auto &[usr, names] : typedefs)
      for (auto &name : names)
        named.emplace(name, usr);
    std::map<std::string, unsigned> count;
    for (auto &[usr, r] : records)
      ++count[r.name];
    for (auto &[usr, r] : records) {
      if (!r.reason.empty())
        continue;
      auto it = named.find(r.name);
      if (functionNames.contains(r.name))
        r.reason = "a C function has the same name";
      else if (it != named.end() && it->second != usr)
        r.reason = "a typedef of another type has the same name";
      // C has no such name, so it gives way to all others in the header. See
      // Loader::yield for the rest of the program.
      auto other = shared.unnamed.find(r.name);
      r.taken =
          !r.place.empty() && (!r.reason.empty() || count.at(r.name) > 1 ||
                               (other != shared.unnamed.end() &&
                                other->second != std::pair(r.place, r.code)));
      if (r.taken)
        r.reason = takenName(r.name);
    }
    // A struct that uses one that cannot be imported cannot be either.
    for (bool changed = true; changed;) {
      changed = false;
      for (auto &[usr, r] : records)
        for (auto &used : r.uses)
          if (auto &d = records.at(used);
              r.reason.empty() && !d.reason.empty()) {
            r.reason = d.reason;
            r.owner = d.owner.empty() ? d.title() : d.owner;
            changed = true;
          }
    }
    std::string code = "#foreign \"C\" {\n";
    std::vector<std::string> pending;
    for (auto &f : functions) {
      for (auto &used : f.uses)
        if (auto &d = records.at(used); f.reason.empty() && !d.reason.empty()) {
          f.reason = d.reason;
          f.owner = d.owner.empty() ? d.title() : d.owner;
        }
      if (!f.reason.empty()) {
        out.unavailable[f.name] =
            refusal("C function " + f.name, f.reason, f.owner);
        out.functions.insert(f.name);
        continue;
      }
      code += f.code;
      pending.insert(pending.end(), f.uses.begin(), f.uses.end());
    }
    code += "}\n";
    for (auto &usr : order)
      if (records.at(usr).wanted)
        pending.push_back(usr);
    // The structs that the header declares and those that they use.
    std::set<std::string> reached;
    while (!pending.empty()) {
      auto usr = pending.back();
      pending.pop_back();
      if (!reached.insert(usr).second)
        continue;
      auto &r = records.at(usr);
      if (r.reason.empty())
        pending.insert(pending.end(), r.uses.begin(), r.uses.end());
    }
    for (auto &usr : order) {
      if (!reached.contains(usr))
        continue;
      auto &r = records.at(usr);
      std::vector<std::string> names;
      if (!r.name.empty() && !r.taken)
        names.push_back(r.name);
      if (typedefs.contains(usr))
        for (auto &alias : typedefs.at(usr))
          if (alias != r.name && isTypeName(alias)) {
            if (r.reason.empty() && realigned.contains(alias))
              out.unavailable[alias] =
                  refusal("C typedef " + alias,
                          "it changes the alignment of " + r.title(), "");
            else
              names.push_back(alias);
          }
      if (!r.reason.empty()) {
        for (auto &name : names)
          out.unavailable[name] = refusal(
              (r.isUnion ? "C union " : "C struct ") + name, r.reason, r.owner);
        continue;
      }
      if (!r.place.empty()) {
        out.places[r.name] = r.place;
        if (shared.unnamed.try_emplace(r.name, r.place, r.code).second)
          code += r.code;
        continue;
      }
      auto [known, fresh] = shared.structs.try_emplace(r.name, r.code);
      if (fresh)
        code += r.code;
      else if (known->second != r.code)
        out.conflict = "C " + r.title() +
                       " differs from the one that another #c_import gave";
      for (size_t i = 1; i < names.size(); ++i) {
        auto [alias, added] = shared.aliases.try_emplace(names[i], r.name);
        if (added)
          out.aliases[names[i]] = r.name;
        else if (alias->second != r.name)
          out.conflict = "C typedef " + names[i] +
                         " names another struct than in another #c_import";
      }
    }
    return code;
  }
};
// The command that reads headers.
std::vector<std::string>
headerCommand(Target target, const std::vector<std::string> &cOptions) {
  // Clang finds headers of its own, such as stdbool.h, relative to itself.
  auto clang = findTool("clang");
  std::vector<std::string> options{clang ? *clang : "clang", "-x", "c",
                                   "-std=c17", "-ffreestanding"};
  // As Clang compiles C for the target, so that headers see the same core.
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
  options.insert(options.end(), cOptions.begin(), cOptions.end());
  return options;
}
std::vector<const char *> pointers(const std::vector<std::string> &command) {
  std::vector<const char *> args;
  for (auto &option : command)
    args.push_back(option.c_str());
  return args;
}

// Evaluates macros as they are at the end of a header. Clang does so in a file
// that exists only in memory. It keeps the header compiled for the next macro.
class MacroReader {
  struct Header {
    fs::path path;
    CXTranslationUnit unit = nullptr;
    std::map<std::string, Macro, std::less<>> known = {};
  };
  std::vector<std::string> command;
  CXIndex index = clang_createIndex(0, 0);
  std::map<fs::path, Header> headers;

  Macro evaluate(Header &header, const std::string &name) {
    auto path = header.path.string();
    bool quoted = !path.contains('"');
    // Without arguments, a macro that takes them stays as it is. One that only
    // names itself does so even with arguments.
    std::string code =
        "#include " + (quoted ? "\"" + path + "\"" : "<" + path + ">") +
        "\n#ifdef " + name + "\nstatic const __typeof__((" + name +
        ")) alloyc_value = (" + name +
        ");\n#define alloyc_quote(...) #__VA_ARGS__\n"
        "#define alloyc_expand(...) alloyc_quote(__VA_ARGS__)\n"
        "static const char alloyc_text[] = alloyc_expand(" +
        name + ");\nstatic const char alloyc_call[] = alloyc_expand(" + name +
        " ());\n#else\nstatic const __typeof__((" + name +
        ")) alloyc_value = (" + name + ");\n#endif\n";
    auto file = (header.path.parent_path() / "alloy-macro.c").string();
    CXUnsavedFile source{file.c_str(), code.c_str(),
                         static_cast<unsigned long>(code.size())};
    if (header.unit &&
        clang_reparseTranslationUnit(header.unit, 1, &source, CXReparse_None)) {
      clang_disposeTranslationUnit(header.unit);
      header.unit = nullptr;
    }
    if (!header.unit) {
      auto args = pointers(command);
      clang_parseTranslationUnit2FullArgv(
          index, file.c_str(), args.data(), args.size(), &source, 1,
          CXTranslationUnit_SkipFunctionBodies |
              CXTranslationUnit_PrecompiledPreamble |
              CXTranslationUnit_CreatePreambleOnFirstParse,
          &header.unit);
    }
    if (!header.unit)
      return {Macro::Other};
    bool failed = false;
    for (unsigned i = 0; i < clang_getNumDiagnostics(header.unit); ++i) {
      auto d = clang_getDiagnostic(header.unit, i);
      failed |= clang_getDiagnosticSeverity(d) >= CXDiagnostic_Error;
      clang_disposeDiagnostic(d);
    }
    struct Found {
      CXCursor text = clang_getNullCursor(), value = clang_getNullCursor(),
               call = clang_getNullCursor();
    } found;
    clang_visitChildren(
        clang_getTranslationUnitCursor(header.unit),
        [](CXCursor c, CXCursor, CXClientData data) {
          if (clang_getCursorKind(c) == CXCursor_VarDecl &&
              clang_Location_isFromMainFile(clang_getCursorLocation(c))) {
            auto &found = *static_cast<Found *>(data);
            auto name = str(clang_getCursorSpelling(c));
            if (name == "alloyc_text")
              found.text = c;
            if (name == "alloyc_value")
              found.value = c;
            if (name == "alloyc_call")
              found.call = c;
          }
          return CXChildVisit_Continue;
        },
        &found);
    Macro out{Macro::Other};
    if (clang_Cursor_isNull(found.text)) {
      // Only a member of an enum is a constant without being a macro.
      if (!clang_Cursor_isNull(found.value))
        clang_visitChildren(
            found.value,
            [](CXCursor c, CXCursor, CXClientData data) {
              static_cast<Macro *>(data)->enumerator |=
                  clang_getCursorKind(clang_getCursorReferenced(c)) ==
                  CXCursor_EnumConstantDecl;
              return CXChildVisit_Recurse;
            },
            &out);
      if (!out.enumerator)
        return {Macro::Undefined};
    }
    auto type = clang_getCanonicalType(clang_getCursorType(found.value));
    bool integer = type.kind == CXType_Enum ||
                   (type.kind >= CXType_Bool && type.kind <= CXType_LongLong);
    if (!failed && !clang_Cursor_isNull(found.value) && integer &&
        clang_Type_getSizeOf(type) <= 8)
      if (auto result = clang_Cursor_Evaluate(found.value)) {
        if (clang_EvalResult_getKind(result) == CXEval_Int) {
          out.kind = Macro::Integer;
          if (clang_EvalResult_isUnsignedInt(result))
            out.bits = clang_EvalResult_getAsUnsigned(result);
          else {
            auto value = clang_EvalResult_getAsLongLong(result);
            out.bits = static_cast<uint64_t>(value);
            out.negative = value < 0;
          }
        }
        clang_EvalResult_dispose(result);
      }
    auto text = [](CXCursor c) {
      std::string out;
      if (auto result =
              clang_Cursor_isNull(c) ? nullptr : clang_Cursor_Evaluate(c)) {
        if (clang_EvalResult_getKind(result) == CXEval_StrLiteral)
          out = clang_EvalResult_getAsStr(result);
        clang_EvalResult_dispose(result);
      }
      return out;
    };
    if (out.kind == Macro::Other && !out.enumerator &&
        text(found.text) == name && text(found.call) != name + " ()")
      out.kind = Macro::Function;
    return out;
  }

public:
  // The headers that each module imports itself.
  std::map<unsigned, std::vector<fs::path>> imports;

  MacroReader(Target target, const std::vector<std::string> &cOptions)
      : command(headerCommand(target, cOptions)) {}
  MacroReader(const MacroReader &) = delete;
  ~MacroReader() {
    for (auto &[path, header] : headers)
      if (header.unit)
        clang_disposeTranslationUnit(header.unit);
    clang_disposeIndex(index);
  }
  Macro find(unsigned module, Text name) {
    auto list = imports.find(module);
    if (list == imports.end())
      return {Macro::Unimported};
    Macro out{Macro::Undefined};
    fs::path first;
    if (!isCName(name))
      return out;
    for (auto &path : list->second) {
      auto &header = headers.try_emplace(path, path).first->second;
      auto known = header.known.find(name);
      if (known == header.known.end())
        known = header.known.emplace(name, evaluate(header, std::string(name)))
                    .first;
      auto &macro = known->second;
      if (macro.kind == Macro::Undefined)
        continue;
      if (out.kind == Macro::Undefined) {
        out = macro;
        first = path;
        continue;
      }
      // An enum in one header and a macro in the other can agree.
      out.enumerator &= macro.enumerator;
      if ((macro.kind != out.kind || macro.text() != out.text()) &&
          out.conflict.empty()) {
        auto describe = [](const Macro &m, const fs::path &path) {
          return (m.kind == Macro::Integer ? m.text() : "no integer constant") +
                 " in " + path.filename().string();
        };
        out.conflict = "C macro " + std::string(name) + " is " +
                       describe(out, first) + " but " + describe(macro, path);
      }
    }
    return out;
  }
};

std::vector<std::string>
includeFolders(const std::vector<std::string> &cOptions) {
  std::vector<std::string> folders;
  for (auto &option : cOptions)
    if (llvm::StringRef(option).starts_with("-I"))
      folders.push_back(option.substr(2));
  return folders;
}

std::unique_ptr<llvm::MemoryBuffer>
header(const fs::path &path, Target target,
       const std::vector<std::string> &cOptions, Text site, Diagnostics &diag,
       Tree &tree, Shared &shared, Imported &imported) {
  auto command = headerCommand(target, cOptions);
  auto args = pointers(command);
  auto folders = includeFolders(cOptions);
  auto index = clang_createIndex(0, 0);
  CXTranslationUnit unit = nullptr;
  clang_parseTranslationUnit2FullArgv(
      index, path.string().c_str(), args.data(), args.size(), nullptr, 0,
      CXTranslationUnit_SkipFunctionBodies, &unit);
  std::string code;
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
      if (!includeProbes(tree.inputs[i], tree.consulted, folders))
        tree.untracked = "includes of " +
                         fs::path(tree.inputs[i]).filename().string() +
                         " cannot be tracked";
    if (!diag.errors) {
      Bindings bindings(path.string());
      auto top = clang_getTranslationUnitCursor(unit);
      clang_visitChildren(
          top,
          [](CXCursor c, CXCursor, CXClientData data) {
            static_cast<Bindings *>(data)->scan(c);
            return CXChildVisit_Continue;
          },
          &bindings);
      clang_visitChildren(
          top,
          [](CXCursor c, CXCursor, CXClientData data) {
            static_cast<Bindings *>(data)->name(c);
            return CXChildVisit_Continue;
          },
          &bindings);
      clang_visitChildren(
          top,
          [](CXCursor c, CXCursor, CXClientData data) {
            static_cast<Bindings *>(data)->add(c);
            return CXChildVisit_Continue;
          },
          &bindings);
      code = bindings.emit(shared, imported);
      if (!imported.conflict.empty())
        diag.error(site, imported.conflict);
    }
    clang_disposeTranslationUnit(unit);
  }
  clang_disposeIndex(index);
  return llvm::MemoryBuffer::getMemBufferCopy(code,
                                              path.string() + " (C imports)");
}

class Loader {
  Diagnostics &diag;
  Target target;
  const std::vector<std::string> &cOptions;
  std::set<fs::path> active, loaded;
  Shared shared;
  // The #c_import of each module that comes from a header.
  std::map<unsigned, Text> &cSites = merged.headers.sites;
  // For each header, the structs that only have a name in Alloy.
  std::map<unsigned, std::map<std::string, std::string>> places;
  std::map<std::string, std::string> aliases;
  // Functions that cannot be imported, and those of them that only headers of
  // the system declare.
  std::set<std::string, std::less<>> &cMissing = merged.headers.missing,
                                     &systemMissing =
                                         merged.headers.systemMissing;
  // Modules with the declarations of headers of the system.
  std::set<unsigned> &systemModules = merged.headers.system;
  std::shared_ptr<MacroReader> macros;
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
  // Only look at Alloy files.
  bool skipHeaders = false;
  unsigned modules = 0;
  // A module that a file imports by name.
  struct Named {
    fs::path file;
    // Empty for the whole module.
    Text item;
    Text alias;
  };
  struct File {
    unsigned module = 0;
    Id base = 0, root = 0, end = 0;
    bool c = false, generates = false;
    // Whether every object with this file has symbols or storage for it.
    bool owns = false;
    // Files imported by path join the program of the importer.
    std::vector<fs::path> parts;
    std::vector<Named> named;
    std::map<std::string, Text> declared;
  };
  std::map<fs::path, File> files;
  void visit(Tree tree, fs::path path) {
    active.insert(path);
    File self;
    std::vector<fs::path> headers;
    for (Id id : tree.nodes[tree.root].children) {
      auto &n = tree.nodes[id];
      if (n.kind != "import" && (n.kind != "c-import" || skipHeaders))
        continue;
      bool bare = n.value.front() != '"';
      auto local = bare ? std::string(n.value) + ".alloy" : std::string();
      auto name = bare ? Text(local) : n.value.substr(1, n.value.size() - 2);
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
        std::vector<fs::path> folders{path.parent_path()};
        if (n.kind == "c-import")
          for (auto &folder : includeFolders(cOptions))
            folders.push_back(folder);
        for (auto &folder : folders) {
          merged.consulted.push_back((folder / name).string());
          file = fs::canonical(folder / name, ec);
          if (!ec && fs::is_regular_file(file, ec))
            break;
        }
      }
      if (ec || !fs::is_regular_file(file, ec)) {
        diag.error(n.span, "cannot read import " + std::string(name));
        return;
      }
      if (active.contains(file)) {
        diag.error(n.span, "cyclic import");
        return;
      }
      if (n.kind == "c-import" && !std::ranges::contains(headers, file))
        headers.push_back(file);
      if (n.children.empty())
        self.parts.push_back(file);
      else {
        auto &as = tree.nodes[n.children.back()];
        auto &first = tree.nodes[n.children.front()];
        self.named.push_back(
            {file, first.kind == "import-name" ? first.value : Text{},
             as.value});
      }
      if (loaded.contains(file))
        continue;
      if (active.size() >= 64) {
        diag.error(n.span, "import nesting limit exceeded");
        return;
      }
      std::unique_ptr<llvm::MemoryBuffer> buffer;
      Imported imported;
      if (n.kind == "c-import") {
        buffer = header(file, target, cOptions, n.span, diag, merged, shared,
                        imported);
        aliases.merge(imported.aliases);
        merged.unavailable.merge(imported.unavailable);
        (imported.system ? systemMissing : cMissing).merge(imported.functions);
      } else if (diag.documents && diag.documents->contains(file.string()))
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
      for (auto &fn : sub.nodes)
        if (auto it = imported.symbols.find(std::string(fn.value));
            fn.kind == "prototype" && it != imported.symbols.end())
          fn.symbol = diag.rename(fn.value, it->second);
      visit(std::move(sub), file);
      if (diag.errors)
        return;
      if (n.kind == "c-import") {
        cSites[modules] = n.span;
        places[modules] = std::move(imported.places);
        if (imported.system)
          systemModules.insert(modules);
      }
    }
    active.erase(path);
    loaded.insert(path);
    // Preserve postorder node IDs within each module. Every span stays in
    // its own SourceMgr buffer, so diagnostics point at the imported file.
    Id base = merged.nodes.size();
    ++modules;
    self.module = modules;
    self.base = base;
    self.root = base + tree.root;
    self.end = base + tree.nodes.size();
    self.generates = std::ranges::any_of(
        tree.nodes, [](auto &n) { return n.kind == "generator"; });
    self.owns = std::ranges::any_of(tree.nodes,
                                    [](auto &n) {
                                      return n.exported && n.kind == "function";
                                    }) ||
                std::ranges::any_of(tree.nodes[tree.root].children, [&](Id id) {
                  auto kind = tree.nodes[id].kind;
                  return kind == "mut" || kind == "shared" ||
                         kind == "protected" || kind == "event" ||
                         kind == "interrupt" || kind == "executor";
                });
    if (!headers.empty()) {
      if (!macros)
        macros = std::make_shared<MacroReader>(target, cOptions);
      macros->imports.emplace(modules, std::move(headers));
    }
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
    files[path] = std::move(self);
  }
  // Everything that `file` can name: its own declarations and those of the
  // files that it imports by path.
  std::vector<fs::path> visible(const fs::path &file) const {
    std::vector<fs::path> out{file};
    for (size_t i = 0; i < out.size(); ++i)
      for (auto &part : files.at(out[i]).parts)
        if (!std::ranges::contains(out, part))
          out.push_back(part);
    return out;
  }
  std::vector<Node> nodesOf(const File &file) const {
    std::vector<Node> out(merged.nodes.begin() + file.base,
                          merged.nodes.begin() + file.end);
    for (auto &n : out)
      for (auto &child : n.children)
        child -= file.base;
    return out;
  }
  // Gives modules that are only imported by name their own names. Files that
  // belong to the program as well are compiled with it and keep theirs.
  void separate(const fs::path &entry) {
    if (std::ranges::none_of(files,
                             [](auto &f) { return !f.second.named.empty(); }))
      return;
    auto program = visible(entry);
    std::map<std::string, std::string> c;
    std::map<fs::path, std::string> prefixes;
    // Names that the compiler makes up begin with "alloy.".
    std::set<std::string> taken{"alloy"};
    std::map<std::string, Text> exports;
    std::map<std::string, std::set<fs::path>> aliased;
    for (auto &[path, file] : files)
      for (auto &[target, item, alias] : file.named)
        if (item.empty())
          aliased[std::string(alias)].insert(target);
    // Messages and reflection show the prefix, so a name must not mean another
    // module in any file.
    auto free = [&](const std::string &name, const fs::path &path) {
      auto it = aliased.find(name);
      return !taken.contains(name) &&
             (it == aliased.end() ||
              (it->second.size() == 1 && it->second.contains(path)));
    };
    for (auto &[path, file] : files) {
      auto nodes = nodesOf(file);
      bool header = !nodes.empty() && cSites.contains(file.module);
      file.c = header;
      for (auto &[name, id] : declaredNames(nodes, file.root - file.base)) {
        if (header || nodes[id].kind == "prototype")
          c[std::string(name)] = name;
        else
          file.declared.emplace(name, nodes[id].value);
        if (nodes[id].kind == "function" && nodes[id].exported)
          if (auto [it, fresh] = exports.emplace(name, nodes[id].value);
              !fresh) {
            diag.error(nodes[id].value,
                       "duplicate declaration of '" + std::string(name) +
                           "', which another module exports as well");
            diag.previous(it->second);
          }
      }
      if (header || std::ranges::contains(program, path)) {
        prefixes[path] = {};
        continue;
      }
      auto stem = path.stem().string(), name = stem;
      if (!free(name, path))
        for (auto &[alias, targets] : aliased)
          if (targets.contains(path) && free(alias, path)) {
            name = alias;
            break;
          }
      for (unsigned i = 2; !free(name, path); ++i)
        name = stem + "#" + std::to_string(i);
      taken.insert(name);
      prefixes[path] = name + ".";
    }
    for (auto &[alias, name] : aliases)
      c[alias] = alias;
    for (auto &[name, why] : merged.unavailable)
      c[name] = name;
    for (auto &[path, file] : files) {
      if (file.c)
        continue;
      auto scope = std::make_shared<Scope>();
      scope->prefix = prefixes.at(path);
      scope->elsewhere = !scope->prefix.empty();
      auto reachable = visible(path);
      for (auto &part : reachable) {
        auto &other = files.at(part);
        if (scope->elsewhere && other.generates && !scope->generated)
          scope->generated = prefixes.at(part);
        if (part != path && !other.c)
          for (auto &[name, at] : other.declared)
            scope->names.emplace(name, prefixes.at(part) + name);
      }
      if (scope->elsewhere)
        for (auto &[name, meaning] : c)
          scope->names.emplace(name, meaning);
      std::map<Text, const Named *> given;
      for (auto &import : file.named) {
        auto &[target, item, alias] = import;
        std::optional<std::string> generated, found;
        // The name of a module cannot stand for anything else.
        auto [earlier, first] = given.emplace(alias, &import);
        if (auto &other = *earlier->second;
            !first && (item.empty() || other.item.empty()) &&
            (item != other.item || target != other.file)) {
          diag.error(alias,
                     "duplicate declaration of '" + std::string(alias) + "'");
          diag.previous(other.alias);
          continue;
        }
        if (item.empty())
          scope->modules.emplace(alias);
        for (auto &part : visible(target)) {
          auto &other = files.at(part);
          if (other.c)
            continue;
          if (other.generates && !generated)
            generated = prefixes.at(part);
          for (auto &[name, at] : other.declared)
            if (item.empty())
              scope->names.emplace(std::string(alias) + "." + name,
                                   prefixes.at(part) + name);
            else if (name == item && !found)
              found = prefixes.at(part) + name;
        }
        if (item.empty()) {
          if (generated)
            scope->open.emplace(alias, *generated);
          continue;
        }
        if (!found && generated)
          found = *generated + std::string(item);
        if (!found) {
          diag.error(item, "module '" + target.stem().string() +
                               "' does not declare '" + std::string(item) +
                               "'");
          continue;
        }
        auto own = file.declared.find(std::string(alias));
        auto [it, fresh] = scope->names.emplace(std::string(alias), *found);
        if (own != file.declared.end() || (!fresh && it->second != *found)) {
          diag.error(alias,
                     "duplicate declaration of '" + std::string(alias) + "'");
          if (own != file.declared.end())
            diag.previous(own->second);
        }
      }
      // Generated code can repeat the names that reflection gives.
      for (auto &[other, prefix] : prefixes)
        if (!prefix.empty())
          for (auto &[name, at] : files.at(other).declared)
            scope->names.emplace(prefix + name, prefix + name);
      if (diag.errors)
        return;
      merged.scopes[file.module] = scope;
      auto nodes = nodesOf(file);
      auto count = nodes.size();
      applyScope(nodes, file.root - file.base, *scope, diag);
      // Names of calls that were builtins come after the others.
      auto moved = [&](Id id) {
        return id < count ? file.base + id : merged.nodes.size() + id - count;
      };
      for (auto &n : nodes)
        for (auto &child : n.children)
          child = moved(child);
      for (size_t i = 0; i < count; ++i)
        merged.nodes[file.base + i] = std::move(nodes[i]);
      for (size_t i = count; i < nodes.size(); ++i)
        merged.nodes.push_back(std::move(nodes[i]));
    }
    std::erase_if(items, [&](Id id) {
      auto &n = merged.nodes[id];
      return n.elsewhere && (leftOut(n) || (n.kind == "function" &&
                                            n.value.ends_with(".main")));
    });
  }

  // The names that structs without one in C got give way to all others. What
  // uses such a struct is then left out, as if the header had the other name.
  void yield() {
    auto unnamed = [&](Id id, const std::string &name) {
      auto header = places.find(merged.nodes[id].module);
      return header != places.end() && header->second.contains(name);
    };
    std::set<std::string> others;
    for (auto &[alias, name] : aliases)
      others.insert(alias);
    for (Id item : items) {
      auto &n = merged.nodes[item];
      if (n.kind != "struct" || !unnamed(item, std::string(n.value)))
        others.insert(std::string(n.value));
      if (n.kind == "foreign" || n.kind == "unsafe" || n.kind == "insert" ||
          n.kind == "test" || n.kind == "interrupt")
        for (Id child : n.children)
          others.insert(std::string(merged.nodes[child].value));
    }
    // The reason for each struct that is left out, and the one to blame.
    std::map<std::string, std::pair<std::string, std::string>> lost, taken;
    for (auto &[module, names] : places)
      for (auto &[name, place] : names)
        if (others.contains(name))
          taken[name] = {takenName(name), "the struct of " + place};
    if (taken.empty())
      return;
    std::function<const std::pair<std::string, std::string> *(Id)> blame =
        [&](Id id) -> const std::pair<std::string, std::string> * {
      auto &n = merged.nodes[id];
      if (n.kind == "type") {
        std::string name(n.value);
        if (auto it = taken.find(name); it != taken.end() && unnamed(id, name))
          return &it->second;
        if (auto it = lost.find(name); it != lost.end())
          return &it->second;
      }
      for (Id child : n.children)
        if (auto found = blame(child))
          return found;
      return nullptr;
    };
    std::erase_if(items, [&](Id item) {
      auto &n = merged.nodes[item];
      return n.kind == "struct" && taken.contains(std::string(n.value)) &&
             unnamed(item, std::string(n.value));
    });
    auto refuse = [&](const std::string &what, const std::string &name,
                      const std::pair<std::string, std::string> &why) {
      merged.unavailable[name] = refusal(what + name, why.first, why.second);
    };
    for (bool changed = true; changed;)
      changed = std::erase_if(items, [&](Id item) {
        auto &n = merged.nodes[item];
        if (n.kind != "struct" || !cSites.contains(n.module))
          return false;
        auto why = blame(item);
        if (!why)
          return false;
        std::string name(n.value);
        lost[name] = *why;
        refuse("C struct ", name, *why);
        return true;
      });
    for (Id item : items) {
      auto &block = merged.nodes[item];
      if (block.kind == "foreign" && cSites.contains(block.module))
        std::erase_if(block.children, [&](Id fn) {
          auto why = blame(fn);
          if (!why)
            return false;
          std::string name(merged.nodes[fn].value);
          refuse("C function ", name, *why);
          (systemModules.contains(block.module) ? systemMissing : cMissing)
              .insert(name);
          return true;
        });
    }
    std::erase_if(aliases, [&](auto &alias) {
      auto why = lost.find(alias.second);
      if (why == lost.end())
        return false;
      refuse("C struct ", alias.first, why->second);
      return true;
    });
  }

  // Typedef names of imported structs, which must not name anything else.
  void alias() {
    std::map<std::string_view, Id> declared;
    for (Id item : items) {
      auto &n = merged.nodes[item];
      if (n.kind == "foreign" || n.kind == "unsafe")
        for (Id fn : n.children)
          declared.emplace(merged.nodes[fn].value, fn);
      else if (n.kind != "prototype-check")
        declared.emplace(n.value, item);
    }
    for (auto &[alias, name] : aliases) {
      if (auto it = declared.find(alias); it != declared.end()) {
        diag.error(merged.nodes[it->second].span,
                   "duplicate declaration of '" + alias +
                       "', which a C typedef gives struct " + name);
        continue;
      }
      auto record = declared.find(name);
      if (record != declared.end())
        merged.aliases.emplace(alias, merged.nodes[record->second].value);
    }
  }

public:
  Loader(Diagnostics &diag, Target target,
         const std::vector<std::string> &cOptions)
      : diag(diag), target(target), cOptions(cOptions) {}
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
    if (!diag.errors)
      separate(file);
    if (!diag.errors) {
      yield();
      pairPrototypes(merged, items, 0, diag);
      alias();
    }
    merged.root = merged.nodes.size();
    merged.nodes.push_back({"module", {}, span, std::move(items)});
    resolveAliases(merged);
    preferDeclared(merged);
    if (macros)
      merged.macro = [macros = macros](unsigned module, Text name) {
        return macros->find(module, name);
      };
    return std::move(merged);
  }
  std::vector<std::string> separateModules(Tree tree, Text path) {
    skipHeaders = true;
    auto span = tree.nodes[tree.root].span;
    std::error_code ec;
    auto entry = fs::weakly_canonical(fs::absolute(path, ec), ec);
    entryDir = entry.parent_path();
    visit(std::move(tree), entry);
    if (diag.errors)
      return {};
    auto program = visible(entry);
    std::set<fs::path> named, inside;
    for (auto &[from, file] : files)
      for (auto &import : file.named)
        if (!std::ranges::contains(program, import.file))
          named.insert(import.file);
    for (auto &module : named)
      for (auto &part : visible(module))
        if (part != module)
          inside.insert(part);
    std::vector<std::string> out;
    // The object that each file is compiled into.
    std::map<fs::path, fs::path> owners;
    auto add = [&](const fs::path &module) {
      bool needed = false;
      for (auto &part : visible(module)) {
        auto &file = files.at(part);
        needed |= file.owns || file.generates;
        if (!file.owns)
          continue;
        if (auto [it, fresh] = owners.emplace(part, module); !fresh)
          diag.error(span, part.filename().string() +
                               " would be compiled into the objects of both " +
                               it->second.filename().string() + " and " +
                               module.filename().string() +
                               ", each with its own functions and variables. "
                               "Import it by name in one of them");
      }
      return needed;
    };
    add(entry);
    for (auto &module : named)
      if (!inside.contains(module) && add(module))
        out.push_back(module.string());
    return out;
  }
};
} // namespace
std::vector<std::string> separateModules(Tree tree, Text path, Target target,
                                         Diagnostics &diag) {
  return Loader(diag, target, {}).separateModules(std::move(tree), path);
}
// The many functions of the system give way to whatever else has their name,
// unless it is exported like them.
void pairPrototypes(Tree &tree, std::vector<Id> &items, Id first,
                    Diagnostics &diag) {
  auto &c = tree.headers;
  // Loader::separate has compared the exports that are written in files.
  std::map<Text, Id> exports;
  for (Id item : items) {
    auto &n = tree.nodes[item];
    if (!first || n.kind != "function" || !n.exported)
      continue;
    auto [it, fresh] = exports.emplace(n.elsewhere ? n.symbol : n.value, item);
    auto &other = tree.nodes[it->second];
    if (fresh || (!n.elsewhere && !other.elsewhere))
      continue;
    diag.error(n.value, "duplicate declaration of '" + std::string(it->first) +
                            "', which another module exports as well");
    diag.previous(other.value);
  }
  std::map<Text, Id> definitions, elsewhere;
  for (Id item : items) {
    if (item < first)
      continue;
    auto &n = tree.nodes[item];
    // The object of a module has the function, so C calls keep the prototype.
    if (n.kind == "function" && n.elsewhere && n.exported)
      elsewhere.emplace(n.symbol, item);
    else if (n.kind == "function")
      definitions.emplace(n.value, item);
    if (n.kind == "unsafe")
      for (Id fn : n.children)
        definitions.emplace(tree.nodes[fn].value, fn);
  }
  std::set<Text> taken, compared;
  for (Id item : items) {
    if (item < first)
      continue;
    auto &n = tree.nodes[item];
    if (n.kind == "unsafe" ||
        (n.kind == "foreign" && !c.system.contains(n.module)))
      for (Id fn : n.children)
        taken.insert(tree.nodes[fn].value);
    else if (n.kind == "insert" || n.kind == "test")
      // #insert f(u8) as name;
      taken.insert(tree.nodes[n.children.back()].value);
    else if (n.kind != "foreign")
      taken.insert(n.value);
  }
  auto exported = [&](Text name) {
    auto it = definitions.find(name);
    return it != definitions.end() && tree.nodes[it->second].exported;
  };
  std::vector<Node> checks;
  for (Id item : items) {
    auto &block = tree.nodes[item];
    if (block.kind != "foreign" || !c.sites.contains(block.module))
      continue;
    std::vector<Id> kept;
    for (Id fn : block.children) {
      auto name = tree.nodes[fn].value;
      // The definition of an exported function is compared once.
      if (c.system.contains(block.module) &&
          !(exported(name) ? compared : taken).insert(name).second)
        continue;
      if (auto it = elsewhere.find(tree.nodes[fn].value); it != elsewhere.end())
        checks.push_back({"prototype-check",
                          tree.nodes[it->second].value,
                          c.sites.at(block.module),
                          {fn}});
      if (definitions.contains(tree.nodes[fn].value))
        checks.push_back({"prototype-check",
                          tree.nodes[fn].value,
                          c.sites.at(block.module),
                          {fn}});
      else
        kept.push_back(fn);
    }
    block.children = std::move(kept);
  }
  for (auto &check : checks) {
    items.push_back(tree.nodes.size());
    tree.nodes.push_back(std::move(check));
  }
  for (auto &[name, id] : definitions)
    if (auto it = tree.unavailable.find(name);
        it != tree.unavailable.end() &&
        (c.missing.contains(it->first) ||
         (c.systemMissing.contains(it->first) && tree.nodes[id].exported)))
      diag.error(tree.nodes[id].value, "cannot check " + std::string(name) +
                                           " against its C prototype. " +
                                           it->second);
}
Tree loadImports(Tree tree, Text path, Target target, Diagnostics &diag,
                 const std::vector<std::string> &cOptions) {
  return Loader(diag, target, cOptions).load(std::move(tree), path);
}
} // namespace alloy
