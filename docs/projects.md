# Project builds

Run `alloyc project` in a directory containing `build.alloy`, or supply
a script path. See [the compiler examples project](../build.alloy).
Use trusted projects only. Builds can execute tests and compile native code.

```sh
build/alloyc project
build/alloy/host/sensor
build/alloyc project --target=thumbv8m.main-none-eabi
```

A project uses [generator](generators.md) `#run` blocks and `#meta` helpers.
Use `target()` to choose between `"host"` and an embedded target triple,
`cpu()` to choose by the [core](#cores-and-extensions), and `float_abi()` to
choose by the [float ABI](#floating-point-and-the-fpu).
All arguments are strings. Input paths are relative to the project file.
Output names must be single filenames.

| Action | Effect |
|---|---|
| `build_test(source)` | Run tests on the host even during a cross build |
| `build_check(source)` | Check for the selected target |
| `build_exe(source, name, ...)` | Link a host program with optional C files or objects |
| `build_object(source, name)` | Compile an object for the target, or a position-independent host object |
| `build_firmware(source, stem, startup, script)` | Assemble startup code and link with a linker script to produce stem.elf and stem.bin |
| `build_flash(source, stem, startup, script)` | Build and validate the board image selected for optional programming |

Firmware builds run clang, ld.lld and llvm-objcopy, from the installation of
the compiler or else from PATH. They do
not program a device by default. The compiler validates the plan and input paths
before running actions in order. Every action runs on each build, but can
take its result from the [build cache](#build-cache). Outputs
are staged until all actions pass, then published one file at a time under
`build/alloy/<target>/`. A core other than the default adds its name, as in
`build/alloy/thumbv8m.main-none-eabi-cortex-m33/`, and `--float-abi=hard` adds
`-hard`. Steps cannot consume new outputs in the same run.

## C files in firmware

```c
build_firmware("main.alloy", "node", "start.S", "node.ld",
               "driver.c", "extra.S", "vendor/libdsp.a", "include", "vendor/include");
```

`build_firmware` and `build_flash` take more inputs after the linker script.
C files, assembly (`.S` or `.s`), objects and archives are linked into the
image. Directories are searched for headers, in this order, by all of the C
and `.S` files. There are no other flags, so put definitions into a header.
[Tests on a board](#tests-on-a-board) take the same inputs.

C files get the optimization level, CPU and float ABI of the program.
Objects and archives must use that ABI too. The linker does not always notice
when one does not, and floating-point arguments then end up in the wrong
registers. Functions that nothing uses are
left out. Clang provides headers such as `stdint.h`, but no C library. Even C
code without calls can need `memcpy` or `memset`, so add a library or a
[small file](../examples/freertos/runtime.c) with them.

## Modules of a program

`build_exe`, `build_firmware` and `build_flash` also compile each module that
the program [imports by name](language.md#import-by-name), and the modules that
those import in turn. Each one becomes an object of its own, with the flags of
the program, and is linked into it. The project file does not list them.

- In firmware, the `#interrupt` handlers of these modules are in the vector table.
- A module with only constants, types and private functions needs no object.
- Two objects cannot both contain a file that has variables, handlers, an
  `#executor` or exported functions, which is an error. If the program and a module both
  import `timer.alloy` by path, one of them has to import it by name.
  A file of the standard library needs a name for that, as in
  `#import "@std/timer.alloy" as timer;`. The check does not see variables that
  a `#run` block inserts, so a file with those belongs in one object as well.
- An object among the inputs that defines all global symbols of a module takes
  its place, such as one that `alloyc object` made before. The build then prints
  `using angles.o for module angles.alloy`, also if the source has changed since.
  An object with only some of these symbols defines them a second time, which the
  linker rejects. An archive does not replace a module.

`build_object` and `alloyc object` compile only the program itself. `alloyc build`
does too, and takes the objects of modules as inputs.

## Runtime helpers

Some operations have no instruction on a core, such as division on a
Cortex-M0+, 64-bit division, or floating point without an FPU. The code calls
helpers such as `__aeabi_uldivmod` and `__aeabi_fmul` for them instead. Every
image is linked with these helpers from LLVM's compiler-rt, which comes with
Alloy in [runtime](../runtime/README.md). They are built for the target the
first time and then come from the [build cache](#build-cache). Only the
helpers that the image calls are linked, and a library among the inputs that
provides the same ones takes precedence.

To link an object from `alloyc object` with another toolchain, build the
helpers as an archive with `alloyc runtime --target=TRIPLE helpers.a`, or use
the library of that toolchain, such as `libgcc.a`. These objects leave out the
`.note.GNU-stack` section that Clang adds to every ELF object, as GCC does for
bare metal, so GNU ld neither warns of objects without it nor makes the stack
executable. Host objects keep it.

## Floating point and the FPU

Code uses the soft-float ABI by default, which works on every Arm core: the
helpers do floating point, and values pass in integer registers. With
`--float-abi=hard`, code for a Cortex-M4, M7 or M33 uses the FPU instead,
and passes `f32` and `f64` values in its registers. Every command that takes
`--target` or `--board` takes it.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --float-abi=hard
build/alloyc test --board=frdm-mcxn947 --float-abi=hard \
    tests/float.alloy tests/float.c
```

- The FPU of these cores works in single precision, and `f64` still uses
  helpers, except on a [Cortex-M7](#cores-and-extensions) whose FPU does double
  precision.
- Startup code must turn the FPU on before the first floating-point
  instruction, or that instruction faults. Tests on a board do this
  themselves. Firmware sets bits 20 to 23 of CPACR:

  ```asm
  ldr r0, =0xE000ED88
  ldr r1, [r0]
  orr r1, r1, #0xF00000
  str r1, [r0]
  dsb
  isb
  ```

- Once an image has FPU instructions, the
  [stack report](#stack-and-task-storage) counts 108 bytes for each exception
  frame instead of 36, as the core can save the FPU registers too.
- The Cortex-M0+, M3, M23 and RV32IM have no FPU and accept only
  `--float-abi=soft`.

## Cores and extensions

Cores of one family can differ. The DSP extension of the Cortex-M33 is
optional, for example: the second core of an LPC55S69 or an MCXN947 has
none, and code that uses it faults there. So without `--cpu`, code runs on
every core of its target:

| Target | Default | Other cores |
|---|---|---|
| `thumbv6m-none-eabi` | `cortex-m0plus` | `cortex-m0` |
| `thumbv7m-none-eabi` | `cortex-m3` | |
| `thumbv7em-none-eabi` | `cortex-m4` | `cortex-m7` |
| `thumbv8m.base-none-eabi` | `cortex-m23` | |
| `thumbv8m.main-none-eabi` | `cortex-m33+nodsp` | `cortex-m35p`, `star-mc1` |
| `--board=frdm-mcxn947` | `cortex-m33`, its first core | |

`--cpu` names the exact core as Clang does. `+name` adds an optional extension
and `+noname` takes it away: `dsp` and `fp` for the Cortex-M33 family, `fp` for
the Cortex-M4, and `fp` and `fp.dp` for the Cortex-M7, whose FPU can do double
precision. `cortex-m7` means one that does, and `cortex-m7+nofp.dp` one that
works in single precision only. A core named with `+nofp` cannot have
`--float-abi=hard`, while `--float-abi=soft` never uses the FPU anyway.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --cpu=cortex-m33
build/alloyc test --board=frdm-mcxn947 --cpu=cortex-m33+nodsp \
    tests/float.alloy tests/float.c
```

- Every command that takes `--target` or `--board` takes `--cpu`. It applies
  to Alloy code, the [runtime helpers](#runtime-helpers), C files, startup
  assembly and the headers that `#c_import` reads, which see macros such as
  `__ARM_FEATURE_DSP`.
- Commands that take `--cpu` also take `--basepri`, except `runtime`. It lets
  [urgent interrupts](critical.md#let-urgent-interrupts-through) run during
  critical sections.
- A `.cpu` directive in an assembly file overrides `--cpu` for that file.
- Build each image for the core that runs it. On a chip with two different
  cores, that means two sets of options.

## C and Alloy together

Functions marked `#export` are global symbols under their own names, and C
declares them like other C functions. An Alloy module can also define the
functions of a C header that it imports, and share the structs of that header
with C. In the other direction use `#foreign "C"` or
[`#c_import`](language.md#imports). The
[FreeRTOS example](../examples/freertos/README.md) goes both ways.

## Build cache

Project builds keep compiled objects and linked images in
`build/alloy/.cache` and reuse them when nothing they depend on has changed.
The results are the same files that a build without the cache produces.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --explain-cache
build/alloyc project --target=thumbv8m.main-none-eabi --no-cache
build/alloyc cache info
build/alloyc cache clear
```

`--explain-cache` shows why each result was reused or not.

```
cache hit  object large_values.alloy
cache miss object blink.alloy (board.alloy changed)
cache part object uart_echo.alloy (board.alloy changed, same generated code)
```

Alloy compiles a program and all files that it imports by path as one unit, so
there is no reuse of single files. [Modules](#modules-of-a-program) imported by
name have their own entries. These are the stages.

| Stage | Reused if |
|---|---|
| Whole compilation of a program | All inputs, flags and tools are the same (`hit`) |
| LLVM optimization and code generation | The frontend ran again, but its LLVM IR is the same (`part`), for instance after editing a comment |
| Startup assembly and C files of firmware | The source, its headers, flags and Clang are the same |
| Linking and the `.bin` image | The objects, linker script and tools are the same |

Planning, tests, `build_check`, size and stack reports, budgets, the flash
image check and programming always run. Linking host programs and compiling
their C files is not cached either. A failed step is never stored.

Inputs are compared by content. They include all imports, package manifests
and `alloy.lock`, generator files such as SVD descriptions, and C headers.
Files that appear or disappear count too, if they would change which file is
found, and so do changed symbolic links. Flags, the target, the compiler,
Clang, LLD and their shared libraries are part of every entry. Tool contents
are hashed again when their size, inode or timestamps change.

Some results are not recorded, because their inputs or messages cannot be
known. The frontend or tool then runs in every build.

- Programs whose generators print or warn
- C headers and assembly that use `__has_include`, `#embed`, computed
  includes, `.include`, `.incbin` or the date and time macros
- Linker scripts that name other files, as with `INCLUDE`
- Files edited while the build was reading them

Each target and set of flags has its own entries, and the last 16 versions of
a step are remembered. Entries are written completely or not at all, so
several builds can share a cache. Damaged entries are ignored and rebuilt.
Above 512 MiB the least recently used ones are removed.

`alloyc cache clear [directory]` removes only files that the cache made, and
refuses a directory that is not a cache. `object` and `build` use a cache
only with `--cache-dir=PATH`.

Do not share a cache with people you do not trust, as it holds code that ends
up in your program. Wrapper scripts in place of Clang are hashed, but not
what they run.

Median times of seven runs for the two board projects in this checkout on a
12-thread desktop, with tests included:

| Build | build.alloy | hal.build.alloy |
|---|---|---|
| `--no-cache` | 1145 ms | 677 ms |
| Empty cache | 1373 ms, 15 of 17 steps built | 963 ms, 4 of 4 built |
| Nothing changed | 283 ms, all 17 reused | 375 ms, all 4 reused |
| Edit to blink.alloy | 376 ms, 14 reused | - |
| Edit to the shared board.alloy | 513 ms, 11 reused | - |

Most of the extra time with an empty cache goes into hashing LLVM and Clang
once. The warm time is mostly tests.

## Board builds and programming

`alloyc project --board=frdm-mcxn947` selects the Cortex-M33 target and
writes to `build/alloy/frdm-mcxn947/`. In a project, `board()` returns
the selected board name or an empty string for host and triple-only builds.

```c
#run {
    if (board() == "frdm-mcxn947") {
        dir := "examples/frdm-mcxn947/";
        build_flash(dir + "blink.alloy", "blink-flash",
                    dir + "flash_start.S", dir + "flash.ld");
    }
}
```

`build_flash` takes the same arguments as `build_firmware` and designates
one image for programming. The compiler checks its size, stack pointer
and vector entries against the board example's layout. Only the explicit
CLI flag `--flash` initiates programming, after all steps and publication
succeed. The driver uses `/opt/linkserver/LinkServer` by default. Set
`ALLOY_LINKSERVER` to override the executable path. See the
[board guide](../examples/frdm-mcxn947/README.md#internal-flash-boot)
before replacing firmware.

## Tests on a board

```sh
build/alloyc test --board=frdm-mcxn947 examples/math.alloy
build/alloyc test --board=frdm-mcxn947 --probe=SERIAL -Oz examples/math.alloy
```

This runs the `#test` functions of a file on a connected FRDM-MCXN947 and prints
the same report as on the host. Add `--float-abi=hard` to use the FPU. It needs
Clang, LLD and LinkServer, found as for programming above, and no GDB. `--probe`
chooses one of several boards. The default level is `-O2`, as for firmware.
`build_test` in a project always uses the host.

Each test is linked and loaded into RAM as an image of its own, so it starts
with fresh memory even if the test before failed. Flash is never written. Up to
384 KiB of RAM hold its code, data and stack. After the last test a reset
starts the program in flash again.

Registers are real, and every `#interrupt` handler of the file is in the vector
table. Interrupts are masked when a test starts. Enable them with the foreign
function `enable_interrupts`. `wait_interrupt`, `memory_barrier` and
`dma_address` are there as well, as in the
[board examples](../examples/frdm-mcxn947/README.md). C files and other
[inputs](#c-files-in-firmware) can follow the name of the test file, and Alloy
functions keep their names for them. A test that needs a C function from
nowhere fails to link.

```alloy
#foreign "C" {
    enable_interrupts :: ();
    wait_interrupt :: ();
}
// With the SysTick registers declared as in examples/frdm-mcxn947/board.alloy.
#shared ticks: u32 = 0;
#interrupt(15) SysTick_Handler :: () { atomic_add(ticks, 1); }

#test timer_runs :: () {
    #unsafe {
        reg_store(TICK_LOAD, 9999);
        reg_store(TICK_VALUE, 0);
        reg_store(TICK_CONTROL, 7);
        enable_interrupts();
        while (atomic_load(ticks) < 5) { wait_interrupt(); }
    }
}
```

With an RTOS, the body of a test starts the kernel and never continues. A task
then calls the foreign function `pass_test`, or `#trap("reason")` to fail. C
can define `SVC_Handler` and `PendSV_Handler`, which such kernels need.

```sh
build/alloyc test --board=frdm-mcxn947 test.alloy kernel.c port.c include
```

Besides failed checks, the report tells a hard fault with its address, a stack
overflow, an interrupt without a handler, and a test without a result after ten
seconds. The board only sends a number, so messages take no space in RAM.

| Difference from the host | Effect |
|---|---|
| `simulate_interrupt`, `simulate_mask` and `simulate_pending` | The test is skipped |
| Registers that a test expects to work like memory | The test fails or faults. Keep such tests for the host |
| Peripherals, clocks and pins | Keep their settings until the last test is done. Only SysTick and interrupts are stopped between tests, so a test has to stop its own DMA transfers, which could write into the memory of the next one |

## Optimization and firmware budgets

```sh
build/alloyc project --board=frdm-mcxn947 -Oz --size --max-flash=131072 --max-ram=28672
build/alloyc size build/alloy/frdm-mcxn947/blink-flash.elf
```

Use one of `-O0`, `-O1`, `-O2`, `-O3`, `-Os`, `-Oz` with `build`, `object` or
`project`. Host builds default to O0 and embedded builds to O2. With `-g`
the default is O0. An explicit level wins. Size optimization also marks
the LLVM functions for size. Measure each firmware to choose a level.

`--size` prints one row per linked firmware. Decimal byte limits
`--max-image`, `--max-flash` and `--max-ram` imply reporting and apply to
each image separately. Exceeding any limit aborts before publication or
programming. The standalone `size` command accepts the same limits.

Reports use loadable segments of little-endian ELF32 executables. Image
counts the physical span of file-backed segments, including padding.
For the Arm memory map, addresses from 0x20000000 through 0x3fffffff
count as SRAM. Other load addresses count as flash. For RISC-V the
estimate uses writable segments for RAM and read-only or relocated load
data for flash. Each region counts the span from first to last byte.
These estimates assume one contiguous bank per region. RAM includes
zero-initialized storage and RAM-resident code. Reserve space separately
for stack and heap outside the segments. Debug sections have no cost here.

## Stack and task storage

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --stack --max-stack=208 --max-tasks=150 examples/resources/build.alloy
build/alloyc stack examples/resources/build/alloy/thumbv8m.main-none-eabi/tasks.elf
```

`--stack` prints the largest stack use of each linked firmware and writes
`<stem>.resources.json` next to the image. `--max-stack` and `--max-tasks`
imply it and set limits in bytes. Exceeding one stops the build like the other
budgets. `alloyc stack` also lists every function and takes `--json=PATH`.

```
tasks  stack=208  tasks=150 bytes (2 slots, part of ram)
  entry  100  Reset_Handler 0 > firmware 40 > average 60
  interrupt 2-14,17-171  36  exception 36 > Default_Handler 0
  interrupt 15  36  exception 36 > SysTick_Handler 0
  interrupt 16  36  exception 36 > Sample_Handler 0
```

The numbers depend on the optimization level, as they come from the linked
image. Frame sizes are those recorded by LLVM, or the sum of all stack
adjustments in the function if that is larger. The calls come from the
machine code, after inlining. Tail calls count as ordinary calls. Assembly
counts as zero if it never changes the stack pointer.

### Interrupts

Each interrupt adds an exception frame of 32 bytes and up to 4 bytes for
alignment, or 108 bytes in total if any code uses floating-point
instructions. By default the total assumes that every handler interrupts
another one once. A handler in several vector table entries counts once per
entry. One that never returns, such as a default handler, counts once.

Use `--interrupt-nesting=N` if priorities allow at most N active handlers. It
counts the N largest ones. The table is found by its reset vector, which must
be the ELF entry point.

The total assumes one stack. It does not include the additional state saved
when a non-secure interrupt stops secure code on TrustZone devices.

Bounds for six programs were
[compared with a board](../examples/frdm-mcxn947/README.md#compare-stack-reports-with-the-board).

### Tasks

`task_poll` runs [tasks](async.md) on the stack of its caller. Its part
covers the deepest poll or cancellation of any task, and shows separately as
`task_poll` unless it was inlined. Tasks do not add up, because only one runs
at a time.

`tasks=` is the static storage of the executor and its events. It is already
in the RAM figure, so do not add the two. The stack is not in the RAM figure.

### Unknown bounds

The total is `unknown` if the program can reach one of these, and then any
`--max-stack` fails.

- Recursion
- Calls or jumps through a pointer, including `&dyn` methods. RISC-V jump
  tables for large `match` statements also count.
- Functions with a dynamic frame or a stack switch
- Assembly or C that changes the stack pointer without frame data, in a loop
  or by an amount in a register. C files of a project have frame data, and
  `-fstack-size-section` adds it to others. Without a loop, the analysis adds
  up what each step claims, which covers the assembly of the runtime helpers.

An RTOS switches stacks, so its total is always unknown. `alloyc stack` still
lists a bound for each task function, to which the context that the kernel
saves and an exception frame have to be added.

If you know a limit, state it for the function and everything it calls.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --max-stack=400 --assume-stack=depth=300 examples/resources/unbounded.build.alloy
```

The report lists each assumption and why it was needed. An assumption never
replaces a computed result, and one below the function's own frame is an
error. Without it, this [example](../examples/resources/unbounded.alloy) fails
on purpose.

The JSON report has `version` 1. Unknown values are `null`, and their reasons
are in the `unknown` field of the function. `interrupts` gives the number of
activations counted in the total, and `assumptions` every supplied value.
