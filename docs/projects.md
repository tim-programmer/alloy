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
