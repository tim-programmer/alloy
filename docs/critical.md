# Critical sections and protected state

Use `#protected` for data that interrupt handlers and the main program both
change, and `critical` to access it. Each section turns interrupts off and
restores the previous setting when it ends.

```alloy
Stats :: struct { samples: u32; sum: u32; }
#protected stats: Stats = Stats.{0, 0};

#interrupt(16) ADC_IRQHandler :: () {
    value := read_adc();
    critical { record(&mut stats, value); }
}

take_stats :: () -> Stats {
    critical {
        result := Stats.{stats.samples, stats.sum};
        stats = Stats.{0, 0};
        return result;
    }
}
```

See the [complete example](../examples/critical.alloy). For a single word,
the [atomic operations](language.md#cortex-m-interrupts-and-shared-words) on
`#shared` words are still available and do not delay interrupts.

## Protected state

`#protected name: type = value;` declares a module variable. The value must be
a literal, constant, enum member, `#run` result, or a struct, union variant or
array of these. The type cannot contain references or slices.

Inside a section, the name works like a local `mut` variable. Functions can
take `&mut Stats` as usual. The compiler rejects the following.

- Access outside a `critical` block, including in a function called from one.
  Such a function needs its own section or a reference parameter.
- References that outlive the section, whether returned, stored or used later
- Moving the value out. Copy its fields or assign a new value instead.
- Access that conflicts with a live borrow, also through nested sections
- Calls that can reach borrowed state. This follows the called functions,
  every implementation of a trait object method, every function that a
  [function pointer](language.md#function-pointers) of that type can hold, and
  destructors of values that a function holds or assigns to. A `defer` call is
  checked where its block ends.

```alloy
critical {
    entry := &mut stats;
    log_stats();              // error if log_stats uses stats
    entry.samples += 1;
}
```

### Share a queue

[Collections](collections.md) work as protected state. `#run` builds the empty
one while compiling.

```alloy
#insert ring_new(u8, 64) as empty_line;
#protected line: Ring(u8, 64) = #run empty_line();

#interrupt(16) UART_IRQHandler :: () {
    byte := read_uart();
    critical { ring_enqueue(&mut line, byte); }
}
next_byte :: () -> Option(u8) {
    critical { return ring_dequeue(&mut line); }
}
```

The elements may need `Drop`, if there are none at the start. Take an element out
in a short section and work with it afterwards. `ring_clear` and assignments run
the destructors inside the section. State that still exists when the program
stops is never destroyed. See
[shared_queue.alloy](../examples/shared_queue.alloy).

There is no guard object, so a section cannot be left open, ended early or
passed around.

## Leaving a section

The previous mask is restored on normal completion, `return` and `?`.
Sections nest, and one entered with interrupts already off leaves them off.
The result of a `return` is evaluated inside the section. Deferred calls and
destructors registered inside it also run before the mask is restored.

A trap does not restore the mask. A failed overflow or bounds check stops
the program with interrupts off.

## What is masked

On Cortex-M, a section saves PRIMASK, executes `cpsid i`, and later writes the
saved value back. The compiler keeps memory, register and volatile accesses
inside. This delays every exception with configurable priority, including
SysTick and all external interrupts.

It does not cover

- NMI, HardFault and reset. Their handlers must not use protected state.
- Other cores, DMA and peripherals
- Secure interrupts, when used from non-secure code
- Code running unprivileged, where the processor ignores `cpsid`
- `SVC` inside a section, which escalates to a HardFault
- C or assembly code that enables interrupts itself, or that calls back
  into Alloy while protected state is borrowed

A pending interrupt may run a few instructions after the section ends. Keep
sections short, as their length adds to the latency of every interrupt.

`interrupts_masked()` reads the current state. RV32IM is not supported.

A section in an interrupt handler also delays more urgent handlers, which could
otherwise interrupt it. The next part shows how to let them through.

## Let urgent interrupts through

`--basepri=N` limits what a section delays to interrupts with a priority value
of N or above. Lower values are more urgent on Cortex-M, so those below N still
run at once, also while another handler is in a section.

```sh
build/alloyc project --target=thumbv8m.main-none-eabi --basepri=0x40
```

N is the value as it is in the priority registers, from 1 to 255. Most chips
only implement the upper bits: with three of them, the levels are 0x20, 0x40 and
so on up to 0xE0. Use the same N for the whole image. The option needs a core with
BASEPRI, which the Cortex-M0+ and M23 lack.

**Set the priority of every handler that uses `critical`.** After a reset all
interrupts have priority 0, the most urgent one, which no section delays. A
handler that can reach a section therefore compares its priority with N at its
start, and traps if it is too urgent.

Mark the handlers that are meant to be more urgent.

```alloy
#interrupt(20, urgent) PWM_IRQHandler :: () { atomic_add(edges, 1); }
```

The compiler then rejects `critical`, and so all protected state, in the handler
and the functions it calls. It can use atomic operations on `#shared` words and
`event_signal`. The mark does not set a priority, and changes nothing without
`--basepri`.

- A section writes `BASEPRI_MAX`, which cannot lower the mask. A nested section,
  or one in C code with a stricter mask, keeps the mask as it was.
- `interrupts_masked()` is true if everything that a section delays is masked.
- The compiler cannot look into C code. A handler that calls a C function checks
  its priority if any exported function, or one whose address is taken, can reach
  a section, as C may call it. With `urgent`, you vouch for the C code that the
  handler calls. Handlers written in C have no check, and need a priority of N or
  above if they call Alloy code with sections.
- Calls through function pointers and trait objects count as calls of every
  function they could reach by type, so an `urgent` handler can be rejected for a
  function that it never calls. Call the right one directly there.
- `wfi` does not wake up for an interrupt that BASEPRI holds back. See
  [how to sleep](async.md#interrupts).
- `basepri()` gives N to [generators](generators.md), or 0.

## Use an RTOS

On one core, `critical` also keeps other FreeRTOS tasks out, as the kernel
switches tasks in an interrupt. A switch that becomes due waits for the end of
the section. Tasks and handlers can share `#protected` state this way, with the
same `critical` in both. It does not exclude a second core.

| Data | Use |
| --- | --- |
| Counters, small structs and queues of tasks and handlers | `#protected` and `critical` |
| A single word | `#shared` and atomic operations |
| Data that one task sends to another | A queue of the kernel |
| A device, or other long work | One task that owns it, or a mutex of the kernel |

The critical sections of FreeRTOS only delay interrupts up to the priority in
`configMAX_SYSCALL_INTERRUPT_PRIORITY` on cores with BASEPRI. Build with the same
value in [`--basepri`](#let-urgent-interrupts-through), which does the same for
`critical`. On a Cortex-M0+ or M23 both use PRIMASK, so no option is needed.

```alloy
#c_import "FreeRTOSConfig.h";
#run {
    // There is no BASEPRI on the host, where lint and tests can run.
    if (target() != "host") { #assert(basepri() == c_macro("configMAX_SYSCALL_INTERRUPT_PRIORITY")); }
}
```

**Do not call the kernel inside a section.** `taskEXIT_CRITICAL` lets all
interrupts through again, also if the section began before
`taskENTER_CRITICAL`. The rest of the section is then open to tasks and
handlers, and the compiler cannot see it. A `critical` inside a section of the
kernel is fine.

A section of the kernel needs a wrapper, as its functions are macros.

```c
void rtos_enter(void) { taskENTER_CRITICAL(); }
void rtos_exit(void) { taskEXIT_CRITICAL(); }
```

```alloy
leave :: () { #unsafe rtos_exit(); }
update :: () {
    #unsafe rtos_enter();
    defer leave();
    // ...
}
```

These two are for tasks. Handlers need `taskENTER_CRITICAL_FROM_ISR` and
`taskEXIT_CRITICAL_FROM_ISR`, which return and take the previous mask. The
compiler does not know about these sections, so `#protected` state still needs
`critical` inside them. Locks for long work, queues and delays come from the
kernel in the same way. See the [FreeRTOS example](../examples/freertos/README.md).

## Threads on Linux and Windows

**`critical` is not a lock between threads.** A host program has no interrupts
to turn off, so a section only sets a variable for the simulation below, and the
optimizer removes even that. Two threads can be in a section at once.

Call the functions of the system for threads and locks, such as `pthread_create`
on Linux and `CreateThread` on Windows. A small header of your own, with a C file
for each system, keeps the Alloy code the same on both.

```c
// threads.h
#include <stdbool.h>
typedef void (*thread_fn)(void *argument);
bool thread_start(thread_fn run, void *argument);
void lock(void);
void unlock(void);
```

```alloy
#c_import "threads.h";
#protected total: u32 = 0;

release :: () { #unsafe unlock(); }
add :: (value: u32) {
    #unsafe lock();
    defer release();
    critical { total += value; }    // satisfies the checks, the lock excludes
}
```

Every access needs the lock, which the compiler cannot check. For a single word,
the atomic operations on `#shared` words also work between threads.

## Test interleavings on the host

Host tests simulate the mask. Inside `#test` functions,
`simulate_interrupt(Handler, n)` makes a handler pending after `n` preemption
points. It then runs at the first point with interrupts enabled. There is a
point on both sides of each mask change, and one before every atomic and
register operation. Other code cannot observe an interrupt, unless it uses
`#unsafe` to share memory.

Repeat a test with a growing delay to cover every possible moment.

```alloy
mut delay: u32 = 0;
mut pending := false;
while (!pending) {
    simulate_interrupt(ADC_IRQHandler, delay);
    code_under_test();
    pending = simulate_pending(ADC_IRQHandler);   // true once it came too late
    delay += 1;
}
```

`simulate_mask(true)` acts like a caller that has already turned interrupts
off. Handlers have the same simulated priority, so they run one at a time in
vector order. `urgent` ones have a higher one: they also run inside sections and
during other handlers, but not after `simulate_mask(true)`. Scheduling a handler again replaces its earlier request.
The model does not include timing. Host programs outside
`#test` only track the mask.
