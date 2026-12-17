# Alloy language draft 0.1

This is the reference. To learn the language, start with
[getting started](getting-started.md).

The `parse` command accepts the grammar below. The `check` command also
applies the following preliminary static checks.

## Bindings and safety

```c
x := 32.0f;           // inferred immutable binding
y: int = 12;          // explicitly typed immutable binding
mut count := 0;       // inferred mutable binding
mut delta: int = 1;   // explicitly typed mutable binding
LIMIT :: 256;         // compile-time constant
WIDTH: usize : 8;     // explicitly typed constant
```

Bindings and parameters are immutable by default. Only a definition with
`mut` permits reassignment. All bindings require an initializer. A mutable
parameter permits changing the local parameter. An exclusive reference
(`&mut T`) permits changing its referent independently of whether the
reference binding can be reassigned. A shared reference (`&T`) permits reads.

```c
#foreign "C" {
    send_byte :: (value: u8);
    read_byte :: () -> u8;
}

echo :: () {
    value := #unsafe read_byte();
    #unsafe {
        send_byte(value);
    }
}
```

C prototypes are implicitly unsafe. Calls to foreign or explicitly unsafe
functions and raw pointer dereferences require an unsafe context. The prefix
form covers one unary operand including its postfix operations. Use a block
for multiple statements. A function marked `#unsafe` places obligations on
its caller. Operations inside its body still require explicit unsafe contexts.
Ownership and type rules continue to apply inside unsafe contexts.

A `mut` at module scope, such as `mut count: u32 = 0;`, is a global variable. Its
type cannot need `Drop`. Direct access to it also requires `#unsafe`. The
compiler assumes that nothing else changes it meanwhile, so a loop that waits
for an interrupt to set it may never end. Share such a value with
[`#shared`](critical.md) or an event instead. Unsafe contexts
preserve checks on types and mutability. The checker rejects assignments to
immutable bindings and fields, writes through read-only pointers or shared
references, and attempts to take a mutable reference to an immutable location.

## Names and control flow

Functions, foreign prototypes and structures are visible throughout the module.
Module value initializers see previously declared values. Function bodies see
all module bindings. Parameters and the outer function block share a scope.
Each nested block creates a scope. A declaration can shadow an outer name,
and its initializer sees the outer binding. Duplicates in one scope are errors.

Functions are private to the object that Alloy builds: the optimizer can
inline them or leave them out, and C code cannot call them by name.
`#export` makes a function a global symbol that C, startup code or another
linker input can call:

```alloy
#export firmware :: (status: &mut u32) { run(status); }
#export #unsafe copy_out :: (to: *mut u8, count: usize) { fill(to, count); }
```

