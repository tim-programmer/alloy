# Alloy tasks on FreeRTOS

Two tasks on a FRDM-MCXN947. One sends a number through a queue every 100 ms.
The other one waits for it, toggles the red LED and prints it on the serial
port, with the time that the tick interrupt counts.

| File | Content |
|---|---|
| [main.alloy](main.alloy) | The display task and the entry point |
| [measure.alloy](measure.alloy) | The sending task and the tick interrupt |
| [test.alloy](test.alloy) | Tests that run on the board |
| [rtos.c](rtos.c), [rtos.h](rtos.h) | Memory for tasks and the queue, and wrappers of FreeRTOS macros |
| [runtime.c](runtime.c), [include](include) | `memcpy`, `memset` and the settings of the kernel |

## Build and test

The kernel is not part of this repository. The example was tested with version
11.3.3. Run these from the repository root.

```sh
git clone --depth 1 --branch V11.3.3 https://github.com/FreeRTOS/FreeRTOS-Kernel.git examples/freertos/kernel
build/alloyc project --target=thumbv8m.main-none-eabi --basepri=0x20 --size examples/freertos/build.alloy
examples/freertos/test.sh
```

The tests need the board and LinkServer, see
[tests on a board](../../docs/projects.md#tests-on-a-board). They check that the
numbers arrive in order, and that delays take the right time according to the
cycle counter of the core. Two more tests share `#protected` state between tasks
and the tick: no update is lost, and neither a task nor a handler runs during a
section, except for an `urgent` one. Nothing is written to flash.

To run the firmware itself, load
`examples/freertos/build/alloy/thumbv8m.main-none-eabi-basepri32/freertos.elf` into RAM
[with LinkServer and GDB](../frdm-mcxn947/README.md#load-into-ram-with-linkserver).
It prints `Alloy on FreeRTOS` and then counts. The image takes about 9 KiB. It
runs in RAM and needs 18 KiB there in all, with room for four task stacks of 2 KiB.

## How the parts fit together

- `rtos_task(&measure_task, 1)` passes an Alloy function to C, which hands it
  to the kernel. See [function pointers](../../docs/language.md#function-pointers).
- Much of the FreeRTOS API consists of macros that act as functions, which
  `#c_import` does not read. They need wrappers, so a little C remains.
- The kernel needs three handlers. The startup code puts `SVC_Handler` and
  `PendSV_Handler` into the vector table if C defines them. The tick is an
  `#interrupt(15)` function that calls the kernel.
- A task never returns, and handles such as `BoardUart` belong to the task that
  opened them.
- The tick and both tasks use the `#protected` state in
  [measure.alloy](measure.alloy). Its [`critical` sections](../../docs/critical.md#use-an-rtos)
  keep other tasks out as well. `--basepri=0x20` makes them delay the same
  interrupts as those of the kernel. The build stops if the value is not that of
  `configMAX_SYSCALL_INTERRUPT_PRIORITY`.
- All memory is static. The kernel sets a stack limit for each task, so an
  overflow ends in the fault handler, and a test reports `stack overflow`.
  `alloyc stack` lists the needs of each task function.
- Interrupts that call the kernel need a priority value of 0x20 or above, and
  the `FromISR` functions of FreeRTOS.
