# FRDM-MCXN947 RAM diagnostic

From the repository root, run

```sh
build/alloyc test examples/frdm-mcxn947/diagnostic.alloy
examples/frdm-mcxn947/build.sh
llvm-readelf -l build/frdm-mcxn947/diagnostic.elf
```

The build requires Clang with Arm support, LLD, llvm-objcopy and llvm-nm.
It creates a debugger-loadable ELF and a flat RAM image. It never connects
to a probe or writes flash. The image assumes privileged secure execution
on core 0 with writable SRAM at 0x30000000, using the first 32 KiB of the
RAM region listed in LinkServer's MCXN947 device description.
The initial stack is at 0x30008000. The linker reserves at least 4 KiB for it.

The debugger must load the ELF into RAM and start the Thumb entry
`Reset_Handler`. This replaces existing contents of that RAM and changes
the running core's state. Only use a board available for debugging.
The minimal startup masks interrupts, initializes the stack, clears BSS,
calls Alloy and loops at `finished`. It does not initialize board clocks,
configure external interrupts, or implement a flash boot header.

Inspect the 32-bit word at `alloy_status` after reaching `finished`.
The expected value is `0x414C4C59`. The diagnostic writes 21 first, reads
it back through a volatile load, sums a slice and compares the result
with a compile-time constant. A mismatch produces `0xBAD`. The host test
uses a local word in place of the linker-allocated result location.
