# Getting started

This guide takes you from installing Alloy to code for a microcontroller in
about half an hour. It assumes you know C. Every program here is checked by
the test suite, so it works as shown.

Alloy is experimental. Its checks catch many mistakes, but not all, see
[limits of checking](language.md#limits-of-checking).

## Install

You need Linux on x86-64 or ARM64, CMake 3.28, Ninja, a C++23 compiler, Python
3, `git`, `tar` and `zstd`. On Ubuntu, run
`sudo apt install build-essential cmake ninja-build python3 git zstd`.

```sh
git clone https://github.com/tim-programmer/alloy
cd alloy
cmake --preset fetch
cmake --build --preset fetch
cmake --install build-fetch --prefix ~/.local
```

The `fetch` preset downloads LLVM 23, about 1.1 GB, and installs `alloyc` with
the parts of LLVM that it needs. If your system already has LLVM 23, the
[default preset](../README.md#build-and-test) uses that instead. Make sure that
`~/.local/bin` is on your PATH, then check with `alloyc` that it starts: it
lists its commands.

For editing, see [editor support](editor.md) for VS Code and Neovim.

## Hello, world

Create a file `hello.alloy` in a folder of your own.

<!-- file: hello.alloy -->
```alloy
#foreign "C" {
    putchar :: (c: i32) -> i32;
}

main :: () {
    text := "Hello, world!\n";
    for (c in &text) {
        _ := #unsafe putchar(widen(i32, *c));
    }
}
```

```sh
alloyc build hello.alloy hello
./hello
```

- `name :: (parameters) -> result { ... }` declares a function. Without `->`,
  it returns nothing.
- Alloy has no library for printing on your computer yet, so this program
  declares `putchar` from the C library in a `#foreign "C"` block. Every call into C is marked
  `#unsafe`, because the compiler cannot check C code.
- `text := ...` declares a constant local, whose type comes from the value. A
  string has the type `[]u8`, a slice of bytes.
- `for (c in &text)` borrows each byte in turn. `c` is a reference, `&u8`, and
  `*c` reads the byte.
- Numbers never change type by themselves. `widen(i32, ...)` converts the byte
  to the `i32` that `putchar` takes.
- `_ :=` throws away the result.

## Structs, functions and tests

Tests sit next to the code that they check. Save this as `readings.alloy`.

<!-- file: readings.alloy -->
```alloy
Reading :: struct {
    channel: u8;
    celsius: i32;
}

// The average of the readings from one channel, if there are any.
average :: (readings: []Reading, channel: u8) -> Option(i32) {
    mut total: i32 = 0;
    mut count: i32 = 0;
    for (r in &readings) {
        if (r.channel == channel) {
            total += r.celsius;
            count += 1;
        }
    }
    if (count == 0) { return .None; }
    return .Some(total / count);
}

#test averages_one_channel :: () {
    readings: [3]Reading = [Reading.{1, 20}, Reading.{2, 99}, Reading.{1, 24}];
    match (average(readings[..], 1)) {
        .Some(value) => { #assert(value == 22); },
        .None => { #assert(false); },
    }
}

#test no_readings :: () {
    readings: [1]Reading = [Reading.{2, 99}];
    match (average(readings[..], 1)) {
        .Some(_) => { #assert(false); },
        .None => {},
    }
}
```

```sh
alloyc test readings.alloy
```

```text
PASS averages_one_channel
PASS no_readings
2 passed, 0 failed
```

- Bindings cannot change unless they are declared with `mut`. A type goes after
  the name, as in `total: i32`.
- `[3]Reading` is an array of three readings, and `readings[..]` is a slice of
  all of it. `Reading.{1, 20}` builds a struct with its fields in order.
- `Option(i32)` holds either `.Some(value)` or `.None`. There is no null.
  `match` has to handle every case. The compiler knows the type, so `.None`
  needs no prefix.
- Arithmetic checks for overflow and division by zero. A test that overflows
  fails, and a program stops.
- A `#test` takes no parameters. A failed `#assert` ends the test, and the
  others still run. Tests run on your computer, also for code that is meant for
  a microcontroller.

## Enums, unions and references

Save this as `thermostat.alloy` and run `alloyc test thermostat.alloy`.

<!-- file: thermostat.alloy -->
```alloy
Mode :: enum u8 { Off, Heating, Cooling }

Command :: union {
    Stop,
    Target(i32),
}

Thermostat :: struct {
    mode: Mode;
    target: i32;
}

apply :: (t: &mut Thermostat, command: Command) {
    match (command) {
        .Stop => { t.mode = .Off; },
        .Target(value) => { t.target = value; },
    }
}

update :: (t: &mut Thermostat, celsius: i32) {
    if (t.mode == .Off) { return; }
    if (celsius < t.target - 1) {
        t.mode = .Heating;
    } else if (celsius > t.target + 1) {
        t.mode = .Cooling;
    }
}

#test follows_the_target :: () {
    mut t := Thermostat.{.Heating, 20};
    apply(&mut t, .Target(25));
    update(&mut t, 30);
    #assert(t.mode == .Cooling);
    apply(&mut t, .Stop);
    update(&mut t, 10);
    #assert(t.mode == .Off);
}
```

- An `enum` names numbers, here stored in a `u8`. A `union` is a tagged union:
  each variant can carry a value, and `match` takes it out.
- `&mut Thermostat` is an exclusive reference, which lets `apply` change the
  caller's thermostat. `&Thermostat` would allow only reading. Fields are
  reached through a reference with `.`, as in `t.mode`.
- The caller writes `&mut t` too, so a change is visible at the call.

## Ownership

These rules replace the care that C asks of you:

1. Bindings and parameters are immutable unless they are declared `mut`.
2. Numbers, `bool`, raw pointers and `&T` references are copied. Structs, arrays
   and `&mut T` references are moved: once passed or assigned by value, the old
   name cannot be used.
3. While a `&mut` reference to a value is in use, nothing else may touch the
   value. While a `&` reference is in use, nothing may change it.
4. A reference cannot outlive what it points to.
5. Calls into C, raw pointer dereferences and hardware access need `#unsafe`.

Here is what breaking them looks like, and how to fix it.

<!-- error: use of moved value -->
```alloy
Reading :: struct { channel: u8; celsius: i32; }
celsius :: (r: Reading) -> i32 { return r.celsius; }
twice :: () -> i32 {
    r := Reading.{1, 20};
    a := celsius(r);
    return a + celsius(r);
}
```

```text
error: use of moved value
    return a + celsius(r);
                       ^
```

The first call took the struct. Pass a reference instead, with
`celsius :: (r: &Reading)` and `celsius(&r)`, which any number of calls can
share.

<!-- error: cannot modify an immutable location -->
```alloy
next :: () -> i32 {
    count := 0;
    count += 1;
    return count;
}
```

The fix is `mut count := 0;`.

<!-- error: access conflicts with an active borrow -->
```alloy
first_byte :: () -> u8 {
    mut data: [4]u8 = [1, 2, 3, 4];
    first := &mut data[0];
    copy := data[0];
    *first = 9;
    return copy;
}
```

`first` is still used after `data[0]` is read. Read the value before borrowing
it, or finish with the reference first. Different elements or fields, such as
`data[1]` here, can be used freely.

<!-- error: reference return needs a reference input, immutable module data or memory from a raw pointer -->
```alloy
dangling :: () -> &u32 {
    x: u32 = 1;
    return &x;
}
```

`x` ends with the function. A function can return a reference only into
something that a reference parameter points to, into immutable module data, or
a slice of memory from C.
Return the value instead.

<!-- error: expected u32, found u8 -->
```alloy
word :: (a: u8) -> u32 { return a; }
```

Write `return widen(u32, a);`. `narrow` goes the other way, and stops the
program if the value does not fit.

More about these rules: [moves](language.md#move-rules),
[borrows](language.md#borrow-checking-subset) and
[cleanup with `defer` and `Drop`](language.md#scope-cleanup).

## Use C code

`#c_import` reads the prototypes in a C header, so you need not repeat them.
Create `scale.h`, `scale.c` and `app.alloy`.

<!-- file: scale.h -->
```c
#include <stdint.h>
int32_t scale(int32_t value);
```

<!-- file: scale.c -->
```c
#include "scale.h"
int32_t scale(int32_t value) { return value * 10; }
```

<!-- file: app.alloy -->
```alloy
#c_import "scale.h";

main :: () -> i32 {
    // The exit status is 30.
    return #unsafe scale(3);
}
```

```sh
alloyc build app.alloy app scale.c
./app; echo $?
```

C files given after the output name are compiled and linked with the program.
C can also call Alloy functions back: by name if they are marked
[`#export`](language.md#names-and-control-flow), or through
[function pointers](language.md#function-pointers). Structs in the header come
in too, with their C layout, and Alloy can define a function that the header
declares. See [imports](language.md#imports) for the C types that Alloy
understands.

## Code for a microcontroller

Alloy reads and writes hardware registers with `reg_load` and `reg_store`.
Save this as `led.alloy`.

<!-- file: led.alloy -->
```alloy
// The address and bit of an LED. Look them up in the manual of your chip.
#register(rw, 0x40096000) LED_OUTPUT: u32;
LED: u32 : 1 << 10;

#export led_on :: () {
    #unsafe reg_store(LED_OUTPUT, reg_load(LED_OUTPUT) | LED);
}

#test turns_the_led_on :: () {
    led_on();
    #assert(((#unsafe reg_load(LED_OUTPUT)) & LED) != 0);
}
```

```sh
alloyc test led.alloy
alloyc object --target=thumbv8m.main-none-eabi led.alloy led.o
```

On your computer, tests give each register address a word of memory that starts
at zero, so hardware code can be tested without the hardware. The second
command compiles for a Cortex-M33, and `#export` makes `led_on` a symbol that
your C code or startup can call. Other functions stay private to the object.
The targets are `thumbv6m-none-eabi` (Cortex-M0 and M0+), `thumbv7m-none-eabi`
(Cortex-M3), `thumbv7em-none-eabi` (Cortex-M4 and M7),
`thumbv8m.base-none-eabi` (Cortex-M23), `thumbv8m.main-none-eabi` (Cortex-M33)
and `riscv32-unknown-elf` (RV32IM). Link the object into firmware of your own,
or let Alloy build the whole image:

- A [project](projects.md) is a `build.alloy` file that builds firmware from
  Alloy, C and assembly, with a startup file and a linker script, and caches
  the results.
- [The FRDM-MCXN947 examples](../examples/frdm-mcxn947/README.md) blink an
  LED and run a serial port on a real board. With a board connected,
  `alloyc test --board=frdm-mcxn947` runs tests on it.
- [The FreeRTOS example](../examples/freertos/README.md) runs Alloy tasks on
  FreeRTOS.

## The standard library

Import the modules of the standard library with `@std/`, as in
`#import "@std/vector.alloy";`. It has a vector, a queue and a hash
table with fixed capacities, CRC-32, byte and bit helpers and traits for portable drivers. Only
[boxes, lists and maps](heap.md) need a heap. See the
[list of modules](language.md#embedded-standard-library). Other files are
imported by a path relative to the importing file, as in
`#import "sensor.alloy";`. To share names between objects that are linked
together, [import by name](language.md#import-by-name), as in `#import sensor;`.

## Tools

| Command | What it does |
|---|---|
| `alloyc fmt file.alloy` | Formats the file in place |
| `alloyc lint file.alloy` | Warns of likely mistakes |
| `alloyc check file.alloy` | Checks without building |
| `alloyc doc --output=docs src` | Writes HTML documentation from `///` comments |
| `alloyc size`, `alloyc stack` | Reports the memory and worst-case stack of firmware |

See [tools](tools.md) for all of them.

## Where to go next

| Topic | Read |
|---|---|
| Every rule of the language | [Language reference](language.md) |
| Building firmware, C files, caching and tests on a board | [Projects](projects.md) |
| Interrupts, shared state and critical sections | [Critical sections](critical.md) |
| Tasks that wait without an operating system | [Async](async.md) |
| Vectors, queues and tables without a heap | [Collections](collections.md) |
| Trees, lists, text and maps that grow | [Heap](heap.md) |
| Serial ports and message frames | [Streams](streams.md) |
| Drivers that work on more than one chip | [Hardware abstraction](hal.md) |
| Registers from a CMSIS-SVD file | [SVD](svd.md) |
| Code that runs at compile time | [Generators](generators.md) |
| Packages | [Packages](packages.md) |
| Formatter, linter, documentation and size reports | [Tools](tools.md) |
| Editor support and the language server | [Editors](editor.md) |
| Working on the compiler | [Testing](testing.md) |

The [examples](../examples) cover each feature in a short program.
