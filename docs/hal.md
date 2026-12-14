# Hardware abstraction

[std/hal.alloy](../std/hal.alloy) defines two traits for device drivers,
`OutputPin` and `SerialPort`. Code written against them runs unchanged on the
host and on a microcontroller. Calls resolve at compile time.

```alloy
#generic(S: SerialPort, P: OutputPin)
echo_step :: (echo: &mut Echo, port: &mut S, pin: &mut P) -> bool { ... }
```

| File | Content |
|---|---|
| [std/hal.alloy](../std/hal.alloy) | Traits, and `serial_write` for any port |
| [hal/echo.alloy](../examples/hal/echo.alloy) | Portable logic |
| [hal/sim.alloy](../examples/hal/sim.alloy) | Host devices with scripted input, and tests |
| [frdm-mcxn947/hal.alloy](../examples/frdm-mcxn947/hal.alloy) | Red LED and LPUART4 on the board |
| [frdm-mcxn947/hal_echo.alloy](../examples/frdm-mcxn947/hal_echo.alloy) | Board firmware |
| [frdm-mcxn947/telemetry.alloy](../examples/frdm-mcxn947/telemetry.alloy) | Board firmware that answers [framed requests](streams.md#telemetry-example) |
| [hal/compare](../examples/hal/compare) | Generated code compared with direct register access |

[Adapters](streams.md#implement-a-device) turn every `SerialPort` into a byte
stream that tells receive faults from missing data.

Run the host tests, and build the board image with its own
[project file](../hal.build.alloy). The default project does not include it.

```sh
build/alloyc test examples/hal/sim.alloy
build/alloyc test examples/frdm-mcxn947/hal.alloy
build/alloyc project --target=thumbv8m.main-none-eabi hal.build.alloy
python3 examples/hal/compare/compare.py build/alloyc
```

## Own a device

`clocks_open`, `led_open` and `uart_open` each return a handle once. Having
the handle is the right to use the device.

```alloy
clocks := clocks_open()?;        // 12 MHz, or clocks_open_fast for 150
mut led := led_open(&clocks)?;   // a second call returns .Err(.InUse)
led_toggle(&mut led);
led_close(led);                  // led is gone, led_open works again
```

The compiler rejects the following for any correct module of this kind.

- Using a handle after closing or moving it
- Making a handle without opening the device, as the types are opaque
- Opening a device without proof that the clocks run
- Operating through a shared reference, or through two mutable ones
- Passing a pin where a serial port is required
- Reading a write-only register, writing a read-only one, or a wrong width

A handle that goes out of scope without being closed stays claimed, and its
device keeps running. The claims are atomic and work from any context on one
core. They do not cover the second core.

## Where unsafe code remains

Only [hal.alloy](../examples/frdm-mcxn947/hal.alloy) contains unsafe code for
the devices. It relies on these conditions.

- `clocks_configure`, `clocks_configure_fast`, `led_configure` and
  `uart_configure` change clocks, the core voltage, resets and pins without asking for a handle. They are `#unsafe` functions
  for use by the open functions only. All need core 0 in secure privileged
  mode.
- `led_configure` updates the shared direction register of GPIO0 in two
  steps. No interrupt handler may change it at that moment.
- `uart_take_fault` writes the flags back to `STAT`, which would also reset
  the settings in that register. This driver leaves them all at zero. The
  [SVD generator](svd.md#writes-with-side-effects) refuses to assume that, so
  the write-only name is declared by hand with `register_decl`.

Any other `#unsafe` code in the program can reach the same registers, because
generated register names are visible to every importing module. Do not import
`board.alloy` as well. Its functions use the same devices without handles.

## Measured cost

[compare.py](../examples/hal/compare/compare.py) compiles each operation
through the traits and as plain register accesses, with the same Cortex-M33
options. Code size in bytes as HAL/direct with LLVM 23:

| Operation | `-O2` | `-Os` | `-Oz` | Volatile accesses |
|---|---|---|---|---|
| Set, clear and toggle the pin | 20/20 | 20/20 | 20/16 | 3 writes |
| Receive a byte | 24/24 | 24/24 | 20/20 | 1 or 2 reads |
| Take faults | 26/26 | 26/26 | 20/20 | 1 read, up to 1 write |
| `serial_write` | 96/96 | 66/66 | 50/44 | 1 read per poll, 1 write per byte |
| `echo_step` | 66/70 | 66/66 | 60/56 | up to 3 reads and 2 writes |

All accesses are 32 bits wide, with the same addresses and order on both
sides. At `-O2` the first four operations have identical instructions, and
none of the five contains a call. At `-Oz` LLVM keeps the function
that forwards to a generic one, or moves shared instructions into a helper, which adds
a jump. At `-O0` nothing is inlined and every operation is a real call.

There is no heap, no vtable and no indirect call. The device handles are empty,
but a reference to one still occupies an argument register in functions that are
not inlined.

Opening devices does cost something. The complete echo firmware has 837 bytes
of code at `-Oz` and 477 without the HAL. The difference is the three atomic
claims, which also use 12 bytes of RAM, the reports of failures, and waiting
functions shared with the fast clock. This code runs once. At `-O2` the HAL has
845 bytes and the direct version 1,127, because LLVM unrolls the waiting loops
of the direct one.

## Add a device

1. Select its registers with [svd_registers](svd.md) and compare the
   addresses with a second source. For this board,
   [check_sdk.py](../examples/frdm-mcxn947/check_sdk.py) compares them and all
   field constants used with NXP's headers.
2. Declare an empty `#opaque` struct and a `#shared` claim word.
3. Put configuration into an `#unsafe` function and call it from an open
   function that takes the claim first.
4. Write each operation as a function that borrows the handle, then list them
   in an `#impl`.

The host model of `#register` holds plain words without side effects. It can
check which values a driver writes, but not how the peripheral reacts.
