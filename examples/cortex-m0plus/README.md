# Cortex-M0+ template

A starting point for a chip with a Cortex-M0 or M0+ core. There is no board
for it in this repository, so adapt it to yours.

| File | Contents |
|---|---|
| [start.S](start.S) | Vector table with the 32 external interrupts of ARMv6-M, and the code that sets up variables and calls `firmware` |
| [m0plus.ld](m0plus.ld) | 64 KiB of flash at `0x00000000` and 8 KiB of RAM at `0x20000000` |
| [main.alloy](main.alloy) | SysTick counts milliseconds, and the main loop measures itself. `#export` lets the startup call `firmware` |

From the repository root:

```sh
alloyc test examples/cortex-m0plus/main.alloy
alloyc project --target=thumbv6m-none-eabi --size --stack
```

The image is `build/alloy/thumbv6m-none-eabi/m0plus.bin`. The reports give
its size and the most stack it can use.

To adapt it:

- Set the memory regions in `m0plus.ld` from the memory map of your chip.
  Some chips need a header or a boot stage before the vector table, as the
  RP2040 does.
- Set `CLOCK_HZ` to the clock after reset, or to the one that your code sets
  up.
- Name the interrupt handlers after the vector number in the reference manual
  of your chip, from 16 for its first external interrupt.

The core has no divide instruction, no floating point and no atomic
instructions. Alloy links [runtime helpers](../../docs/projects.md#runtime-helpers)
for the first two, and
[masks interrupts](../../docs/language.md#cortex-m-interrupts-and-shared-words)
for the few instructions of an atomic change.
