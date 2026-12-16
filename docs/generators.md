# Compile-time declaration generators

Use a module-level `#run` block to create declarations. For example, this
generator creates an offset constant for every field in a packet.

```alloy
Packet :: struct { tag: u8; value: u32; }

#meta offset_constant :: (field) {
    key := "OFFSET_" + upper(field.name);
    return syntax(key + " :: offset_of(Packet, " + field.name + ");");
}

#run {
    for field in fields(Packet) {
        #insert offset_constant(field);
    }
}

#assert(OFFSET_TAG == 0);
#assert(OFFSET_VALUE == 4);
```

The generator works with field names. The generated `offset_of` expressions
run later, when LLVM knows the target layout. This keeps padding and alignment
decisions in one place. See the [layout example](../examples/metaprogramming/layout.alloy)
for a generated lookup table as well.

## Order of execution

1. Alloy parses the input and loads its imports, once per canonical file.
2. It collects module declarations and `#meta` helpers. Each `#run` block gets
   its own scope and sees the same original declarations, including later
   declarations and imports. Blocks run in merged source order.
3. `syntax(text)` parses complete module declarations into a syntax tree.
   `#insert tree;` splices fresh copies into the module at the block's position.
   `#insert text;` parses and inserts in one step. Generated imports, new
   helpers and additional generator blocks are rejected.
