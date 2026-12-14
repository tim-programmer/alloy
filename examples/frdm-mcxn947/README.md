# FRDM-MCXN947 examples

## Internal flash boot

From the repository root, build the compiler and board examples. These
commands leave the board untouched.

```sh
cmake --build --preset default
build/alloyc project --board=frdm-mcxn947
```

The [project](../../build.alloy) selects `blink-flash.bin` for programming.
Look in `build/alloy/frdm-mcxn947/` for this file and its matching ELF.
The other images, `blink.bin` and `diagnostic.bin`, are for RAM only.

**Programming replaces the current boot application.** Save any firmware
you need to restore first. Use a development board configured for plain
unsigned internal flash boot on core 0 with core 1 idle. See the
[NXP boot workflows](https://docs.mcuxpresso.nxp.com/secure/latest/06_processor_specific_workflow.html).
Connect MCU-Link at J17, stop active debugger sessions and check the probe.

```sh
/opt/linkserver/LinkServer probes
```

With only the intended probe attached, program, verify and reset with

```sh
build/alloyc project --board=frdm-mcxn947 --flash
```

For multiple probes append `--probe=SERIAL` using the full MCU-Link serial
number. The driver sets probe firmware updates to `none`, loads without
requesting a mass erase or automatic reset, verifies the same bytes and
then requests a wire reset. A failure stops the sequence. A failed write
or verification can leave an incomplete image. There is no rollback.

Check for the red LED toggling every 500 ms and `Alloy ready` followed by
`tick` twice a second over MCU-Link UART at 115200 8N1. Power cycle with
the debugger disconnected to confirm standalone boot.

The [flash linker script](flash.ld) uses the first 128 KiB of the secure
internal flash alias at `0x10000000` and 32 KiB of SRAM at `0x30000000`.
The vector table occupies the start of flash. The reset handler at offset
`0x400` installs VTOR, copies initialized data to SRAM, clears BSS and calls
Alloy. The tests use a substitute for LinkServer. With the Python
`unicorn` package installed, `tests/flash.py` also emulates startup through
entry to `firmware`. This does not exercise the boot ROM or peripherals.

## RAM diagnostic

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

## Large value check

[large_values.alloy](large_values.alloy) passes and returns arrays, structs
and results over 256 bytes, which the compiler moves through hidden pointers.
It checks that copies stay independent across aliasing assignments, deferred
calls, constants, errors, recursion and SoA rows. Start a fresh LinkServer
session as [described below](#load-into-ram-with-linkserver), then run

```sh
build/alloyc project --target=thumbv8m.main-none-eabi
timeout 30 arm-none-eabi-gdb -nx -batch build/alloy/thumbv8m.main-none-eabi/large_values.elf -x examples/frdm-mcxn947/large_values.gdb
```

Expect status `0x414c4c59`. A value of `0xbad01` through `0xbad06` gives the
failing step in `verify`. The script also guards the memory below the stack
and reports an overflow. Repeat with `project -g` to check unoptimized code.

## SysTick, red LED and UART demo

Build the separate [blink image](blink.alloy), which shares its
[board setup](board.alloy) with the UART receive example, and run its host model from
the repository root.

```sh
examples/frdm-mcxn947/blink.sh
build/alloyc test examples/frdm-mcxn947/model.alloy
llvm-size build/frdm-mcxn947/blink.elf
llvm-nm -u build/frdm-mcxn947/blink.elf
```

The ELF is linked for the same 32 KiB secure RAM window. The assembly
entry sets the stack, installs VTOR, clears BSS and calls Alloy. Assembly
also supplies the interrupt-enable and wait instructions. Alloy switches
to the 12 MHz internal oscillator, configures GPIO0 pin 10 and FLEXCOMM4
on P1_8/P1_9, and starts SysTick at 1 kHz. The handler increments a shared
atomic word. The foreground loop toggles the active-low red LED every
500 ms and sends a line over LPUART4. No heap, C runtime or SDK binary
is linked. Embedded foreign functions must never unwind across Alloy calls.

The model checks register values, timeouts and the tick-to-foreground
handoff. It does not emulate the actual peripherals. For an optional
cross-check of the secure register addresses, install Arm GCC and use
the NXP MCXN and CMSIS Core headers.

```sh
python3 examples/frdm-mcxn947/check_sdk.py /path/to/mcux-devices-mcx/MCXN /path/to/CMSIS/Core/Include
```

The addresses and masks are based on the MCXN947 core 0 device headers,
the SDK clock and reset drivers, and the FRDM-MCXN947 board definitions
and hello_world pin mux. On the FRDM-MCXN947 the RAM demo reached SysTick, toggled GPIO0 bit 10
and sent the startup and heartbeat messages over UART.

## UART echo through the HAL

[hal_echo.alloy](hal_echo.alloy) polls LPUART4, sends back each byte and
toggles the red LED. It uses the [HAL](../../docs/hal.md) with registers
generated from [mcxn947.svd](mcxn947.svd) instead of `board.alloy`. This
image is not part of the default project.

```sh
build/alloyc test examples/frdm-mcxn947/hal.alloy
build/alloyc project --target=thumbv8m.main-none-eabi hal.build.alloy
```

Load `build/alloy/thumbv8m.main-none-eabi/hal_echo.elf` as described
[below](#load-into-ram-with-linkserver). It should print `Alloy HAL echo`.
`alloy_status` is 1 once the devices are open, 2 while echoing and 3 after a
receive error. `0xBAD01` means that the greeting timed out, `0xBAD02` that
the clocks or the UART did not respond.

For a repeatable check, install pyserial, start a fresh LinkServer session
and close any serial terminal. The script loads the image into RAM and checks
the echoed bytes, LED pin, UART setup and error recovery. Reset the board
afterwards to start its existing boot image.

```sh
python3 examples/frdm-mcxn947/check_hal_echo.py /dev/ttyACM0
```

On the FRDM-MCXN947 the RAM image echoed 64 KiB of continuous random data at
115200 baud without loss, toggled the LED for each byte and recovered from
framing errors. Read while sending. Otherwise the buffer of the serial port
on the host fills after about 4 KiB and drops the rest of the echo.

### Core clock

`clocks_open` runs the core at 12 MHz from the internal oscillator.
`clocks_open_fast` runs it at 150 MHz from PLL0, with the steps and values of
`BOARD_BootClockPLL150M` in NXP's SDK. `clocks_hertz` returns the speed, which
`clock_start` of [clock.alloy](clock.alloy) needs.

The fast clock also does the following.

- It raises the core voltage to 1.2 V, and adjusts the flash wait states and the
  SRAM to that.
- It turns off the glitch detectors, which could take the change for an attack
  and reset the chip. NXP's startup code does the same. Do not use it where these
  detectors have to protect the device.
- It leaves the flash cache as it is. Code in flash therefore does not run 12.5
  times as fast as at 12 MHz.

The UART runs from the 12 MHz oscillator in both cases and keeps its settings.
Every wait has a limit. If one fails, `clocks_open_fast` returns `.NotResponding`
with the core at 12 MHz.

In the emulator these steps leave the same settings as NXP's compiled code. On
the board the cycle counter of the core showed 149.7 MHz, and 12.0 MHz after
`clocks_open`, measured over 10 seconds with the clock of the host. Only
`telemetry_irq.alloy` uses the fast clock. It has run from RAM but not from flash.

`mcxn947.svd` is an extract of NXP's device description under its
[BSD license](mcxn947.svd.LICENSE), made with
[extract_svd.py](extract_svd.py). `check_sdk.py` also compares the generated
addresses and masks with NXP's headers. It needs a built `alloyc`, or its
path in `--compiler`.

## Framed telemetry

[telemetry.alloy](telemetry.alloy) answers framed requests on LPUART4 and
toggles the red LED for each reply. [The protocol](../../docs/streams.md#telemetry-example)
runs the same code in a host model. This image is not part of the default
project.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi telemetry.build.alloy
```

The build makes `telemetry.elf` for RAM and `telemetry-flash.elf` for internal
flash. It does not designate an image for programming, so `--flash` refuses this
project. `alloy_status` is `0x10000` plus the number of replies, or `0xBAD02` if
the clocks or the UART did not respond.

[check_telemetry.py](check_telemetry.py) tests the RAM image on the board. It
starts LinkServer itself and loads SRAM only, so stop other debug sessions and
close any serial terminal first. It also needs pyserial. Reset the board
afterwards to start its existing boot image.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --stack telemetry.build.alloy
python3 examples/frdm-mcxn947/check_telemetry.py /dev/ttyACM0
```

On the FRDM-MCXN947 the RAM images built at O2, Os and Oz with LLVM 23 passed all
checks, both `telemetry.elf` at 12 MHz and [`telemetry-irq.elf`](#with-interrupts)
at 150 MHz.

| Check | Result |
|---|---|
| All 256 sequence numbers, and 300 random bursts of 1 to 4 requests | All answered in order |
| Damaged, oversized and truncated frames | Counted, and the next request was answered |
| 4000 requests without a pause | 2782 to 2788 answered in order, the others dropped and counted, no receive errors |
| Framing error and receiver overrun | Reported, and the next request was answered |

| Deepest stack use in bytes | O2 | Os | Oz |
|---|---|---|---|
| `telemetry.elf` | 896 of 932 | 912 of 948 | 768 of 804 |
| `telemetry-irq.elf` | 896 of 1000 | 912 of 1056 | 796 of 916 |

Some requests of the long run have to be dropped, because a reply takes 13 bytes
and a request 9. The flash images and O0 were not tested on the board.

### With interrupts

[telemetry_irq.alloy](telemetry_irq.alloy) runs the same service on
[uart_irq.alloy](uart_irq.alloy). `line_open` takes the `BoardUart` and lends it
to the handler of interrupt 39, which is vector 55. `line_close` returns it.
Only one `UartLine` exists, and it reads and writes the
[queues](../../docs/streams.md#use-interrupts).

The core runs at [150 MHz](#core-clock) in these images.

The build command above also makes `telemetry-irq.elf` for RAM and
`telemetry-irq-flash.elf` for flash. They have the same status values. The image
for RAM passed on the board, the one for flash only in the emulator. Give
`check_telemetry.py` the path of the image as its second argument.

## UART receive over DMA

[uart_rx.alloy](uart_rx.alloy) receives from LPUART4 through eDMA0 channel 0.
Starting a transfer moves the buffer away, so the program cannot read it or
start twice while the hardware is writing.

```c
transfer := uart_rx_start(buffer, 16);   // buffer is gone
while (!uart_rx_done(&transfer) && !timed_out()) { #unsafe wait_interrupt(); }
buffer = uart_rx_stop(transfer)?;        // and back, with a byte count
n := uart_rx_copy(&buffer, bytes[mut ..]);
```

`uart_rx_open` hands out the only buffer, once. `uart_rx_done` never blocks,
so timeouts stay with the caller. `uart_rx_stop` also ends an unfinished
transfer, and `uart_rx_count` and `uart_rx_faults` describe the result. If
the DMA does not stop, it returns `.Stuck` and the buffer stays lost. Both
types are opaque, so only this file can make them.

The compiler does not protect against `#unsafe` access to the storage, other
code using the same registers, or a transfer that is dropped instead of
stopped. Dropping is safe for memory but loses the buffer. Use the module
from one context, not from an interrupt handler. Only the 8-byte FIFO covers
the time between transfers, so a sender that does not pause overruns it.

[uart_echo.alloy](uart_echo.alloy) sends back each chunk and appends
`<fault>` after an error. Load `uart_echo.elf` as described
[below](#load-into-ram-with-linkserver), let it run, then close any serial
terminal and run the check.

```sh
python3 examples/frdm-mcxn947/check_echo.py /dev/ttyACM0
```

The status word holds the byte count in its low half and the UART errors
seen so far in bits 16 to 19.

### Add interrupt handlers

The blink RAM and flash images have a slot for SysTick and every external
interrupt of the MCXN947, vectors 15 to 171. Declare a handler with the table
index, which is 16 plus the IRQ number from the device header.

```c
#interrupt(17) EDMA_0_CH0_IRQHandler :: () { atomic_store(done, 1); }
```

Other slots go to `Default_Handler`, which loops forever. Linking fails for
a vector beyond the table or defined twice. Enable the line in the NVIC and
clear its peripheral flag in the handler yourself. Images using `startup.S`
and `ram.ld` reject interrupt handlers.

### Load into RAM with LinkServer

Use a board available for exclusive debugging. These commands reset the
device, replace SRAM contents and change clocks, pin functions and interrupt
state. They assume a privileged secure reset on core 0 with the other core
idle and the pins available. The image disappears on power loss. No flash
programming is needed.

Connect MCU-Link at J17 and open its serial port at 115200 baud, 8N1,
without flow control, as described in the
[NXP board setup](https://mcuxpresso.nxp.com/mcuxsdk/latest/examples/freertos_examples/freertos_hello/readme.html).
With only the intended probe connected, start the server in one terminal.

```sh
/opt/linkserver/LinkServer probes
/opt/linkserver/LinkServer gdbserver --update-mode none --core cm33_core0 --gdb-port 3333 MCXN947:FRDM-MCXN947
```

In another terminal, run the following from the repository root.

```sh
arm-none-eabi-gdb -nx -x examples/frdm-mcxn947/blink.gdb
```

Expect `Alloy ready` once and `tick` twice a second. Interrupt GDB with
Ctrl-C to inspect `alloy_status`. After the first toggle it holds the latest
toggle time in milliseconds, wrapping at 32 bits. Resume with `continue`.

| Status if stuck | Stage to inspect |
|---|---|
| 1 | Clock selection and divider |
| 2 | UART selection or initial transmission |
| 3 | Timer startup, vector table or interrupt delivery |
| 4 | UART timeout during heartbeat |

A reset starts the board's existing boot image. Reload the ELF to run
the RAM demo again.

For a repeatable check, start a fresh LinkServer session as above and run
the following commands from the repository root. The script loads SRAM,
checks the exception number and verifies the mailbox and GPIO state at
500, 1000 and 1500 ms. Check serial output separately.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi
timeout 15 arm-none-eabi-gdb -nx -batch build/alloy/thumbv8m.main-none-eabi/blink.elf -x examples/frdm-mcxn947/verify.gdb
```

### Compare stack reports with the board

[check_stack.py](check_stack.py) tests the
[stack bounds](../../docs/projects.md#stack-and-task-storage) on the device.
It starts LinkServer itself and loads SRAM only, so stop other debug sessions
first. It also needs pyserial and the `.resources.json` files from `--stack`.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --stack
python3 examples/frdm-mcxn947/check_stack.py /dev/ttyACM0 build/alloy/thumbv8m.main-none-eabi/blink.elf build/alloy/thumbv8m.main-none-eabi/uart_echo.elf
```

`running` is the deepest word written over a painted stack in normal use,
with serial input for the echo programs. For `nested` the debugger stops at
the deepest reported point, raises each interrupt there in turn and reads the
stack pointer. These are the results in bytes on the FRDM-MCXN947, built with
LLVM 23. No run exceeded its bound.

| Image | Level | Reported | Running | Nested |
|---|---|---|---|---|
| blink | O0 | 228 | 144 | 224 |
| blink | O2 | 112 | 72 | 104 |
| blink | Oz | 112 | 56 | 104 |
| uart_echo | O0 | 600 | 472 | 592 |
| uart_echo | O2 | 324 | 248 | 312 |
| uart_echo | Oz | 364 | 288 | 352 |
| hal_echo | O0 | 188 | 152 | 184 |
| hal_echo | O2 | 72 | 32 | 72 |
| hal_echo | Oz | 100 | 64 | 96 |
| diagnostic | O0 | 92 | 56 | 88 |
| diagnostic | O2 | 36 | 0 | 32 |
| diagnostic | Oz | 60 | 24 | 56 |
| large_values | O0 | 4956 | 4920 | 4952 |
| large_values | O2 | 5220 | 4780 | - |
| large_values | Oz | 4156 | 4120 | 4152 |
| [tasks](../resources/tasks.alloy) | O0 | 436 | 340 | 432 |
| [tasks](../resources/tasks.alloy) | O2 | 208 | 100 | 200 |
| [tasks](../resources/tasks.alloy) | Oz | 188 | 72 | 176 |

The bound allows 4 bytes of alignment for each exception, which the processor
only uses if needed. That is the whole difference between `Reported` and
`Nested`. The nested case is forced. In blink, hal_echo, diagnostic and
large_values, interrupts are off at the deepest point, so the script turns
them on there and real use stays lower.

large_values is recursive. Its reports use `--assume-stack=descend=1920` at
O0 and 1696 at O2 and Oz, which is four times the frame of `descend`. At O2
the deepest path goes through that function and was not forced.

### Debug Alloy source

With a fresh LinkServer session, build and run the smaller diagnostic.

```sh
build/alloyc project -g --target=thumbv8m.main-none-eabi
timeout 15 arm-none-eabi-gdb -nx -batch build/alloy/thumbv8m.main-none-eabi/diagnostic.elf -x examples/frdm-mcxn947/debug.gdb
```

This checks the local array and status pointer at line 11 of
`diagnostic.alloy` before continuing to `finished` in the startup assembly.
The final mailbox value should be `0x414c4c59`. If the diagnostic source
changes, keep the breakpoint immediately before the call to `sum`.
