# Alloy

Alloy is an experimental C-like language for embedded systems. The C++23 front end
checks an entry file and its imports. The LLVM backend runs embedded tests and builds
host executables, freestanding objects and firmware for Cortex-M and RISC-V.

New to Alloy? Start with [getting started](docs/getting-started.md), which goes
from installing to code for a microcontroller and lists the other guides. The
[language reference](docs/language.md) has every rule.

## Build and test

Use CMake 3.22+, Ninja, a C++23 toolchain, LLVM 23 with Clang, LLD and
libclang, libxml2 development files, and Python 3 for the compiler regression
suite. The compiler runs `clang`, `lli`, `ld.lld` and `llvm-objcopy` from PATH,
which have to belong to the same LLVM, unless it was built with the
[`fetch` preset](#without-llvm). Tested on x86-64 Linux. Run from the project
directory.

```sh
cmake --preset default
cmake --build --preset default
ctest --preset default
```

This builds an optimized compiler, `build/alloyc`. If CMake does not find LLVM
or finds another version, add `-DLLVM_DIR="$(llvm-config --cmakedir)"` to the
first command. Builds use [ccache](https://ccache.dev) if it is installed, unless
you add `-DALLOY_CCACHE=OFF`. The other [presets](CMakePresets.json) work the
same way.

| Preset | Directory | Purpose |
|---|---|---|
| `default` | `build` | Optimized compiler, used in all instructions |
| `fetch` | `build-fetch` | Optimized compiler with its own LLVM, see below |
| `editor` | `build-release` | [Second copy](docs/editor.md) for the language server, without tests |
| `debug` | `build-debug` | Debugging the compiler itself |
| `sanitize` | `build-sanitize` | Tests with AddressSanitizer and UndefinedBehaviorSanitizer, needs Clang |
| `fuzz` | `build-fuzz` | [Fuzz targets](docs/testing.md#fuzzing), needs Clang |

### Without LLVM

The `fetch` preset downloads the official LLVM 23 package for x86-64 or ARM64
Linux, about 1.1 GB, and builds zlib, zstd and libxml2 from source. It needs
CMake 3.28, `tar` and `zstd`, and keeps 1.4 GB of LLVM below `build-fetch`.
Every download is checked against a SHA-256 hash in
[Dependencies.cmake](cmake/Dependencies.cmake).

```sh
cmake --preset fetch
cmake --build --preset fetch
ctest --preset fetch
```

That compiler prefers the LLVM programs that came with it to those on PATH.
Linking programs for the host still needs the system linker and C library.

### Windows

On x86-64 or ARM64 Windows, the `fetch` preset downloads the LLVM package for
Windows, about 900 MB, and unpacks the 1 GB that Alloy uses. Build in a
Developer PowerShell for Visual Studio 2022 or later with the C++ workload,
which brings CMake and Ninja, and install Python 3 for the tests:

```sh
cmake --preset fetch -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl
cmake --build --preset fetch
ctest --preset fetch
```

The compiler is `build-fetch\alloyc.exe`, with `libclang.dll` next to it.
Programs for the host link with the libraries of Visual Studio. To run tests on
a board, put `LinkServer.exe` on PATH or name it in `ALLOY_LINKSERVER`.
[The Windows workflow](.github/workflows/windows.yml) builds and tests every
change.

### Install

```sh
cmake --install build --prefix ~/.local
```

This installs `bin/alloyc`, the standard library in `share/alloy/std`, the
Neovim files in `share/alloy/editors` and the licenses in `share/doc/alloy`.
From `build-fetch` it also installs Clang, LLD, `lli`, `llvm-objcopy` and
libclang in `lib/alloy/llvm`, about 800 MB in total, so that the compiler works
without LLVM on the system. `install_manifest.txt` in the build directory lists
every installed file.

### Examples

To build the examples together, run `build/alloyc project`. See
[project builds](docs/projects.md) for cross compilation and firmware images.

For FRDM-MCXN947, see the [flash and RAM guide](examples/frdm-mcxn947/README.md).

See [editor setup](docs/editor.md) for `alloyc lsp`, Neovim and VS Code.

[Local packages](docs/packages.md) use `alloy.json`, `alloy.lock` and named imports.

## Write and run embedded tests

Keep tests beside the functions they exercise. No test library or `main`
function is needed.

```c
square :: (x: i32) -> i32 {
    return x * x;
}

#test square_negative :: () {
    #assert(square(-3) == 9);
}
```

Try the [complete example](examples/math.alloy) with two tests and a host entry point.

```sh
build/alloyc test examples/math.alloy
build/alloyc ir examples/math.alloy > build/math.ll
build/alloyc build examples/math.alloy build/math
./build/math
```

The test command prints the following summary.

```text
PASS square_negative
PASS sum_squares
2 passed, 0 failed
```

The runner checks the whole file and starts a separate `lli` process for each
test in source order. Each test has a ten-second timeout and only pulls in
helpers it calls. Failures include the test name and, for assertions and
checked arithmetic, a source diagnostic. Later tests still run. A failed
suite exits with status 1. A file without tests reports zero tests and
succeeds. Tests execute native code on your host, including any foreign
calls. Run tests only from sources you trust. With a FRDM-MCXN947 connected,
`alloyc test --board=frdm-mcxn947` runs them
[on the board](docs/projects.md#tests-on-a-board) instead.

## Check borrows and handle errors

The [borrow example](examples/borrows.alloy) updates disjoint fields and
slices. [Loops](examples/loops.alloy) covers integer ranges
and changes a byte buffer in place. [Events](examples/events.alloy) shows exhaustive pattern matching.
[Sensor readings](examples/results.alloy) uses `Result`, `Option` and `?`
with scope cleanup on success and failure.

```sh
build/alloyc test examples/borrows.alloy
build/alloyc test examples/loops.alloy
build/alloyc test examples/events.alloy
build/alloyc test examples/results.alloy
```

## Generate declarations at compile time

[Reflection](docs/generators.md#target-type-descriptors) supports LLVM target layouts,
field attributes and generic field iteration. Try `build/alloyc test examples/type_info.alloy`.

[The register generator](examples/metaprogramming/device.alloy) reads a CMSIS-SVD
file and emits typed register declarations and field masks. [Use it](docs/svd.md)
with a vendor's device description. [The layout example](examples/metaprogramming/layout.alloy)
uses reflection and a temporary byte buffer to generate offsets and a table.

```sh
build/alloyc expand --target=thumbv8m.main-none-eabi examples/metaprogramming/device.alloy
build/alloyc test examples/metaprogramming/device.alloy
build/alloyc test examples/metaprogramming/layout.alloy
```

Generators build declarations from [validated parts](docs/generators.md#structured-declarations),
and errors point back at the input file. Use `--depfile=PATH` with `object` or `build`
to track generator inputs.
See the [generator guide](docs/generators.md) for staging, input restrictions,
diagnostics and limits. The host compiler uses libxml2 for XML input.

## Allocate on the host

[Boxes](docs/heap.md) own a value in memory from an allocator that their type
names. Programs that name none cannot allocate. [The tree](examples/tree.alloy)
keeps its nodes in the heap of the operating system. Firmware can use a
[pool](docs/heap.md#a-pool-for-firmware) with a fixed number of slots instead.

```sh
build/alloyc test examples/tree.alloy
```

## Store values without a heap

[Fixed-capacity collections](docs/collections.md) keep a bounded number of values,
including ones with destructors, in storage their owner provides. [The sample
queue](examples/sample_queue.alloy) batches samples that each own a buffer.

```sh
build/alloyc test examples/sample_queue.alloy
```

[Another example](examples/shared_queue.alloy) shares a queue between an interrupt
handler and the main program.

## Read and write byte streams

[Nonblocking streams](docs/streams.md) tell a transferred byte, a device that is
not ready and a device error apart. [The example](examples/streams.alloy) uses a
ring and a scripted device, with direct calls and through a trait object.

```sh
build/alloyc test examples/streams.alloy
```

A serial port can also be [served by its interrupt](docs/streams.md#use-interrupts),
with a queue in each direction. [The example](examples/serial_queues.alloy)
simulates the port and the interrupt.

[Frames](docs/streams.md#frames) carry messages over such a stream.
[The telemetry example](docs/streams.md#telemetry-example) answers framed requests
in a host model and on the FRDM-MCXN947, where it reads the serial port through the HAL.

```sh
build/alloyc test examples/telemetry/model.alloy
build/alloyc project --target=thumbv8m.main-none-eabi telemetry.build.alloy
```

## Combine with C firmware

Projects can [add C files](docs/projects.md#c-files-in-firmware), assembly and
libraries to an image. [The FreeRTOS example](examples/freertos/README.md) runs
two Alloy tasks on the FRDM-MCXN947, with tests on the board.

## Generate a lookup table

[The squares example](examples/tables.alloy) fills a fixed array in a loop
at compile time with `SQUARES :: #run make_squares();`. The compiler emits
the result as read-only data. The example checks one entry during compilation
and tests a dynamic lookup on the host.

```sh
build/alloyc test examples/tables.alloy
build/alloyc object --target=thumbv8m.main-none-eabi examples/tables.alloy build/tables.o
llvm-objdump -s -j .rodata build/tables.o
```

## Choose the layout of a fixed array

```c
Sample :: struct { channel: u8; reading: i32; }

rows: #aos [2]Sample = [Sample.{1, 100}, Sample.{2, 200}];
columns: #soa [2]Sample = [Sample.{1, 100}, Sample.{2, 200}];
```

Both use `samples[i].reading`. The default `#aos` stores complete records
together. With `#soa`, all readings occupy consecutive memory locations.
The [layout example](examples/layout.alloy) covers field references, updates
and whole-row assignment. Run it on the host and compile it for Cortex-M33.

```sh
build/alloyc test examples/layout.alloy
build/alloyc object --target=thumbv8m.main-none-eabi examples/layout.alloy build/layout.o
```

## Cross-compile a module

Use Clang built with ARM and RISC-V targets. The `object` command emits a
relocatable ELF file without linking startup code, a C runtime or tests.
No `main` function is required. Functions marked
[`#export`](docs/language.md#names-and-control-flow) become symbols that startup
code and C can call, and the others stay private to the object. Use a
board-specific linker script, startup code and the
[runtime helpers](docs/projects.md#runtime-helpers) when linking firmware.

```sh
build/alloyc test examples/embedded.alloy
build/alloyc object --target=thumbv7em-none-eabi examples/embedded.alloy build/m4.o
build/alloyc object --target=riscv32-unknown-elf examples/embedded.alloy build/rv32.o
llvm-objdump -d build/m4.o build/rv32.o
```

| Target | CPU or ISA | ABI |
|---|---|---|
| `thumbv6m-none-eabi` | Cortex-M0 and M0+ Thumb | ARM EABI, soft float |
| `thumbv7m-none-eabi` | Cortex-M3 Thumb | ARM EABI, soft float |
| `thumbv7em-none-eabi` | Cortex-M4 and M7 Thumb | ARM EABI, soft or hard float |
| `thumbv8m.base-none-eabi` | Cortex-M23 Thumb | ARM EABI, soft float |
| `thumbv8m.main-none-eabi` | Cortex-M33 Thumb, without DSP unless `--cpu` adds it | ARM EABI, soft or hard float |
| `riscv32-unknown-elf` | RV32IM | ILP32 |

`check` and `ir` accept the same target option. `--cpu` names the
[exact core](docs/projects.md#cores-and-extensions), such as `cortex-m33` with
its DSP extension, and `--float-abi=hard` uses the
[FPU](docs/projects.md#floating-point-and-the-fpu) of a Cortex-M4, M7 or M33.
For a complete Cortex-M0+ image, see the
[template](examples/cortex-m0plus/README.md). The target controls the
pointer layout and the widths of `usize` and `isize`, including inside
`#run`. The `test` command always runs on the host.

## Try the front end

```sh
build/alloyc check examples/demo.alloy
build/alloyc parse examples/demo.alloy
build/alloyc tokens examples/demo.alloy
echo 'x := 32.0f; mut y: int = 12;' | build/alloyc ast -
echo 'x := ;' | build/alloyc parse -
```

The last command deliberately produces a syntax error. All commands accept
`-` for stdin. Use `parse` for syntax alone and `check` for syntax and semantic
analysis. Both commands are silent on success unless a generator issues a warning. Token output includes zero-based
byte offsets and an end marker. AST output uses parenthesized nodes.
Exit codes are 0 for success, 1 for source errors and 2 for invocation or I/O
errors. Diagnostics go to stderr with one-based line and column numbers.

## Implementation

- [Lexer](src/Lexer.cpp) retains literal spellings and skips comments.
- [Parser](src/Parser.cpp) uses recursive descent for declarations and statements
  and a precedence-based expression parser. It recovers at statement boundaries.
- [Source diagnostics](src/Diagnostics.cpp) and the [AST](src/Frontend.h) use LLVM Support and a flat
  vector of nodes linked by indices. Keep the source buffer alive for as long
  as tokens or nodes reference its text.
- [Generators](src/Generator.cpp) evaluate module-level `#run` blocks before
  [generic expansion](src/Expand.cpp) and semantic analysis.
- [Semantic analysis](src/Sema.cpp) collects types and signatures, checks
  module bindings, then visits function bodies with a stack of lexical scopes.
  Types are interned within one invocation of the checker.
- [Move analysis](src/Ownership.cpp) joins ownership state across branches
  and loops. [Borrow checking](src/Borrow.cpp) tracks field and slice loans,
  follows control flow and infers or checks return origins across calls.
- [Compile-time evaluation](src/Comptime.cpp) interprets a bounded subset of
  checked expressions and functions. Try [factorial](examples/comptime.alloy).
- [LLVM backend](src/Backend.cpp) uses checked types and resolved names to
  generate and verify LLVM IR. The `ir` and `build` commands exclude test
  functions and their diagnostic code.
- [Driver](src/main.cpp) owns the buffer and stops before parsing on lexical errors.

Try a semantic diagnostic with a syntactically valid program.

```sh
echo 'main :: () { x := 1; x += 1; }' | build/alloyc check -
```

Declare `mut x := 1;` to allow the assignment. See
[semantic tests](tests/semantics.py) for more examples.

## Current limits

- A host `main` takes no arguments and returns `i32` or `void`, which exits
  with status zero. There is no heap and no library for printing on the host,
  so programs call C for these, as in [getting started](docs/getting-started.md).
- Only tests can use registers and interrupts on the host, where they are
  simulated. Programs that use them need an embedded target.
- A module constant or binding that holds a single number or pointer has no
  address. Arrays, structs and unions at module scope do.
- `#c_import` reads functions, and structs of numbers, pointers, fixed arrays
  and other such structs, with C's layout, and
  C unions as blocks of memory. Enums, bitfields, macros and structs passed by
  value do not come in.
- A successful check does not establish memory safety. See the
  [limits of checking](docs/language.md#limits-of-checking).
- Boards: the compiler builds for any Cortex-M or RV32IM chip, and runs and
  programs only the FRDM-MCXN947.

## Use Alloy modules and C drivers

```sh
build/alloyc build examples/interop/main.alloy build/sensor examples/interop/sensor.c
./build/sensor
```

Use `#import "path.alloy";` or `#c_import "driver.h";` at module scope.
Imports resolve relative to the importing file and share a declaration
namespace. The compiler reads C prototypes with libclang. To supply their
implementations, pass C sources or object files after the host output path.
When cross-compiling, compile matching C objects separately and link them
with the Alloy object. Imported C calls require `#unsafe`.

A header can also share its structs, with C's layout, and Alloy can define the
functions that it declares, checked against the prototypes. That is how a C
module moves to Alloy while C code keeps its state. `-I` and `-D` give the
header what the C build gives it. In [the shared state
example](examples/shared-state/filters.alloy), C owns the state of filters that
Alloy implements:

```sh
build/alloyc object -I examples/shared-state/include -D HISTORY_LENGTH=8 \
    examples/shared-state/filters.alloy build/filters.o
clang -I examples/shared-state/include -DHISTORY_LENGTH=8 \
    examples/shared-state/meter.c build/filters.o -o build/meter
./build/meter
```

C can also call Alloy back, by name if the function is marked
[`#export`](docs/language.md#names-and-control-flow), or through a
[function pointer](docs/language.md#function-pointers), such as the compare
function of `qsort` in [callbacks.alloy](examples/callbacks.alloy).

To link Alloy into a program or library that another toolchain builds, compile
it to an object. Without `--target`, `alloyc object` compiles for the host,
and the object is position-independent, as with `-fPIC`. So a shared library
can hold it as well as a program:

```sh
build/alloyc object examples/embedded.alloy build/embedded.o
clang -shared build/embedded.o -o build/libembedded.so
```

C declares the exported Alloy functions under their own names, such as
`size_t scale_sample(size_t sample);` here. A `main` in the object becomes the
`main` of the program.

## Embedded peripherals and library

See [registers](examples/registers.alloy), [interrupts](examples/interrupts.alloy)
and [standard library examples](examples/standard.alloy). The
[FRDM-MCXN947 blink demo](examples/frdm-mcxn947/README.md#systick-red-led-and-uart-demo)
uses these features in a RAM image with UART output and a SysTick handler.

```sh
build/alloyc test examples/frdm-mcxn947/model.alloy
examples/frdm-mcxn947/blink.sh
```

[Critical sections](docs/critical.md) protect data shared with interrupt
handlers. Host tests can run a handler at every possible moment.

```sh
build/alloyc test examples/critical.alloy
```

[Async functions](docs/async.md) run several tasks from fixed storage, woken
by interrupts.

```sh
build/alloyc test examples/async.alloy
```

[Budgets](docs/projects.md#stack-and-task-storage) limit flash, RAM, stack and
task storage. The compiler derives the largest stack use from the linked
firmware.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --max-stack=208 --max-tasks=150 examples/resources/build.alloy
```

Project builds reuse unchanged objects from a
[build cache](docs/projects.md#build-cache). Add `--explain-cache` to see why
something was rebuilt.

[`alloyc fmt`, `alloyc lint` and `alloyc doc`](docs/tools.md) format sources,
report suspicious code and write linked API pages from `///` comments.

[Seed programs and sanitized fuzz targets](docs/testing.md) test every compiler
stage from the lexer to LLVM lowering.

The [hardware abstraction layer](docs/hal.md) runs one UART echo on a simulated
port and on the board. Device handles prevent reuse after closing, and a
comparison checks that static traits add no instructions to `-O2` operations.

```sh
build/alloyc test examples/hal/sim.alloy
build/alloyc project --target=thumbv8m.main-none-eabi hal.build.alloy
python3 examples/hal/compare/compare.py build/alloyc
```

## FRDM-MCXN947 diagnostic

[Build the RAM-only image](examples/frdm-mcxn947/README.md#ram-diagnostic) for core 0 with
`examples/frdm-mcxn947/build.sh`. It uses the Alloy object, a minimal startup
file and a linker script. The regression suite verifies the ELF and vector
table with LLD, llvm-nm and llvm-objcopy. No connected hardware is required.

## Inspect generated code

```sh
build/alloyc expand examples/generics.alloy
build/alloyc test examples/generics.alloy
build/alloyc check --target=thumbv8m.main-none-eabi examples/reflection.alloy
```

Use [generic templates](examples/generics.alloy) to specialize functions
and structs with `#insert`. Check target-specific sizes, offsets, alignment
and field counts with [compile-time assertions](examples/reflection.alloy).

Constrain generics with [traits](docs/language.md#traits-and-static-dispatch).
Run `build/alloyc test examples/traits.alloy` for a counter that implements
two traits. Inspect the direct calls with `build/alloyc ir examples/traits.alloy`.

Try [nested patterns](examples/patterns.alloy) and [generic inference with
associated types and default methods](examples/associated.alloy). For
[borrowed trait objects](docs/language.md#borrowed-trait-objects), run
`build/alloyc test examples/dispatch.alloy` or inspect the vtables with
`build/alloyc ir examples/dispatch.alloy`.

Use the built-in [Drop trait](docs/language.md#automatic-resource-destruction)
to release owned resources on normal scope exit, return and `?` propagation.
Try `build/alloyc test examples/drop.alloy` for a move-only device lease.

## Debug an Alloy program

Pass `-g` to `build`, `object`, `ir` or `project` to emit source locations
and variable information. Install `llvm-dwarfdump` for the debug regression tests.

```sh
build/alloyc build -g examples/math.alloy build/math
gdb -nx -batch build/math -ex 'break math.alloy:2' -ex run -ex 'print x'
```

GDB should stop in `square` with `x = 6`. Alloy uses C-compatible DWARF
and GDB's C expression syntax. Inspect parameters and locals including
scalars, pointers, ordinary structs, fixed arrays and slices (data and len).
Tagged sums and SoA storage are opaque. Generated code may point to
synthetic source files. Embedded debug builds default to `-O0` in place of the
default `-O2`, so check image size and timing before using them on a device.
See the [FRDM-MCXN947 instructions](examples/frdm-mcxn947/README.md#debug-alloy-source)
for a RAM-only hardware check.

## License

Copyright 2026 Tim Simpson. Licensed under the
[Apache License, Version 2.0, with LLVM Exceptions](LICENSE). The exception
lets you ship programs compiled with Alloy, including the parts of `std/` and
of the [runtime helpers](runtime/README.md) in them, without the license text
or notices. The runtime helpers come from LLVM's compiler-rt, under the same
license. The device description
`examples/frdm-mcxn947/mcxn947.svd` is from NXP and has a
[BSD license](examples/frdm-mcxn947/mcxn947.svd.LICENSE).
