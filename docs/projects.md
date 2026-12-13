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
Use `target()` to choose between `"host"` and an embedded target triple.
All arguments are strings. Input paths are relative to the project file.
Output names must be single filenames.

| Action | Effect |
|---|---|
| `build_test(source)` | Run tests on the host even during a cross build |
| `build_check(source)` | Check for the selected target |
| `build_exe(source, name, ...)` | Link a host program with optional C files or objects |
| `build_object(source, name)` | Compile a freestanding embedded object |
| `build_firmware(source, stem, startup, script)` | Assemble startup code and link with a linker script to produce stem.elf and stem.bin |
| `build_flash(source, stem, startup, script)` | Build and validate the board image selected for optional programming |

Firmware builds require clang, ld.lld and llvm-objcopy on PATH. They do
not program a device by default. The compiler validates the plan and input paths
before running actions in order. Every action runs on each build. Outputs
are staged until all actions pass, then published one file at a time under
`build/alloy/<target>/`. Steps cannot consume new outputs in the same run.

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
- Assembly or C that changes the stack pointer without frame data. Compile C
  with `-fstack-size-section` to include it.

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