4. Each [`#if`](language.md#code-for-some-builds-only) in a function keeps one
   branch. Like a `#run` block, its condition only sees the original declarations,
   but the branches can use generated ones. Inserted code can contain `#if` too.
5. Generic specializations expand after that. `alloyc expand` shows
   this tree. `parse` and `ast` stop before running generators.
6. `check`, `test`, `ir`, `object` and `build` check the resulting declarations
   for type errors, moves, borrow conflicts and unsafe operations. Ordinary
   typed `#run expression` evaluation still happens after these checks.
   Generators, their scratch storage and the XML parser stay on the build host.

A generated `#export` function takes the place of a C prototype with its name and
is checked against it, like a [written one](language.md#import-c-headers).

Generated identifiers resolve in ordinary module scope. Prefix generated
names to avoid collisions. Use `identifier(text)` for data that becomes a
name and `quote(text)` for data that becomes a string literal. Treat code
passed to `syntax` or `#insert` as source code, including any `#unsafe` it
contains. Prefer [structured declarations](#structured-declarations) when
names or values come from a file.

## Writing a generator

Generator values are checked as the block executes. They include
integers from -2^63 to 2^64 - 1, booleans, byte strings, lists, declaration references,
XML elements, syntax trees and structured declarations. The interpreter supports the following
statements inside generator blocks and helpers.

- Inferred bindings such as `x := 1;`, `mut i := 0;` and `N :: 16;`.
  Types are inferred at execution time. Reassignment requires `mut` and
  preserves the value kind. Indexed writes store one byte in a mutable buffer.
- `if (condition) { ... } else { ... }` and `while (condition) { ... }`.
- `for i in first..end { ... }` with an exclusive upper bound, or
  `for item in sequence { ... }` over a list or the bytes of a string.
  Iteration uses a snapshot and the loop variable is immutable.
- `break;` and `continue;` for the innermost loop.
- `#assert(condition);`, `#assert(condition, message);`, `#error(message);`
  and `#warning(message);`. Assertions evaluate the message only on failure.
- `return value;` in a `#meta` helper. Helpers accept immutable positional
  arguments, can call other helpers, and must return a value on an executed
  path. They cannot capture the caller's locals. Only the outer `#run`
  block may insert declarations.

Integer addition, subtraction and multiplication check overflow. Division rounds
toward zero, and dividing by zero is an error. Shifts, rotates, bitwise and wrapping
operations use 64-bit words without a sign, so a negative operand is an error, and
so is a shift of 64 or more. Logical operators short-circuit. String `+` concatenates bytes. Use
`.len` and `[index]` on strings and lists, and `[start..end]` on strings.
A string index gives an unsigned byte. A slice copies the selected bytes.
`[a, b]` makes a list of any values and `[]` an empty one. `+` joins two lists,
and `list += [item];` extends a mutable list. Lists nest up to 64 levels.
The generator can call builtins and `#meta` helpers. Use the separate
[typed evaluator](language.md#compile-time-execution) to call ordinary
Alloy functions at compile time.

## Builtins

| Operation | Result |
|---|---|
| `target()`, `pointer_bits()` | CLI target triple or `"host"`, and target pointer width |
| `float_abi()` | `"hard"` with `--float-abi=hard`, otherwise `"soft"` |
| `basepri()` | The value of [`--basepri`](critical.md#let-urgent-interrupts-through), or 0 |
| `cpu()` | The [core](projects.md#cores-and-extensions), such as `"cortex-m33+nodsp"`, or `""` on the host and RV32IM |
| `c_macro("NAME")`, `c_defined("NAME")` | Value of an integer [C macro](#c-macros) or enum member, and whether a macro is defined |
| `declarations()`, `decl("Packet")` | Original named module declarations in source order, or a single declaration |
| `fields(Packet)`, `params(read)`, `variants(Mode)` | Struct fields, function parameters or enum/union variants in declaration order. A name string also works, and so does a [C typedef](language.md#imports) of a struct. |
| `read_file(path)` | Binary contents of a regular file relative to the file containing this call |
| `alloc(n)` | Zeroed byte buffer. Copies preserve independent values. |
| `byte_array(data)` | Array literal source such as `[0,1,255]` |
| `str(x)`, `parse_int(text)` | String form of an integer, boolean or bytes, and decimal or `0x` integer parsing, with `-` for negative ones |
| `trim(s)`, `upper(s)`, `lower(s)` | Whitespace trimming and ASCII case conversion |
| `contains(s, sep)`, `split(s, sep)`, `replace(s, sep, value)` | Substring test, list of pieces including empty ones, or all non-overlapping replacements. Separators must be nonempty. |
| `identifier(s)`, `quote(s)`, `syntax(s)` | Validated identifier, escaped string literal source, or parsed declaration tree |
| `xml(s)` | Root element of a UTF-8 XML document without a DTD |
| `read_xml(path)` | Root element of an XML file, under the same path rules as `read_file` but with a larger size limit |
| `xml_attribute(node, name)` | Attribute value, or an empty string if it is absent |
| `xml_children(node, name)`, `xml_child(node, name)` | Direct matching children or exactly one matching child |
| `xml_text(node, name)` | Trimmed plain text of exactly one named child |

Reflected declarations expose `.name`, `.kind`, `.source` and `.type`.
The type is source spelling for annotated values, fields, registers,
parameters, variant payloads and function returns. Implicit void returns
give `"void"`. Unavailable types give an empty string. Reflection runs
before inference and sees neither generated declarations nor instantiated
generic bodies.

## Structured declarations

These builtins create a declaration from separate parts. Pass the result, or
a list of results, to `#insert`.

```alloy
#run {
    mut out := [];
    for name in split(trim(read_file("channels.txt")), ",") {
        out += [constant_decl(upper(trim(name)) + "_MASK", "u32", 1 << out.len)];
    }
    #insert out;
    #insert struct_decl("Sample", [["channel", "u8"], ["reading", "i32"]]);
}
```

| Builtin | Declaration |
|---|---|
| `constant_decl(name, type, value)` | `name: type : value;`, or `name :: value;` for an empty type |
| `table_decl(name, type, values)` | `name: [N]type = [...];` with the length of the list |
| `register_decl(name, access, address, type)` | `#register(access, address) name: type;` |
| `struct_decl(name, fields)` | A struct from a list of `[name, type]` pairs |
| `enum_decl(name, storage, members)` | An enum from a list of `[name, value]` pairs |

Names must be Alloy identifiers. A value is an integer, boolean, string or
nested list, and strings become escaped literals. A type is a type name, a
`type_info` descriptor or a reflected declaration, and a type string cannot
contain anything that ends a declaration. It can be a function pointer such as
`*(u32) -> bool`. Data passed to these builtins can
therefore never add other code. Floating-point values, functions
and attributes still need `syntax`.

## Error locations

An error in a generator, or later in the code it generated, lists the input
that caused it, the generation site and the calls leading there. Duplicate
names also show the earlier declaration with its own input and call sites.

```text
main.alloy:2:12: error: invalid generated identifier 'BAD-NAME_ID'
names.txt:3:3: note: input is here
main.alloy:4:33: note: called from here
main.alloy:6:58: note: called from here
```

Text from `read_file` keeps its position through slicing, joining, splitting,
trimming, replacing and case conversion. XML text points to its element, or
to the line of it. Integers carry no position, so an error about a number
shows the inputs of the declaration's name.

## Example device description

[device.alloy](../examples/metaprogramming/device.alloy) reads
[demo.svd](../examples/metaprogramming/demo.svd) for a fictional timer. The
reusable part is [std/svd.alloy](../std/svd.alloy), which resolves inherited
properties, arrays and clusters and separates write-one-to-clear registers.
See [register generation](svd.md) for vendor files and the supported subset.

```sh
build/alloyc expand --target=thumbv8m.main-none-eabi examples/metaprogramming/device.alloy
build/alloyc ir --target=thumbv8m.main-none-eabi examples/metaprogramming/device.alloy
build/alloyc test examples/metaprogramming/device.alloy
```

## Input and resource limits

File names must be relative. The resolved path must remain under the
calling source file's directory, including through symlinks. Standard
input uses the working directory. Imported helpers resolve paths at their
own definition. This restriction applies to `read_file` and `read_xml`.
Existing module imports have their own resolution rules. Generators have no
file-writing, process or network API. A compilation reads each file once.

Pass `--depfile=PATH` to `object` or `build` to record every file that
determined the output. This covers Alloy modules, package manifests, C
headers, linked C files and the files generators actually opened. The rule
works with Make and Ninja, and is written only after a successful build.

```sh
build/alloyc object --depfile=build/device.d --target=thumbv8m.main-none-eabi examples/metaprogramming/device.alloy build/device.o
```

Limits are shared across a compilation. The interpreter allows 2,000,000
steps, 256 nested expressions and blocks, 64 active helper calls and 65,536
entries per list. It charges 16 MiB cumulatively for byte operations and
list entries. This budget does not measure total compiler memory. Each file,
allocation via `alloc`, XML string or generated source is limited to 1 MiB.
Files opened with `read_xml` may total 32 MiB, outside the 16 MiB budget.
Parsing one needs several times its size in host memory.
Up to 1,024 syntax parses, 200,000 generated tokens and 200,000 inserted
nodes are allowed. Neighbouring structured declarations in one inserted list
share a parse. A generator can issue up to 32 warnings. Diagnostic
messages may contain up to 4,096 bytes and cannot contain a zero byte.

## C macros

A C build often configures a module with macros. `c_macro("NAME")` gives the
value of a macro, and `c_defined("NAME")` tells whether there is one, as
`defined` does in C.

```alloy
#c_import "meter.h";
#run {
    mut gains := "GAINS_LPC55";
    if (c_defined("METER_TYPE_A") && c_macro("METER_TYPE_A") == 1) { gains = "GAINS_A"; }
    #insert syntax("gain :: (i: usize) -> u32 { return " + gains + "[i]; }");
}
```

- The macros come from the headers that the module itself imports with
  `#c_import`, what they include, and `-D`. A module without such an import
  cannot ask. Each header counts as it is at its end, and if two of them
  disagree, `c_macro` is an error.
- Clang evaluates the macro for the selected target, so it can use `sizeof`,
  casts, enum members and other macros. The result must be an integer constant.
  Other macros, and those that take arguments, only work
  with `c_defined`.
- `c_macro("GREEN")` also gives the value of a member of an enum. It is no macro,
  so `c_defined("GREEN")` is false.
- `c_macro` of an undefined macro is an error, while `#if` in C takes it as 0.
- Macros are not names in Alloy. To check a constant against one, see
  [`#export`](language.md#imports).

To choose between statements in a function, use
[`#if`](language.md#code-for-some-builds-only) with the same builtins.

### Leave out a file

A C file with `#if` around its contents is empty in some builds. An Alloy module
can insert the contents instead:

```alloy
// tracking.alloy
#c_import "config.h";
#import "filter.alloy";
#run {
    if (c_macro("TRACKING") != 0) { #insert read_file("tracking.inc"); }
}
```

Generators run after all files have been read, so they cannot insert an
`#import`, `#c_import` or `#run` block. `tracking.inc` uses the imports of
`tracking.alloy`, which apply to every build: what `filter.alloy` exports is
always compiled. Without the ending `.alloy`, tools that search a directory, such
as `lint`, do not take the inserted file for a module of its own.

## Target type descriptors

`type_info(Packet)` returns a compile-time value. You can pass descriptors to
`#meta` helpers, store them in bindings and compare them for type identity.
`type_info(int) == type_info(i32)` holds. The input can also be a type name
string, a reflected field or an existing descriptor. The type pass resolves
original module types before generated declarations and generic specialization.
Use the existing `size_of` queries in inserted code for generated types.

```alloy
#run {
    info := type_info(Packet);
    #print(info.name + " occupies " + str(info.size) + " bytes");
    for field in info.fields {
        #print(field.name + " at " + str(field.offset) + " has type " + field.type.name);
    }
}
```

- `.name`, `.kind`, `.size` and `.alignment` describe the canonical type.
  Sizes, alignments and field offsets use LLVM's selected target layout.
- `.fields` yields struct fields with typed `.type` descriptors. The earlier
  `fields(Packet)` API still gives the original source spelling for `.type`.
  `.variants` yields named enum or union variants. Enum `.value` follows
  explicit discriminants and implicit numbering.
- Arrays have `.length` and `.layout` (`"soa"` or `"aos"`). Arrays, slices,
  pointers and references have `.element`. Mutable pointers, references and
  slices report `.mutable`.
- A [function pointer](language.md#function-pointers) is a pointer whose
  `.element` has the kind `"function"`. A function itself has size zero here.
- A struct from `#c_import` can be named by its tag or a typedef. `.name` gives
  the tag, if it has one. If Alloy cannot import the struct, the error says why.
- Declarations expose `.file`, `.line`, `.column` and binding `.mutable`.
  A field can carry user attributes such as `#units("mV") #range(0, 3300)`.
  Iterate `.attributes` in source order. Each attribute supplies `.name` and
  `.args` as strings, with string escapes decoded. Attributes have no automatic
  enforcement or runtime cost.
- `#print(string);` prints to stderr during generation, up to 256 messages.

## Field iteration and runtime lookup

```alloy
#reflect
Pair :: struct { left: u32; right: u32; }

clear :: (p: &mut Pair) {
    #for field in type_info(Pair).fields {
        p.[field] = 0;
    }
}
```

In ordinary functions, `#for` expands after generic specialization. Each
field gets a separate scope. `field.index`, `field.name`, `field.offset`
and `p.[field]` become ordinary literals, layout queries or named accesses.
Access requires the specified struct and obeys the usual borrowing and
mutability rules. See [type_info.alloy](../examples/type_info.alloy).

Only runtime lookup requires `#reflect`. Use `field_name(Pair, i)` and
`field_type(Pair, i)` for immutable byte strings or `field_offset(Pair, i)`
for a byte offset. Indices start at zero and are bounds checked. Iterate
up to `field_count(Pair)`. A lookup emits one shared read-only table per
queried struct containing two slices and a target-sized offset per field,
plus string data. Merely marking the struct emits no table.
