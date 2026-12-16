# Async functions and tasks

An `#async` function can pause at an `await` and continue later. The compiler
turns it into a state machine in static storage. Tasks need no heap and no
stack of their own.

```alloy
#import "@std/timer.alloy";

#executor(4);
#event word_ready;

#async next_word :: () -> u32 {
    await until(word_ready, atomic_exchange(word_full, 0) == 1);
    return atomic_load(word);
}

#async receive :: () {
    mut total: u32 = 0;
    while (true) { total += await next_word(); }
}
```

See the [complete example](../examples/async.alloy), where a timer and a
device interrupt drive two tasks.

```sh
build/alloyc test examples/async.alloy
```

## Await

| Form | Effect |
| --- | --- |
| `await f(args)` | Runs another async function and returns its result |
| `await until(event, condition)` | Waits until the condition is true |
| `await yield()` | Lets the other ready tasks run first |

`await` is only valid in an async function. `await f(x)?` applies `?` to the
result. The word is not reserved elsewhere.

`until` checks the condition straight away and continues without pausing if
it holds. Otherwise it checks again after each signal of the event. Calling
an async function without `await` or `task_spawn` is an error.

Local variables, references to them, moved values, deferred calls and
destructors work as in other functions. Only values needed after a pause are
kept in the task's storage.

## Tasks

`#executor(N);` reserves storage for 1 to 32 tasks. A program has at most one,
including the modules that it [imports by name](language.md#import-by-name). If
such a module has the executor, its tasks are in the object of that module.
Only functions that the module exports can then start and run them, so export
one that polls. A module without the executor cannot export functions that
start or run tasks, which is reported when the module itself is compiled.
`alloyc test` makes a single object, so tests can use the tasks directly.

| Function | Result |
| --- | --- |
| `task_spawn(f(args))` | `Option(u32)` with the task's identifier, or `None` if all slots are in use |
| `task_poll()` | Runs each ready task once. `false` if none was ready |
| `task_ready()` | Whether a task is ready |
| `task_active(id)` | Whether the task has not finished |
| `task_cancel(id)` | Ends a task. `false` if it has finished or is running now |
| `event_signal(event)` | Wakes all tasks waiting for the event |

The program calls `task_poll` from its main loop. Ready tasks run in slot
order. A task keeps the processor until it pauses, so long work needs an
occasional `await yield()`.

A new task starts at the next poll. Its function returns nothing and takes no
references. If no slot is free, the arguments are released.

A finished task frees its slot. The next task there has another identifier, so
old ones stay invalid. Identifiers repeat after a slot has been used 2^27
times.

Cancelling runs the pending deferred calls and destructors, starting with the
innermost async function. Arguments are also released if the task never ran.
Each value is released exactly once.

## Interrupts

Only `event_signal` and `task_ready` can be used in an interrupt handler.
Store the data first, then signal the event.

```alloy
#interrupt(16) UART_IRQHandler :: () {
    atomic_store(word, read_data());
    atomic_store(word_full, 1);
    event_signal(word_ready);
}
```

No wakeup is lost. `until` registers the task before it checks the condition,
and a signal during a poll makes the task ready again. Signals are not
counted, so several before the next poll count as one. A task can also wake
without a new signal. The condition must therefore describe the actual state.

To sleep when idle, check for work with interrupts masked. `wait_interrupt` is
a board function that runs `wfi`. A pending interrupt still ends it, and the
handler runs after the section.

That only holds for interrupts that PRIMASK masks. With
[`--basepri`](critical.md#let-urgent-interrupts-through), the board function has
to change from one mask to the other for the wait, or the core may never wake up.
This version works in both cases.

```asm
wait_interrupt:
    mrs r0, primask
    mrs r1, basepri
    cpsid i
    movs r2, #0
    msr basepri, r2
    wfi
    msr basepri, r1
    msr primask, r0
    isb
    bx lr
```

```alloy
while (true) {
    if (!task_poll()) {
        critical { if (!task_ready()) { #unsafe { wait_interrupt(); } } }
    }
}
```

[std/timer.alloy](../std/timer.alloy) provides `await sleep(ticks)`. Call
`timer_advance()` from a periodic interrupt. `sleep` waits for at least the
given number of further ticks, where the first may already be partly over.

## Storage

Every slot has room for the largest spawned function, including the functions
it awaits. All of it is in `.bss`, in symbols starting with `alloy.task.`.
Each slot also takes five bytes for bookkeeping, plus two words per executor
and one per event. Calls between pauses use the normal stack. Use the
[stack and task budgets](projects.md#stack-and-task-storage) to limit both.

## Rejected programs

- `await` or `task_poll` inside a `critical` section
- Recursive async functions, as their storage would have no limit
- Async functions that return a reference or slice
- References passed to `task_spawn`
- `await` inside a `defer` or the condition of `until`
- `task_poll` in code called by a task
- `task_spawn`, `task_poll`, `task_active` and `task_cancel` in code called by
  an interrupt handler
- Async `main`, tests, interrupt handlers, trait methods and `#run` code
- RV32IM, which has no atomic operations

The call rules follow Alloy functions only. C code must not call back into
the executor from an interrupt or a task.

The executor runs on one core and one thread. A trap stops the whole program
without releasing anything. Tasks have no priorities, join handles or
results, and an async function cannot wait for several others at once.
