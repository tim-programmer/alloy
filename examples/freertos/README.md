# Alloy tasks on FreeRTOS

Two tasks on a FRDM-MCXN947. One sends a number through a queue every 100 ms.
The other one waits for it, toggles the red LED and prints it on the serial
port.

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
build/alloyc project --target=thumbv8m.main-none-eabi --size examples/freertos/build.alloy
examples/freertos/test.sh
```

The tests need the board and LinkServer, see
[tests on a board](../../docs/projects.md#tests-on-a-board). They check that the
numbers arrive in order, and that delays take the right time according to the
cycle counter of the core. Nothing is written to flash.

To run the firmware itself, load
`examples/freertos/build/alloy/thumbv8m.main-none-eabi/freertos.elf` into RAM
[with LinkServer and GDB](../frdm-mcxn947/README.md#load-into-ram-with-linkserver).
It prints `Alloy on FreeRTOS` and then counts. The image takes about 7 KiB, and
12 KiB of RAM with two task stacks of 2 KiB.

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
- Alloy checks `#shared` and `#protected` data as usual, but knows nothing about
  task switches. Exchange data through queues, atomic operations or short
  [`critical` sections](../../docs/critical.md#use-an-rtos), which also keep other
  tasks out.
- All memory is static. The kernel sets a stack limit for each task, so an
  overflow ends in the fault handler, and a test reports `stack overflow`.
  `alloyc stack` lists the needs of each task function.
- Interrupts that call the kernel need a priority value of 0x20 or above, and
  the `FromISR` functions of FreeRTOS.