A function named `main`, [interrupt handlers](#cortex-m-interrupts-and-shared-words)
and C prototypes are global without it. `#export` takes neither generic nor
async functions. C can also reach a private function through a
[function pointer](#function-pointers). On a constant, `#export` compares it
with a [C macro](#imports).
The name `_` discards a value, as in `_ := next();` or for a parameter. It can
be used repeatedly and cannot be read.
The checker currently requires function and structure definitions at module
scope. Alloy code calls functions by name, through
[trait objects](#borrowed-trait-objects) or, with `#unsafe`, through
[function pointers](#function-pointers).

A missing result annotation means `void`. Calls must match the declared arity
and parameter types. Conditions must be `bool`. A non-void function must
return a matching value on every path. Both branches of an `if` can establish
this. The checker conservatively assumes a loop may execute zero times, except
for `while (true)`.

## Provisional type rules

- Integer types are `i8`, `i16`, `i32`, `i64`, their unsigned counterparts,
  `isize` and `usize`. The aliases `int` and `uint` mean `i32` and `u32`,
  and `c_long` and `c_ulong` the integers that C uses for `long` and
  `unsigned long`: 32 bits on embedded targets and Windows, 64 bits on Linux.
  The size types have the selected pointer width, 32 bits on the three
  supported embedded targets. Integer literals default to `i32` and can take an expected
  integer type from a declaration, return, call, assignment or binary operand.
  Arithmetic on literals alone does the same, so `(1 << 40) / n` is an `i64` if
  `n` is one.
- Floats default to `f64`. An `f` suffix selects `f32`. An unsuffixed float can
  also take an expected `f32` type. A literal too large for its type, or so small
  that it would become zero, is an error. So is one with more than 2000
  characters. Typed numeric values require matching
  types. There is no automatic widening or narrowing. Use
  [`widen`, `narrow` and `wrap`](#convert-numbers).
- Strings have type `[]u8`. The literal `null` needs a raw pointer context.
  A pointer to `void` is permitted but cannot be dereferenced. A `*mut T`
  can be passed, returned, assigned or stored where a `*T` is expected.
- The checker accepts literals, constants and supported unary and binary
  operations on them as constant initializers.
- An array size or repeat count can be a constant integer expression, such as
  `[HEADER + 2 * WORDS]u8`. It can use literals, constants and the operators
  `+ - * / % << >> & | ^`. It is computed with 64 bits and no step may be
  negative or overflow. Types can use module constants declared further down.
  Calls, `#run` and `size_of` are not available here.
- Arrays and slices use integer indices. The checker catches negative literal
  indices, constant offsets and slice bounds beyond the end of a fixed array,
  and constant slice ranges that end before they start. Field and
  index access can implicitly dereference one reference. A structure cannot
  recursively contain itself by value, even through a fixed array.

## Embedded tests

```c
#test double_negative :: () {
    x := -3;
    #assert(-x == 3);
}
```

At module scope, `#test` marks a named zero-argument function returning
`void`. Its name must be unique. The compiler checks its body in all modes
that perform semantic analysis. A test cannot be called directly. Only the
test runner emits test bodies, and it does not run the program entry point.

Inside a test, `#assert(expr);` evaluates a boolean
expression once at runtime. A false result fails that test immediately.
Reaching the end of the body or executing `return;` succeeds. Ordinary
mutability and `#unsafe` rules apply throughout the test. Tests run on the host
or [on a board](projects.md#tests-on-a-board).

## Host execution

The experimental LLVM backend evaluates logical `&&` and `||` with
short-circuit semantics. Integer addition, subtraction, multiplication and
negation check for overflow, unless they [wrap or
saturate](#wrapping-and-saturating-arithmetic). Integer division and remainder
check both a zero divisor and the signed minimum divided by negative one. A
violation traps in ordinary programs and fails the current test in the runner.
Floating-point operations use LLVM floating-point instructions. On an embedded
target they become calls of [runtime helpers](projects.md#runtime-helpers),
unless [`--float-abi=hard`](projects.md#floating-point-and-the-fpu) selects
the FPU.

## Limits of checking

The checker does not establish full reference safety, thread safety or
interrupt safety. The LLVM backend checks fixed-array indices at runtime.
Passing `check` is insufficient to establish memory safety or compatibility
with a particular C library.

Structs from [`#c_import`](#imports) have C's layout, and an Alloy definition
of a function that the header declares must match the prototype. Structs and
`#foreign` prototypes written by hand are not compared with C. The checker
cannot tell whether a pointer from C is valid, or whether C code uses the same
memory at the same time.

## Lexical rules

- Case-sensitive ASCII identifiers start with a letter or underscore and
  continue with letters, underscores or decimal digits. A directive starts
  with an adjacent `#` and identifier.
- Keywords are `mut return if else while true false null struct enum union match defer`. Type names
  are ordinary identifiers.
- Space, tab, CR, LF, line comments (`//`) and non-nesting block comments
  (`/* ... */`) separate tokens. The longest operator takes priority, so
  write `& &T` for nested shared references.
  Comments starting with `///` or `//!` are
  [documentation](tools.md#documentation-comments) and have no other effect.
- Integers use decimal digits or `0x` followed by hexadecimal digits.
  Decimal floats use a fractional part, an exponent, an `f` suffix or a
  combination, in that order. A decimal point requires digits on both sides.
  Exponents use `e` or `E`, an optional sign and one or more digits.
- Double-quoted strings occupy one line. Escapes are `\n`, `\r`, `\t`, `\0`,
  `\\` and `\"`.

## Grammar

Braces denote repetition, brackets denote optional elements, and quotes
denote literal tokens. The C ABI string token includes both double quotes.

```ebnf
module      = { declaration | foreign | "#unsafe" function | "#test" function
            | "#export" (["#unsafe"] function | constant)
            | "#interrupt" "(" integer ["," "urgent"] ")" function
            | "#shared" name ":" "u32" "=" integer ";"
            | "#protected" name ":" type "=" expr ";"
            | "#async" function | "#event" name ";" | "#executor" "(" integer ")" ";"
            | "#register" "(" ("ro" | "wo" | "rw") "," integer ")" name ":" type ";"
            | ("#import" | "#c_import") string ";"
            | "#import" (name ["." name] ["as" name] | string "as" name) ";" | "#assert" "(" expr ")" ";"
            | enumeration | trait | implementation | generic | insertion | "#run" generator_block
            | "#meta" name "::" "(" [name {"," name}] ")" generator_block } ;
generator_block = "{" { generator_statement } "}" ;
enumeration = name "::" "enum" [name] "{" member {"," member} [","] "}" ;
member      = name ["=" integer] ;
generic     = "#generic" "(" formal {"," formal} ")" (structure | ["#async" | "#unsafe"] function) ;
formal      = name ":" ("type" | "usize" | name {"+" name}) ;
trait       = "#trait" name "{" {["#unsafe"] signature (";" | block) | "type" name ";"} "}" ;
implementation = "#impl" name "for" name "{" {name "=" name ";" | "type" name "=" type ";"} "}" ;
insertion   = "#insert" name "(" argument {"," argument} ")" "as" name ";" ;
argument    = type | integer ;
declaration = binding | constant | function | structure | union ;
binding     = ["mut"] name (":=" | ":" type "=") expr ";" ;
constant    = name ("::" | ":" type ":") expr ";" ;
function    = signature block ;
signature   = name "::" "(" [param {"," param}] ")" ["->" type ["from" "(" name {"," name} ")"]] ;
param       = ["mut"] name ":" type ;
foreign     = "#foreign" '"C"' "{" {signature ";"} "}" ;
structure   = {"#opaque" | "#reflect"} name "::" "struct" "{" {name ":" type ";"} "}" ;
union       = name "::" "union" "{" variant {"," variant} [","] "}" ;
variant     = name ["(" type ")"] ;
arm         = ("." name ["(" pattern ")"] | pattern | ["-"] integer | "true" | "false") "=>" (block | expr) ;
pattern     = name | name ".{" [pattern {"," pattern}] "}" | "[" [pattern {"," pattern}] "]" ;
type        = name ["." name] | name "(" argument {"," argument} ")" | ("&" | "*") ["mut"] type | "&" ["mut"] "dyn" name
            | "*" "(" [type {"," type}] ")" ["->" type]
            | "Option" "(" type ")" | "Result" "(" type "," type ")"
            | "[" "]" ["mut"] type | [layout] "[" expr "]" type ;
layout      = "#aos" | "#soa" ;
block       = "{" {statement} "}" ;
statement   = declaration | "defer" expr ";" | "return" [expr] ";" | ("#unsafe" | "critical") block
            | "match" "(" expr ")" "{" arm {"," arm} [","] "}"
            | "#assert" "(" expr ")" ";" | "#trap" "(" string ")" ";"
            | conditional | chosen
            | "while" "(" expr ")" block | ("break" | "continue") ";"
            | "for" "(" name "in" (expr ".." expr | "&" ["mut"] unary) ")" block
            | expr [("=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" | "<<<=" | ">>>="
              | "+%=" | "-%=" | "*%=" | "+|=" | "-|=" | "*|=") expr] ";" ;
conditional = "if" "(" expr ")" block ["else" (block | conditional)] ;
chosen      = "#if" "(" expr ")" block ["else" (block | chosen)] ;
expr        = unary {binary unary} ;
unary       = await | ("#run" | "~" | "-" | "-%" | "!" | "*" | "&" ["mut"] | "#unsafe") unary
            | primary {postfix} ;
await       = "await" (name "(" [expr {"," expr}] ")" | "until" "(" name "," expr ")"
            | "yield" "(" ")") {postfix} ;
primary     = name | integer | float | string | "true" | "false" | "null"
            | "#exchange" "(" expr "," expr ")" | ("widen" | "narrow" | "wrap" | "cast") "(" type "," expr ")" | ("trunc" | "floor" | "ceil" | "round" | "copy" | "leading_zeros") "(" expr ")" | "dyn" "(" name "," expr ")"
            | "." name ["(" expr ")"]
            | name ["(" argument {"," argument} ")"] "." "{" [expr {"," expr} [","]] "}"
            | [layout] "[" [expr {"," expr} [","]] "]"
            | "[" expr ";" expr "]" | "(" expr ")" ;
postfix     = "?" | "[" ["mut"] [expr] ".." [expr] "]"
            | "(" [expr {"," expr}] ")" | "[" expr "]" | "." name ;
```

Binary operators associate left. Precedence increases down the table.

| Level | Operators |
|---|---|
| 1 | `||` |
| 2 | `&&` |
| 3 | `\|` |
| 4 | `^` |
| 5 | `&` |
| 6 | `==` `!=` |
| 7 | `<` `<=` `>` `>=` |
| 8 | `<<` `>>` `<<<` `>>>` |
| 9 | `+` `-` `+%` `-%` `+\|` `-\|` |
| 10 | `*` `/` `%` `*%` `*\|` |

Postfix operations bind more tightly than unary operators, which bind more
tightly than binary operators. Assignment is a statement. Checking whether
the left operand is writable belongs to semantic analysis.

The current parser limits recursive nesting to 256 active block, type and
expression levels. The driver displays up to 20 errors per input. Compile-time
execution is limited to the subset below. Code insertion uses explicit generic instantiation as described below.

## Loops

`while (condition) { ... }` tests its condition before every iteration.
`for (i in start..end) { ... }` runs once for each integer from `start` up to
but not including `end`. The bounds are evaluated once, from left to right. A
range that is empty or reversed runs zero times.

```alloy
for (i in 0..data.len) { sum += data[i]; }
for (_ in 0..8) { shift_out(); }
```

Both bounds need the same integer type, and the loop variable has that type. A
literal bound takes the type of the other one, so `i` is a `usize` in the
first loop. Two literals make an `i32`, as in a binding. The variable is
immutable and ends with the loop. Name it `_` if it is not needed. The last
step never overflows, so `end` can be the largest value of its type. That
value itself cannot be reached. Both kinds of loop work in `#run` functions
and count toward their step limit. Loops in
[generator blocks](generators.md) are written without parentheses.

`for (x in &items)` visits the elements of a fixed array or slice in order,
and `for (x in &mut items)` gives exclusive access to each of them. The loop
variable is a `&T` or `&mut T` to the element in place, so nothing is copied.

```alloy
for (b in &mut data) { *b ^= key; }
for (item in &items[1..]) { total += item.weight; }
```

The source can be an array, a slice, a reference to an array, or a part of one
of these. It is evaluated once. All its elements stay borrowed until the loop
ends, also after `break`. Other code in the loop can read `items` during a
shared loop, and cannot use it during an exclusive one. Use an index range
where the body needs the array or the position. The element follows the usual
rules for references. It cannot be moved out of, but a function can return it
if the source is one of its reference or slice inputs. The rows of a `#soa`
array have no address and need an index range. Borrow a temporary array by
giving it a name first. Loops over elements are not available in `#run`.

`break;` leaves the innermost loop and `continue;` starts its next iteration.
Both run the pending `defer` calls and destructors of every block they leave,
newest first, and nothing declared outside the loop. This includes a
`critical` block, which ends as usual. Neither can leave a `#for` block, which
the compiler repeats for each field. Use them in a loop inside that block.

```alloy
while (i < data.len) {
    if (data[i] == 0x7E) { break; }
    i += 1;
}
```

Move and borrow checks follow both statements. A value moved before
`continue` is unavailable in the next iteration, and one moved before `break`
is unavailable after the loop. `for`, `in`, `break` and `continue` are not
reserved, so existing variables may keep these names. A function that returns
a value needs a `return` after every loop that can end. Only `while (true)`
without a `break` of its own cannot. The checker does not evaluate other
conditions or bounds. See [loops.alloy](../examples/loops.alloy).

## Code for some builds only

`#if` keeps one branch per build, like `#if` in C:

```alloy
#c_import "motor.h";
#meta has_field :: (type, name) {
    for f in fields(type) { if (f.name == name) { return true; } }
    return false;
}

update :: (p: &mut motor_t, x: i32) {
    #if (has_field(motor_t, "offset")) { y := x - p.offset; } else { y := x; }
    #if (c_defined("TYPE_A") && c_macro("TYPE_A") == 1) { p.sum += y; }
}
```

The statements of the kept branch take the place of the `#if`, as if the function
was written that way. The other branches only have to parse, so they can use
fields, functions and types that this build does not have. `else #if (...)`
makes a chain.

- The condition belongs to the [generator language](generators.md#writing-a-generator),
  with its builtins and `#meta` helpers. It can ask for [C macros](generators.md#c-macros),
  the target and the fields of a struct. It must be `true` or `false`.
- Constants, variables and the parameters of functions and generics are not known
  there, since they have no values yet. A generic function keeps the same branch in
  all instances.
- The braces are no scope. `y` above is known after the `#if`, and a `defer` runs
  at the end of the block around it. If only some builds declare a name, it is
  unknown in the others, or means a declaration of the module with that name.
- `#if` works in functions only. [Generators](generators.md#leave-out-a-file)
  choose between declarations.

## Aggregate values

Use positional field order for struct literals (`Point.{1, 2}`) and brackets
for fixed arrays (`[1, 2]`). Initializers must supply every element. The
expected element type flows into literals. LLVM supports value parameters,
returns, local storage, field and index access, and reference parameters.
Dynamic fixed-array indices are checked before access. See
[packet.alloy](../examples/packet.alloy). Passing aggregates through the C
ABI remains unsupported. Alloy functions pass and return values over
256 bytes through hidden pointers. A moved local lends its own storage to
the call. Other arguments, including globals and those of deferred calls,
are copied to the caller's stack first.

## Array layout

Layout directives apply to fixed arrays of structs. Place the directive
before the brackets of the type or of an inferred array literal.

```c
Point :: struct { x: i32; y: i32; }
rows: #aos [2]Point = [Point.{1, 2}, Point.{3, 4}];
columns := #soa [Point.{1, 2}, Point.{3, 4}];
```

| Type | Physical storage in this example |
|---|---|
| `[2]Point` or `#aos [2]Point` | `x0, y0, x1, y1` |
| `#soa [2]Point` | `x0, x1, y0, y1` |

AoS is the default array of structs. SoA is a struct of arrays, one per
direct field in declaration order. Target alignment and padding apply.
A nested field retains its own type and layout. The two representations
are distinct types. An unannotated literal adopts the expected layout,
including in parameters and return expressions. Passing a stored AoS array
to an SoA parameter is a type error.

Both layouts support checked indexing, individual field references and
assignment of a new row through a mutable array. For an SoA row, the
compiler evaluates the index once and writes each field to its column.
A whole SoA row cannot be borrowed because its fields have separate
addresses. Use `&points[i].x` or borrow the array as `&#soa [2]Point`.
The existing restriction against moving elements out of arrays applies
to both layouts.

Module-level arrays accept literal initializers with scalar literals and
`#run` results. Access to a mutable module array requires `#unsafe`.
Layout directives do not apply to slices or arrays of scalars.

## Move rules

Structs, fixed arrays, exclusive references and mutable slices are move-only
in this draft. Binding, passing or returning one by value consumes it.
Numbers, booleans, raw pointers and shared references copy. A whole-variable
assignment can reinitialize a moved mutable local. The checker joins moves
from reachable branches and iterates loop back edges. Partial moves from
fields, indices and dereferences are rejected. See [scope cleanup](#scope-cleanup).

`copy(x)` gives a second value and leaves `x` as it is. It also works where nothing
can be moved out, such as a field behind a reference:

```alloy
Filter :: struct { gains: [3]i32; }

take_gains :: (to: &mut Filter, from: &Filter) {
    to.gains = copy(from.gains);
}
```

Not everything can be copied:

- A value with a destructor, as it would be released twice.
- A reference, a slice, or a value that contains one. For `r: &T`, `copy(*r)` copies
  what it refers to.
- An [opaque struct](#opaque-structs) outside its own file.
- A whole row of a `#soa` array.

These rules also cover values inside of structs, unions and arrays. The copy is as
large as the value, so prefer a reference to large data that you only read.

## Opaque structs

`#opaque Token :: struct { id: u32; }` limits construction and field access
to the source file that declares the struct. Other files can still name the
type, move, borrow and store its values. Since they cannot [copy](#move-rules) it, a
module can hand out an opaque value as proof of ownership or of a state.

A generic struct takes the marker after its parameters, as in
`#generic(T: type) #opaque Cell :: struct { item: T; }`.

The rule applies inside `#unsafe` too. Generic code has the access rights of
the file containing the template, and generated code those of the file
containing the `#run` block that inserts it. Functions and globals have no
such protection, so a module should not offer a safe function that makes a
token without checks. `#unsafe` code can still
[forge one in memory](#raw-memory). Size, offsets and reflection data remain available.
Use `Drop` for automatic cleanup of owned resources. See the
[opaque example](../examples/opaque/main.alloy).

## Borrow checking subset

The borrow pass tracks local references by source declaration. Shared
borrows exclude writes and moves. Exclusive borrows also exclude reads.
Loans stay live through their last reachable statement on each control-flow
path. The checker follows branches, match arms, early returns and loop back
edges. Reborrows keep their parents alive. A deferred argument remains live
until its scope exits. Returning an address of a local is rejected.

Separate fields and disjoint literal index ranges can be borrowed independently.
Whole-value moves and overlapping accesses still conflict. Unknown bounds
are conservative. The checker compares each field and nested fixed-array
index in order. A slice covers its whole selected interval.
Local structs may hold shared references and shared slices. Moving the struct
or copying out a reference preserves its loans. These structs cannot be
passed or returned by value. See [borrows.alloy](../examples/borrows.alloy).
Reference reassignment, arbitrary nested references, general lifetime
constraints and interrupt-safe sharing remain outside the checked subset.

## Compile-time execution

Module-level `#run { ... }` blocks generate declarations before type checking.
The [generator guide](generators.md) defines the separate generator statement
subset, helper functions, reflection and file access.

`#run` evaluates its unary operand at compile time, including calls.
Parenthesize a whole expression to include binary operations. The evaluator
supports numbers, booleans, enums and `null`, and structs, unions and arrays of them,
also nested. It runs local bindings, assignments to variables, fields and
elements, branches, `match`, `?`, loops over ranges and calls to ordinary
value-returning functions. An `#unsafe` function can be called as in
`#run #unsafe f()`. It rejects references, other unsafe operations, foreign
calls and reads of runtime bindings. Evaluation is limited to 100,000 steps and 256 nested expressions per
directive. Results are substituted in LLVM IR. See
[comptime.alloy](../examples/comptime.alloy). Array lengths cannot use
`#run`, because types are resolved first.

The result can initialize a constant, a local or module storage.

```alloy
Curve :: struct { points: [3]u16; limit: Option(u32); }
make_curve :: () -> Curve { return Curve.{[10, 20, 40], .Some(50)}; }
CURVE :: #run make_curve();
```

Module storage takes constant expressions such as `LIMIT * 2`, variants, `#run`
results, earlier immutable bindings, and structs and arrays of these. Calls there
need the `#run`. A constant or global cannot
have a type that needs `Drop`. [Protected state](critical.md#share-a-queue) can,
but no value with a destructor can be created at compile time.

Use `[value; count]` to repeat a constant number, boolean or enum.
For example, `mut data: [16]u32 = [0; 16];` creates a writable local array.
The value can also be an array of constants, as in `[[0; 2]; 4]` for a `[4][2]i32`
or `[[1, 2, 3]; 4]`. All levels together can have up to 65,536 values.
At runtime the value can also be a variant without payload, as in
`slots: [4]Option(Token) = [.None; 4];`, and an array of these.
Out-of-bounds accesses fail compilation. Evaluating an expression costs one step
and copying or repeating a value costs an additional step per element or field.
Reading one element or field of a stored value avoids copying the rest. See
[tables.alloy](../examples/tables.alloy) for a generated lookup table.

## Strings and slices

A slice is a pointer and a target-sized element count. Use `a[lo..hi]`
for a shared slice and `a[mut lo..hi]` for an exclusive slice. Omitted
bounds default to zero and the length. The end is exclusive. Reversed
and out-of-bounds ranges fail before pointer arithmetic. Arrays and
slices expose `.len`. A string literal is an immutable `[]u8` whose length
counts bytes after decoding escapes, including embedded zero bytes.

| Escape | Byte |
|---|---|
| `\n` `\r` `\t` `\0` | Line feed, carriage return, tab, zero |
| `\"` `\\` | The character itself |
| `\xA5` | Any byte, with exactly two hexadecimal digits |

Slices borrow their backing storage. Exclusive slices require writable
storage. SoA rows cannot form contiguous slices. See
[slices.alloy](../examples/slices.alloy).

C hands out memory as a pointer and a length. Slice the raw pointer to work
on it like any other slice:

```alloy
#foreign "C" { history :: (count: *mut u32) -> *i16; }

recent :: () -> []i16 {
    mut count: u32 = 0;
    data := #unsafe history(&mut count);
    return #unsafe data[0..count];
}
```

- Slicing a raw pointer requires `#unsafe` and an end, as only the code
  knows how long the memory is. `data[mut 0..count]` makes an exclusive
  slice and requires a `*mut` pointer. Loops take `&data[0..count]`.
- A null pointer with a length other than zero, a range that ends before it
  starts, and a length that is negative or larger than the address space stop
  the program. Everything else is up to the code: the memory must hold `count`
  elements, stay valid while the slice is used, and not change behind an
  exclusive slice.
- The slice borrows nothing, so a function without reference inputs can
  return it, as above.

Immutable module data and string literals never go away, so any function can
return a shared slice or reference to them. A `mut` variable that holds one can
also change to another:

```alloy
SHORT: [3]i16 = [1, 2, 3];
LONG: [4]i16 = [4, 5, 6, 7];

window :: (long: bool) -> []i16 { if (long) { return LONG[..]; } return SHORT[..]; }
sum :: (values: []i16) -> i16 {
    mut rest := values;
    mut total: i16 = 0;
    while (rest.len > 0) { total += rest[0]; rest = rest[1..]; }
    return total;
}
```

A variable that is assigned a new slice or reference can take immutable module
data and parts of what it borrowed at first, and it keeps borrowing that for as
long as it is used. Exclusive references and slices, fields and globals cannot
be reassigned. A function without reference inputs can return nothing else that
is a reference or slice. One with several that only returns module data needs an
[explicit contract](#strings-and-slices).

When a function returns a reference or slice, Alloy infers possible input
origins from its returns, including forwarded calls and reborrows. It
combines origins across branches and recursive calls. A recursive cycle
with no identifiable source needs an explicit contract. Signatures without
bodies (traits and foreign declarations) require `from(...)` when multiple
reference or slice inputs are available.

Use `-> &int from(a, b)` to declare an explicit contract. Every return
must derive from the listed inputs. Callers keep all listed sources live
even if the body currently returns only one of them. With an inferred
contract, changing the body can change which callers pass borrow checking. See
[lifetimes.alloy](../examples/lifetimes.alloy).

## Reflection and static assertions

At module scope, `#assert(condition);` evaluates a boolean during compilation.
In a test body it still checks the condition at runtime. The built-ins
`size_of(T)`, `align_of(T)`, `offset_of(T, field)` and `field_count(T)`
produce a `usize` using the selected LLVM target layout. Only structs have
fields. For example, `#assert(size_of(usize) == 4);` checks a 32-bit
configuration. The [reflection example](../examples/reflection.alloy)
compares SoA and AoS padding.

The evaluator supports `f32` and `f64` through LLVM's floating-point
operations with nearest-even rounding. It preserves the bit pattern when
substituting the result. Numeric and boolean constants are checked at
compile time, including arithmetic overflow.

## Imports

`#import "relative.alloy";` loads declarations and tests once per canonical
file path. Cycles are errors. Source locations remain local to each module.
`#import "@std/vector.alloy";` loads a file of the
[standard library](#embedded-standard-library), wherever the importing file is.
The compiler looks for it in `share/alloy/std` of its
[installation](../README.md#install), and then in the `std` folder of the
source it was built from. `#import "@name";` imports a
[package](packages.md).

### Import by name

A program of several objects shares constants, types and functions between its
modules. Import a module by name to use what another object provides:

```c
#import angles;                          // angles.FULL_TURN
#import angles.FULL_TURN;                // FULL_TURN
#import angles.FULL_TURN as TURN;        // TURN
#import angles as an;                    // an.FULL_TURN
#import "drivers/uart.alloy" as uart;    // uart.send(byte)
```

The compiler looks for `angles.alloy` next to the importing file. A path,
also one with `@std/` or a package, needs `as` and a name. A qualified name works
wherever a name does: `angles.Vec.{1, 2}`, `T: angles.Size`,
`#insert angles.first(u8) as first_byte;`.

| | `#import "file.alloy";` | `#import file;` |
|---|---|---|
| Names | Join those of the importer | Stay separate, private ones do not clash |
| Exported functions | Compiled into this object | Called in the object of the module |
| Other functions, constants, types | Compiled into this object | The same, but only functions in use |
| Interrupt handlers | Compiled into this object | Only in the object of the module |
| Tests | Run with those of the program | Left out |
| `#executor` | The one of the program | The one of the program, but its tasks are only in the object of the module |

Each module is an object of its own, and all of them are linked.
[Projects](projects.md#modules-of-a-program) do that without further steps, and
other builds compile each one with `alloyc object`. Calls to an exported
function need no `#unsafe`, as the compiler checks them against its Alloy
signature, and `#run` can evaluate it. The linker sees the name after `#export`
without the module, so only one module can export `twice`.

- Variables, which are `mut`, `#shared` and `#protected` ones and events, exist
  once, in the object of the module. Using one from outside is an error, also
  through a private or generic function. Export a function for it.
- `alloyc test` compiles the functions of the module into the test, with its
  variables, as there is no other object. It does not run the tests of the module.
- The files that the module imports by path belong to it, and their names are
  available as well, as in `user.Unit` for a `Unit` from `shared.alloy`. A file
  that the program also imports by path is part of the program, and its types are
  the same under both names.
- Nothing else in the file can have the name of the module. Put no spaces around
  the dot.
- Two modules cannot import each other.
- A C header that the program imports can declare a function that the module
  exports. The compiler compares the two signatures.

### Import C headers

`#c_import "driver.h";` reads the external prototypes and the structs that the
header itself declares, and the structs that these use from headers it
includes. Included headers can supply typedefs. To call the functions of an
included header, import it as well, as in `#c_import "driver.h"; #c_import
"driver_types.h";`. Types that both mention stay the same. Parameter names are
generated.
Supported C types are fixed-width scalar equivalents, `size_t`, void, raw
pointers with pointee constness, enums by value, pointers to non-variadic functions of these
types, which become [function pointers](#function-pointers), and pointers to
imported structs. `size_t` is `usize`, also behind another typedef. Other C
integers, such as `long` or `ptrdiff_t`, become the integer of their size on the
target. An array parameter is a pointer to its first element, as in C: `int p[4]`
and `int p[]` are `*mut i32`, or `*i32` with `const`, and a call passes
`&mut values[0]` or `&values[0]`. Likewise, a parameter `int f(int)` is a function
pointer.

A function can take and return an enum, as the integer that Clang gives it: `i32`
if a member is negative and otherwise `u32`, or 64 bits wide if a member needs it. On
Windows it is always `i32`, and larger members lose their upper bits. Generators read the [members](generators.md#c-macros). A pointer to an enum
or a field of that type is left out, because GCC for Arm uses one or two bytes for a
small enum and Clang four.

A C struct comes in under its tag and under each typedef that names it, as
`halfband_state` and `halfband_state_t` for `typedef struct halfband_state
{...} halfband_state_t;`. Both names mean the same Alloy struct. Its fields can
be fixed-width integers, `size_t`, `bool`, floats, raw pointers, fixed arrays of
these, sized by a literal or a macro, and other imported structs. The struct
keeps C's layout for the target, CPU and float ABI: `size_of`, `align_of` and `offset_of`
give what `sizeof`, `_Alignof` and `offsetof` give in C. Alloy code can create,
read and write it like its own structs.

What Alloy cannot lay out as C does, it leaves out: a struct with a bitfield, a
flexible array member, an enum, a volatile field or an anonymous member, as in
`struct { struct { int p; }; int q; }`. So is one that an attribute,
`#pragma pack` or a typedef with an alignment of its own packs or aligns, unless
its layout is the same without it, as for `struct { uint32_t a[3]; }
__attribute__((packed, aligned(4)))`. Left out too are prototypes that are variadic,
have no parameter list or pass a struct or union by value, and pointers to a
struct that the headers only declare, such as an opaque handle. Using one of these, or a struct or prototype that uses one, is an error
that gives the reason. Macros, enums, C data declarations, inline
implementations and structs by value across the C ABI are outside this subset.

A C union becomes a struct with one field, `storage`, an array that has the size
and alignment of the union. Alloy does not know its members. C functions take a
pointer to it, and a cast reaches a member:

```alloy
#c_import "reading.h";            // union reading { float volts; uint32_t raw; };

volts :: (raw: u32) -> f32 {
    r := reading.{[raw]};
    return #unsafe *cast(*f32, &r);
}
```

The elements of `storage` are as wide as the alignment, so a union of 40 bytes
aligned to 8 has a `[5]u64`. If the size depends on the system, a generator can
[write the count](generators.md), the size divided by the alignment:

```alloy
#run {
    t := type_info(pthread_mutex_t);
    #insert "WORDS: usize : " + str(t.size / t.alignment) + ";";
}
mut lock: pthread_mutex_t = pthread_mutex_t.{[0; WORDS]};
```

A struct field of an unnamed union type is such an array itself. Unions that are
aligned to more than 8 bytes or have a volatile member are left out.

A struct without a name gets the one of the struct around it and of the field, so
its values can be created:

```alloy
#c_import "track.h";              // struct track { struct { int32_t sin, cos; } ref; };

start :: () -> track { return track.{track_ref.{0, 1 << 14}}; }
```

This also goes for arrays of such structs, pointers to them, and those inside
them, as in `track_accu_deep`. Of `struct {...} one, two;` the first field counts.
If anything else in the program has that name, the struct around it is left out.

If a tag has the same name as a typedef of another struct or union, only the
typedef comes in.

A header that has no declarations of its own, only macros and `#include` lines,
brings in the system headers that it includes:

```c
// system.h
#define _GNU_SOURCE
#include <pthread.h>
#include <time.h>
```

`#c_import "system.h";` then gives the functions and structs of `pthread.h`
and `time.h`, and of the system headers that these include in turn. This differs
from a header of your own in three ways:

- Headers are read as strict C17. Linux then leaves out functions that are not
  in the C standard, such as `nanosleep`, unless a macro such as `_GNU_SOURCE`
  asks for them. Define it before the first `#include`.
- A declaration in Alloy comes before a function of the system with the same
  name, so a program can have its own `time` or `index`. Only a function with
  `#export` has to match the prototype. A `#foreign "C"` declaration also comes
  first. Use one for a function that cannot be imported. Structs do not give
  way: a second struct named `tm` is an error.
- Only headers from the system folders of the compiler count, not those found
  through `-I`. Import these directly.

The program still needs the library. `alloyc build` links only the C library, so
the functions of `math.h` need `-lm` on Linux, in a link of your own.

The types of `pthread.h` are unions on Linux. A mutex starts as zeros and
`pthread_mutex_init`. It must stay where it is once C knows its address, so do
not move or copy the struct that holds it.

A function that its header gives another symbol with `__asm__("name")` is
called by that symbol.

A module ported from C defines the functions of its header in Alloy and imports
that header, as the C file included it. A definition with the name of a
prototype in the header replaces the prototype. It needs `#export`, and the
checker compares the two: the number of parameters, their types including the
constness of pointers, and the result. C code that includes the header then
calls the Alloy function as declared. The [shared state
example](../examples/shared-state/filters.alloy) defines filters whose state C
owns, as a global and as a member of a larger struct.

`#export` also keeps a copy of a C macro or enum member right. The constant must
equal the one of the same name in a header that its module imports, or the build stops:

```alloy
#c_import "filter.h";             // has #define SHIFT_BITS 24
#export SHIFT_BITS: i32 : 24;
```

It must be an integer, of any type that holds the value. The program gets no
symbol for it. Generators can read [macros](generators.md#c-macros) directly.

The header of `#c_import` is looked for in the directory of the importing file
and then in those of `-I DIRECTORY`, in their order. `object`, `build`, `check`,
`test`, `ir`, `expand`, `lint` and `doc` take this option and `-D NAME[=VALUE]`,
as Clang does, so a build can pass the options that it gives the C compiler. They
also apply to the headers that the header includes. `build` and `test
--board` give them to their C files too. Every header read counts for
`--cache-dir` and appears in `--depfile`. The [language server](editor.md) takes
the same options.

In a call to an unsafe function, whether C or Alloy, a shared reference can be
passed to a matching const pointer and an exclusive reference to a matching
writable or const pointer. A `*void` parameter takes a shared or exclusive
reference to any type and a `*mut void` one an exclusive reference, as in
`#unsafe memset(&mut state, 0, 8)`. Other functions take raw pointers only. A pointer
and a length from C [make a slice](#strings-and-slices). The caller must
ensure the callee respects the reference lifetime and access rules. The
[interop example](../examples/interop/main.alloy) exercises signed and
unsigned narrow arguments, a writable C pointer and a slice of memory from C.

## Function pointers

C code can call an Alloy function back, for example to compare elements, to
handle an event or to run a task of an operating system. `&name` gives the
address of a function, with a type such as `*(*i32, *i32) -> i32`. The type
lists the parameter types. A missing `->` means that nothing is returned.

```c
#foreign "C" {
    qsort :: (items: *mut i32, count: usize, size: usize, compare: *(*i32, *i32) -> i32);
}
ascending :: (a: *i32, b: *i32) -> i32 { ... }
sort :: (values: &mut [5]i32) {
    count := values.len;
    #unsafe qsort(&mut values[0], count, size_of(i32), &ascending);
}
```

- Function pointers are raw pointers. They can be `null`, copied, compared,
  stored in structs and arrays and passed to C.
- `#unsafe f.result_cb(value)` calls the function that a field, local, array
  element or other expression points to, like a C function: the argument rules
  are the same, and the code has to make sure that the pointer is valid. A null
  pointer traps. `defer` and `#run` cannot make such calls.
- The [stack report](projects.md#unknown-bounds) cannot follow a call through a
  pointer and needs a bound for the function that makes it. The rules for
  interrupts, tasks and protected state assume that it reaches every Alloy
  function of that type that is exported or has its address taken. They do not
  see what C functions do, or a pointer that was cast to another type.
- Parameters and results must be numbers, `bool` or raw pointers, including
  other function pointers. C sees references, aggregates and enums
  differently, so they are left out. The types must match exactly.
- The address of an unsafe or foreign function requires `#unsafe`. Tests,
  interrupt handlers, drop functions, async functions and `main` have none.
  A generic function needs an instance made with `#insert`.
- The linker fills in the addresses. Constants, module bindings and their
  struct and array literals can hold them, which puts tables for C in
  read-only data. `#run` cannot see them.
- C may call the function at any time and from any context, such as an
  interrupt. What the function does then is up to the code that passes it.

[callbacks.alloy](../examples/callbacks.alloy) sorts with `qsort`, and the
[FreeRTOS example](../examples/freertos/README.md) hands its tasks to the
kernel.

## Raw memory

Code that manages memory itself, such as an allocator or a container, works with
raw pointers. Three builtins need `#unsafe`:

| Builtin | Effect |
|---|---|
| `cast(*mut T, p)` | The address in `p`, a raw pointer or a reference, as a raw pointer to `T` |
| `load(p)` | Moves the value out. The memory keeps its bytes, but owns nothing any more |
| `store(p, value)` | Moves a value in. What the memory held is not destroyed |

```alloy
#foreign "C" { malloc :: (size: usize) -> *mut void; free :: (memory: *mut void); }

Token :: struct { id: u32; }

keep :: (token: Token) -> *mut Token {
    memory := #unsafe cast(*mut Token, malloc(size_of(Token)));
    if (memory != null) { #unsafe store(memory, token); }
    return memory;
}
#unsafe take_back :: (memory: *mut Token) -> Token {
    token := #unsafe load(memory);
    #unsafe free(cast(*mut void, memory));
    return token;
}
```

- Use `store` for memory that holds no value yet. An assignment such as
  `*p = value` destroys the old value first, and in new memory that is garbage.
- After a `load`, the memory must not be used as a value until the next `store`.
  Otherwise two owners destroy the same value. For a place that always holds a
  value, [`#exchange`](#replacing-a-value-in-place) is safe.
- The code has to make sure that the address is valid, large enough and aligned
  for `T`, and that it holds a valid `T` when it is read.
- `cast` borrows nothing. The code has to keep the memory alive, and must not use
  the pointer while an exclusive reference to the same memory is in use.
- Moving a struct, union or array out with `load` takes a raw pointer or an
  exclusive reference, as no other reference may see the value afterwards.
  Values that copy, such as numbers, can be read through any reference.
- `cast` does not turn read-only memory into writable memory, and does not
  convert function pointers or integers. `load` and `store` do not move values
  that contain references.
- Functions cannot be named `cast`, `load` or `store`, but trait methods can, as
  in `T.load(x)`. A C function with such a
  name needs a wrapper in C.

A function that takes the owner of some memory by reference and returns a
reference into it makes the borrow checker protect that memory. While the result
of `get :: (b: &Box) -> &Token { return #unsafe &*b.item; }` is in use, the box
cannot be changed, moved or destroyed.

## Volatile access

`volatile_load(address)` and `volatile_store(address, value)` require
`#unsafe` and an integer pointer or reference. Stores require a mutable
pointee. The programmer is responsible for address validity, alignment,
width and any effects of device access. The operations do not provide
atomicity or inter-core synchronization.

## Generic declarations and insertion

```c
#generic(T: type, N: usize)
Buffer :: struct { data: [N]T; }
#insert Buffer(u8, 16) as Bytes;
#assert(size_of(Bytes) == 16);
```

`#generic` accepts named type and unsigned integer parameters on a
function or struct. An unsafe function takes its mark after them, as in
`#generic(T: type) #unsafe take :: (p: *mut T) -> T { ... }`. Use `#insert` at module scope with type arguments or
integers and a fresh declaration name. The compiler clones the
syntax tree, substitutes arguments, and redirects recursive calls to the
generated name. Each specialization follows the same safety checks as
ordinary source. Generic code without an instance is checked for mistakes that
no argument could fix: unknown names, types, fields and trait methods, and
wrong argument counts. The same applies to the default methods of a trait that
nothing implements. Types, moves and borrows are only checked in an instance,
so use each generic function in a test.
`alloyc expand` prints the merged tree after specialization and before
checking. A generator can also emit a specialization request using
`#insert syntax("#insert Buffer(u8, 16) as Bytes;");` inside a `#run` block.

### Generic struct types

A specialized struct can also be written where a type is expected, without an
`#insert`. Use the same form to construct one.

```alloy
#generic(T: type, N: usize)
Pair :: struct { items: [N]T; extra: T; }

#generic(T: type, N: usize)
replace_extra :: (p: &mut Pair(T, N), value: T) -> T {
    return #exchange(&mut p.extra, value);
}

#test replaces :: () {
    mut p := Pair(u8, 2).{[1, 2], 3};
    #assert(replace_extra(&mut p, 9) == 3);
}
```

Equal arguments always give the same type. `#insert Pair(u8, 2) as Bytes;`
names that type, and `Bytes` and `Pair(u8, 2)` are then interchangeable. If
several declarations name it, each remains a type of its own, and the form
with arguments is rejected as ambiguous.

Calls infer `T` and `N` from such an argument, including compound types such as
`Pair([4]u8, 2)`. These parameters decide before all others, so the literal
`9` above becomes a `u8`. Parameters that occur only in the result still need
an `#insert` of the function. The arguments are types, integer literals and
constants such as `CAPACITY` in `Pair(u8, CAPACITY)`. Constants, also local
ones, stand for their value, so `Pair(u8, 4)` is the same type if `CAPACITY`
is 4.
Generators run before generic structs exist, so a module that calls
`type_info` cannot use them as field types, with or without a name.

## Traits and static dispatch

A trait describes functions required by a generic declaration. The
implementation maps each method to an existing Alloy function. For
example, a counter can provide a reading through a shared reference.

```c
#trait Readable {
    read :: (device: &Self) -> u32;
}

Counter :: struct { ticks: u32; }
counter_read :: (c: &Counter) -> u32 { return c.ticks; }

#impl Readable for Counter { read = counter_read; }

#generic(T: Readable)
sample :: (device: &T) -> u32 { return T.read(device); }

#insert sample(Counter) as sample_counter;
```

Inside a trait signature, `Self` denotes the implementing type. A type
may implement several traits. Combine bounds as `T: Readable + Resettable`,
as in [the runnable example](../examples/traits.alloy). An empty trait
can also mark a capability. An implementation targets a named type or
primitive. The aliases `int`, `uint`, `c_long` and `c_ulong` share
implementations with the types that they stand for. Each trait and type pair has one implementation across the
import graph. Method names must be unambiguous across combined bounds.

The compiler checks implementations even when no specialization uses
them. A method must map to a safe Alloy function with the declared
parameter and result types after substituting `Self`. If the trait marks a
method with `#unsafe`, calls need `#unsafe`, and the function that implements it
must be an `#unsafe` one too. Local parameter
names may differ. For borrowed results, inferred or explicit `from(...)`
origins must agree by parameter position. Foreign functions, tests and interrupt handlers cannot implement methods directly.
A safe wrapper around C code must uphold the trait contract.

At specialization, every bound must have an implementation. A call through
`T.read` becomes a direct call to the selected function. The caller passes
all arguments explicitly. Normal move and borrow rules apply. Each
specialization can add code to the image. Repeated inferred calls with the same arguments share a specialization.

A trait can declare `type Item;` and use `Self.Item` in its signatures.
Each implementation supplies `type Item = u32;` or another concrete type.
Give a method a body to provide a default. Calls like `Self.read(device)`
resolve to the implementing function, and an explicit method mapping
overrides the default. A bounded generic can name the result as `T.Item`.
See [the sensor example](../examples/associated.alloy).

Call a generic function directly to infer named types and array lengths
from arguments, including through references, slices, fixed arrays,
`Option` and `Result`. For example, `length(&a)` can infer both parameters
of `#generic(T:type, N:usize) length :: (a:&[N]T) -> usize { return N; }`.
Use `#insert` for compound type arguments bound directly to a parameter and
for parameters that appear only in the result. Structs can be named by an
`#insert` or [written with their arguments](#generic-struct-types). Inference
is limited to 32 expansion rounds and 1024 specializations per module.

## Borrowed trait objects

Use dynamic dispatch when a function needs to work with different devices
at runtime. The [counter example](../examples/dispatch.alloy) passes two
implementations of `Counter` to the same function.

```alloy
advance :: (c: &mut dyn Counter) -> u32 {
    c.add(2);
    return c.read();
}

mut ticks := Ticks.{0};
value := advance(dyn(Counter, &mut ticks));
```

`dyn(Counter, &ticks)` creates a shared `&dyn Counter`. A shared object
can call methods taking `&Self`. An exclusive `&mut dyn Counter` can also
call methods taking `&mut Self`. Calling a method borrows the receiver.
Passing the exclusive object by value moves it. The original borrow
must remain valid for the object's lifetime, including across returns.

Passing an exclusive object to a function moves it. To keep it, lend it with
`&mut *object`, or with `&*object` as a shared one. The original is usable again
after the last use of the borrow, as with other references.

```alloy
advance_twice :: (c: &mut dyn Counter) -> u32 {
    first := advance(&mut *c);
    return first + advance(c);
}
```

An object occupies two pointers, one to the borrowed value and one to a
read-only table of functions shared by each trait and concrete type pair.
The compiler emits a table when it lowers a conversion. No heap or runtime
initialization is required. Static calls through generic bounds stay direct.

Object-safe traits must have at least one method, no `#unsafe` methods and no
associated types.
Every method takes a borrowed `Self` first. Other parameters and results
are limited to primitive numbers and booleans. A method can also return
`void`. Default implementations are allowed. Dynamic calls are runtime
operations and cannot be deferred directly. Trait objects cannot be passed
directly across the C ABI.

### What checks cost

A check that cannot fail costs nothing if the optimizer sees why. It knows what
the conditions before it say about a value, so this has no check:

```alloy
if (bin == 0) { bin = 3; }
bin -= 1;
```

On Cortex-M, most other checks of 32-bit and 64-bit additions and subtractions
are one branch on the overflow flag. Cortex-M0, M0+ and M23 can branch only 256
bytes with one instruction, so long functions have several traps between their
checks. This needs `-O1` or above, and an installed Clang whose output this
compiler can read. With another Clang the code is also correct, but slower.

## Wrapping and saturating arithmetic

Where overflow is expected, such as in checksums, counters and signal
processing, the operators with `%` wrap around and those with `|` stop at the
limit of the type:

| Wraps | Saturates | Builtin |
|---|---|---|
| `a +% b` | `a +\| b` | `wrapping_add(a, b)`, `saturating_add(a, b)` |
| `a -% b` | `a -\| b` | `wrapping_sub(a, b)`, `saturating_sub(a, b)` |
| `a *% b` | `a *\| b` | `wrapping_mul(a, b)`, `saturating_mul(a, b)` |
| `-%a` | | `wrapping_neg(a)` |

```alloy
elapsed := now -% start;
level := sample *| gain;
mut sum: u8 = 0;
sum +%= byte;
```

They take integers of the same type, signed or unsigned, and never trap.
`+%=`, `-%=`, `*%=`, `+|=`, `-|=` and `*|=` assign the result. Unsigned
values saturate at zero and the maximum, signed ones at the minimum and the
maximum. A Cortex-M4, M7 or M33 with DSP does some saturating operations in
one instruction. Compile-time evaluation and generators give the same results.

## Enumerations and bit operations

`Mode :: enum u8 { idle, sampling = 3, stopped }` defines a distinct
copyable type. Storage defaults to `u32`. Allowed widths are 8, 16, 32
and 64 unsigned bits. Values begin at zero and increment unless overridden.
Discriminants must be unique and fit their storage. Refer to a value as
`Mode.sampling`. Compare enum values with equality and inequality.

Integer bitwise operations and shifts use matching operand types. Right
shift sign-extends signed values. Left shift discards shifted-out bits.
Negative counts and counts at least as large as the width fail at compile
time during constant evaluation or dynamically at runtime.
`<<<` and `>>>` rotate left and right, as do `<<<=` and `>>>=`. Bits leaving
one end enter at the other, for signed values too. The count wraps at the
operand width, so any count is valid and a negative one rotates the other
way. `>>>` is not the logical right shift it denotes in Java or JavaScript.
Use `>>` on an unsigned value for that.
See [flags.alloy](../examples/flags.alloy).

## Scope cleanup

`defer release(resource);` captures a direct void call's arguments at
the statement, including any moves. Borrowed arguments stay borrowed
until the enclosing block exits. The call must not use
[protected state](critical.md#protected-state) that is still borrowed then.
Deferred calls run in reverse order on normal fallthrough, on `break` and
`continue`, and on return, after the result is evaluated. Each loop iteration
has its own cleanup. A trap or failed assertion terminates execution without
unwinding. Compile-time deferred calls are unsupported.
See [cleanup.alloy](../examples/cleanup.alloy).

### Replacing a value in place

A value cannot be moved out of a field, an array element or a reference, as
that would leave a hole. `#exchange(&mut place, value)` fills the hole. It moves
`value` in and returns the previous one. Neither is destroyed.

```alloy
take_slot :: (slot: &mut Option(Token)) -> Option(Token) {
    return #exchange(slot, .None);
}
```

The place stays borrowed while the new value is evaluated. If that returns
early through `?`, the place is unchanged. Values that contain borrows cannot
be exchanged, and neither can whole `#soa` rows.

### Automatic resource destruction

Use the built-in `Drop` trait when ownership of a struct carries a cleanup
obligation. Declare the implementation in the file defining the struct.
The compiler requires a safe Alloy function with one `&mut Self` argument
and no result. The function name is reserved for automatic calls.
A binding can remain immutable while its destructor receives exclusive
access at the end of its lifetime.

```alloy
#shared claimed: u32 = 0;
#opaque Lease :: struct { channel: u32; }
#impl Drop for Lease { drop = release_channel; }

release_channel :: (lease: &mut Lease) {
    atomic_store(claimed, 0);
}
```

See [the complete example](../examples/drop.alloy) for acquisition and
release through `Option`. Keep acquisition checks inside the module.
A destructor cannot prevent duplicate acquisition by code that can
construct the struct.

For a generic struct, name the struct without arguments and give a generic
function with the same parameters. The implementation covers every instance.

```alloy
#generic(T: type)
#opaque Owner :: struct { memory: *mut T; }
#impl Drop for Owner { drop = owner_drop; }

#generic(T: type)
owner_drop :: (o: &mut Owner(T)) { #unsafe load(o.memory); }
```

The parameters of the function can have bounds that the struct lacks. Types that
do not meet them cannot be used with the struct.

- Initialized owners and `defer` calls share one cleanup order, newest
  first within each scope. Parameters precede locals. A loop cleans up
  each iteration, and a match arm owns the payload it binds.
- Passing by value, returning and assigning move ownership. An owner
  moved on one branch is released only on paths that still own it.
  Reassignment evaluates the replacement, releases the previous value
  if live, then installs the replacement. A discarded owned value is
  released at its expression statement.
- The custom destructor runs before automatic cleanup of owned fields
  in reverse declaration order. Fixed arrays release elements in reverse
  index order. A dying `#soa` row is gathered into temporary storage.
  Tagged unions, `Option` and `Result` release only the active payload.
  Containers inherit cleanup without an explicit implementation.
- A successful return transfers its result before cleanup. A failed `?`
  cleans up already initialized fields and evaluated arguments as well
  as enclosing scopes. It transfers the error payload to the caller.
- Stored borrows that a destructor could observe stay live until scope
  exit. Module-level storage cannot own resources requiring cleanup.
  Use a by-value function to end ownership early. A `T: Drop` bound
  requires an explicit implementation on the concrete type.

Cleanup covers ordinary control flow. Traps, failed test assertions, resets
and power loss do not unwind. Use explicit shutdown code when a hardware
operation needs an acknowledgement or can fail. Destructors cannot report
errors to a caller. Compile-time evaluation does not run destructors.

## Tagged unions and exhaustive matching

```alloy
Reading :: union { Pending, Ready(u32), Failed(u8) }
value :: (reading: Reading) -> u32 {
    match (reading) {
        .Ready(n) => { return n; },
        .Pending => { return 0; },
        .Failed(code) => { return 0; },
    }
}
```

Use `Reading.Ready(42)` or `.Ready(42)` where the expected type is known.
Each of up to 256 variants has zero or one payload. A union stores an
eight-bit tag and a shared, suitably aligned region for the largest payload.
This is an internal Alloy layout. Borrowed payloads and by-value cycles
are rejected. Like structs, tagged unions move on consumption.

A `match` statement evaluates its input once. It consumes a union, struct
or array and copies a scalar. Cover every variant, both boolean values or
every integer value, or finish with a catch-all `_`. Duplicate, out-of-range
and unreachable arms are errors. Each arm contains a block or a single
expression with discarded result.

Match a reference to a union to look at its payload in place. The arm then
binds a reference of the same kind, and the union keeps its value.

```alloy
level :: (slot: &mut Option(Token)) -> &mut u32 {
    match (slot) {
        .Some(token) => { return &mut token.level; },
        .None => { #trap("the slot is empty"); },
    }
}
```

Write `match (&slot)` or `match (&mut slot)` for a variable. The union stays
borrowed as long as the arm uses the payload. A borrowed payload takes a
single name or `_`, without nested patterns.

`#trap("message");` stops the program, for states that only a programming
error can reach. It behaves like a failed bounds check. Tests report the
message, other builds contain only a trap instruction, and nothing is cleaned
up. No `return` is needed after it. In `#run` it is a compile error with that
message.

Positional struct and fixed-array patterns bind immutable locals in the
arm. They work directly on aggregates and inside variant payloads.
For example, `.Data(Reading.{_, [a, b]})` ignores the first field and binds
two samples. Supply one pattern per field or element. Use `_` to discard
a value while retaining its cleanup. Patterns cannot break open an opaque
type outside its module, a struct with a custom destructor, a borrowed
aggregate or a non-contiguous SoA array. Nested patterns are irrefutable.
Use another match for a nested variant. See [patterns](../examples/patterns.alloy)
and [events](../examples/events.alloy).

## Recoverable errors and optional values

`Result(T, E)` has variants `.Ok(value)` and `.Err(error)`.
`Option(T)` has variants `.Some(value)` and `.None`. A parameter, typed
binding or return type supplies the context for a constructor. Use
`match` for explicit handling or postfix `?` for early return.

```alloy
checked :: (sample: Result(u32, SensorError)) -> Result(bool, SensorError) {
    value := sample?;
    return .Ok(value > 40);
}
```

The operator consumes its operand once. On success it yields the payload.
On failure it runs pending deferred calls in reverse order and returns
the error or absence from the enclosing function. Both sides must use
the same family, and Result error types must match exactly. The success
types may differ. There is no automatic error conversion or heap allocation.

These types follow the same move and payload restrictions as tagged unions.
They support nesting and generic type parameters. `#run` can construct, match
and propagate them, except through references. See [results.alloy](../examples/results.alloy).

## Memory-mapped registers

Declare a register at module scope with `#register(rw, 0x40001000) CONTROL: u32;`.
The mode is `ro`, `wo` or `rw`. The address must be a nonzero, naturally
aligned 32-bit integer literal. Supported widths are `u8`, `u16` and `u32`.
Use `reg_load(CONTROL)` and `reg_store(CONTROL, value)` inside `#unsafe`.
Each operation emits one volatile LLVM access. A read followed by a write
is not atomic. Check the device manual for side effects and reserved bits.

Host tests use a fresh zeroed word per exact address. They model neither
overlapping addresses nor peripheral side effects. Host program builds
reject register operations. See [registers.alloy](../examples/registers.alloy).
[Generate declarations](svd.md) from a CMSIS-SVD device description instead
of writing them by hand.

## Cortex-M interrupts and shared words

`#interrupt(15) SysTick_Handler :: () { record_tick(); }` exports a handler
and a pointer in `.alloy.vector.15`. Use the vector table index (15 for
SysTick, 16 + external IRQ number for external lines, up to 255, or 47 on a
Cortex-M0+).
The board linker must retain and place the section in that slot. Startup
code can instead put the handler's other name, `alloy.handler.15`, in its
own table, with a weak default for slots without a handler. Select
only vectors implemented by the chip. Handlers use the standard Cortex-M
exception stack frame and require an eight-byte aligned stack. They must
take no arguments, return void, and cannot be called from Alloy. A second
argument `urgent` marks a handler that
[critical sections do not delay](critical.md#let-urgent-interrupts-through). Extract
ordinary functions for host tests. The board controls interrupt enabling.

`#shared pending: u32 = 0;` declares an aligned atomic word. Only
`atomic_load(pending)`, `atomic_store(pending, value)`,
`atomic_add(pending, delta)` and `atomic_exchange(pending, replacement)`
access this storage. All are sequentially consistent. Add wraps modulo
2^32. Add and exchange return the previous value. See
[interrupts.alloy](../examples/interrupts.alloy). RV32IM lacks the required
atomic extension. The Cortex-M0+ has no atomic instructions either: there,
add and exchange mask interrupts with PRIMASK for three instructions. That
is atomic only on one core, and it delays interrupts by those instructions.
Separate operations do not form a transaction. These
checks do not cover unsafe globals, peripheral races, DMA or interrupt
latency. Exclusive-store retries may occur under contention.

Use `#protected` state and `critical { ... }` for data larger than a word, or
for changes that belong together. See [critical sections](critical.md) for the
checks, the exceptions covered and simulated interrupts in host tests.

Handlers can wake `#async` tasks with `event_signal`. See
[async functions and tasks](async.md).

## Embedded standard library

Import each module by its path, as in `#import "@std/bytes.alloy";` and
[standard.alloy](../examples/standard.alloy). These routines use caller
storage and require no allocation, except that boxes,
lists and maps take memory from the allocator that you choose.

| Module | Functions |
|---|---|
| [bytes](../std/bytes.alloy) | `bytes_fill`, `bytes_equal`, `bytes_hash`, `bytes_copy` and `write_be32` (false without writing if short), `read_be32` |
| [bits](../std/bits.alloy) | `field_mask`, `field_read`, `field_write` on u32 words, with bit zero at the low end, and `low_byte` |
| [vector](../std/vector.alloy) | A [vector with a fixed capacity](collections.md) |
| [ring](../std/ring.alloy) | A [first-in, first-out queue](collections.md#ring) with a fixed capacity |
| [heap](../std/heap.alloy) | `Box` and the `Allocator` trait for [values in a heap](heap.md) |
| [list](../std/list.alloy) | A [list that grows](heap.md#lists) in memory from an allocator |
| [map](../std/map.alloy) | A [hash map that grows](heap.md#maps) in memory from an allocator |
| [table](../std/table.alloy) | A [hash map with a fixed capacity](collections.md#table) |
| [key](../std/key.alloy) | The trait `Key` for the [keys of both](heap.md#keys) |
| [heap_host](../std/heap_host.alloy) | `Host`, the [heap of the operating system](heap.md#the-heap-of-the-operating-system) |
| [heap_pool](../std/heap_pool.alloy) | `pool` declares an [allocator with a fixed number of slots](heap.md#a-pool-for-firmware) |
| [crc](../std/crc.alloy) | `crc32` over a byte slice, and `crc32_start`, `crc32_add` and `crc32_finish` for data in pieces |
| [io](../std/io.alloy) | `ByteSource` and `ByteSink` traits for [nonblocking byte streams](streams.md) |
| [frame](../std/frame.alloy) | A [codec for messages](streams.md#frames) of up to 64 bytes with a length and CRC |
| [hal](../std/hal.alloy) | `OutputPin` and `SerialPort` traits for [portable drivers](hal.md), and `serial_write` |
| [svd](../std/svd.alloy) | `svd_registers` [generates registers](svd.md) from a CMSIS-SVD file at compile time |
| [timer](../std/timer.alloy) | `sleep` for [tasks](async.md), and `timer_advance` for a periodic interrupt |
| [time](../std/time.alloy) | `ticks_since` for a wrapping u32 counter and `systick_reload` for an exact tick rate |

Field operations, big-endian reads and reload calculations return
`Option(u32)` to report invalid requests.

### Convert numbers

```alloy
word := widen(u32, byte);
low := narrow(u8, word & 0xFF);
total: i32 = widen(i32, sample) * gain;    // sample: i16 or u16
volts: f32 = widen(f32, sample) * 0.1;
count := narrow(u32, total);               // traps if negative
code := narrow(i16, trunc(volts * 1000.0)); // like (int16_t) in C, but checked
level := narrow(u8, round(volts * 10.0f));  // the nearest, 2.5 gives 3
hash := wrap(i32, product);                // the low 32 bits of an i64
```

`widen` and `narrow` keep the value. `widen` cannot fail. `narrow` traps if the
value does not fit, and in `#run` it fails compilation.

`widen` takes a destination that holds every value of the source on the
selected target: a wider integer, an unsigned integer in a wider signed one, an
integer of up to 16 bits in `f32` or up to 32 bits in `f64`, and `f32` in `f64`.
`narrow` works between integers, signed or not. A destination of fixed size is at
most as wide as the source. To go from `i8` to `u32`, widen to `i32` first.

The size of `usize`, `isize`, `c_long` and `c_ulong` depends on the target, so
`narrow` to these takes any integer: `narrow(usize, index)` compiles for every
target and traps if the `i32` is negative. `narrow` from `usize` and `isize`
takes any integer type as well. An alias counts as its type once a value has it
or a generic function gets it as `T`, so go through `i64` to convert a `c_long`
to `u64`.

`wrap` takes any integer to any integer type, as a cast between integers does in
C. It never traps. A smaller type keeps the low bits, so `wrap(u8, 300)` is 44
and `wrap(i8, x)` is negative if bit 7 of `x` is set. A larger type repeats the
sign of a signed source: `wrap(u32, x)` for an `i8` of -1 is `0xFFFFFFFF`.

`wrap` is not reserved: a program can have a function of this name. Only a call
whose first argument is the name of a number type or of a type parameter, as in
`wrap(T, x)`, is the conversion.

`narrow` also takes `f32` and `f64` to any integer type. It traps if the value
has a fraction, is out of range or is not a number, and a test or `#run` says
which. Negative zero gives 0.

Four builtins round an `f32` or `f64` to a whole number of the same type:

| | Rounds | 2.5 | -2.5 |
|---|---|---|---|
| `trunc(x)` | towards zero | 2.0 | -2.0 |
| `floor(x)` | down | 2.0 | -3.0 |
| `ceil(x)` | up | 3.0 | -2.0 |
| `round(x)` | to the nearest, halves away from zero | 3.0 | -3.0 |

They give what the C functions of these names give. They never trap: infinity
and NaN stay as they are. If the program declares a function with one of these
names, in any module or C header, calls in the whole program go to it. The
functions of `math.h` are an exception, as the builtins do the same. A function
pointer does not come before the builtin, so call it as `(round)(x)`. There are no conversions to a float that round.

`leading_zeros(x)` counts the zero bits above the highest one of a `u32`, `u64` or
`usize`. The result is a `u32`, and zero gives the width of the type: `leading_zeros(1)`
is 31 and `leading_zeros(0)` is 32. So `31 - leading_zeros(x)` is the base 2 logarithm
of a `u32` that is not zero, rounded down. The Cortex-M33 has an instruction for it. The
Cortex-M0+ calls a small function of the runtime.

A program can also have functions named `copy` and `leading_zeros`, which then come
before the builtins as above.

On an FPU, narrowing an `f32` to 32 bits or less takes a few instructions.
Without one, and for `f64` on all supported cores, the comparisons and
conversions are library calls from the runtime. Rounding needs no library: it is
one instruction for `f32` on an FPU that has it, such as that of the Cortex-M33,
and a few integer operations elsewhere. `narrow(T, trunc(x))` is cheaper than
`narrow(T, x)`, since it has no fraction to look for.

The optimizer removes the checks if it can see that the value fits, as above.
`low_byte(word)` is short for the second line.

### Parts of integers

```alloy
low_word :: (value: u64) -> u32 { return value.u32[0]; }

x: u64 = 0x1122334455667788;
second := x.u8[1];           // 0x77, a u8
top := x.u16[3];             // 0x1122, a u16
ready := x.bit[3];           // true, a bool
mode := x.bits[4..12];       // 0x78, a u64 like x
```

`.u8[i]`, `.u16[i]` and `.u32[i]` select a byte, halfword or word of an unsigned
integer, `.bit[i]` a single bit and `.bits[first..end]` a range of bits without
`end`. Everything counts from the least significant end, on every target. The
rest of the integer is ignored, so unlike `narrow` this never traps because of
a large value.

In a variable, a part can also be assigned. The other bits keep their values:

```alloy
x.u8[i] = 0xFF;
x.bit[5] = true;
x.bits[4..12] = 3;
```

- An index can be computed at run time. Like an array index, it is checked by
  the compiler if it is constant, and traps otherwise if it is out of bounds.
- The bounds of `.bits` must be constants. Either can be left out, as in
  `x.bits[60..]`. Use `field_read` for a range in a `u32` that is only known at
  run time.
- A value stored to `.bits` must fit, or it is an error or a trap.
- A part must be narrower than the integer. `x.u32[1]` works for a `usize` only
  on targets where that has 64 bits.
- A part has no address, so it cannot be borrowed. Storing to a part of a part,
  as in `x.u32[0].u8[1] = 2`, is not possible, but reading one is.
- `reg_load(STATUS).bit[3]` tests a bit of a register. To change one, load the
  register, change the value and store it.
- Parts work in `#run` functions and constants, but not in generator blocks.

## Reflection

See [target type descriptors](generators.md#target-type-descriptors) for
`type_info`, field attributes and declaration locations. The
[field iteration guide](generators.md#field-iteration-and-runtime-lookup)
covers generic `#for` expansion, checked field projections and opt-in
`#reflect` metadata.
