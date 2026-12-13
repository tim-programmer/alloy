"""Cross-check blink.alloy against a local NXP MCUX SDK and CMSIS checkout."""
from pathlib import Path
import argparse
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("mcxn", type=Path, help="MCXN directory containing MCXN947 and periph")
parser.add_argument("cmsis", type=Path, help="CMSIS Core/Include directory")
args = parser.parse_args()

registers = {
    "CLOCK_SET0": "SYSCON0->AHBCLKCTRLSET[0]",
    "CLOCK_SET1": "SYSCON0->AHBCLKCTRLSET[1]",
    "CLOCK_SET2": "SYSCON0->AHBCLKCTRLSET[2]",
    "RESET_CLEAR0": "SYSCON0->PRESETCTRLCLR[0]",
    "RESET_CLEAR1": "SYSCON0->PRESETCTRLCLR[1]",
    "CLOCK_SELECT": "SCG0->RCCR",
    "CLOCK_STATUS": "SCG0->CSR",
    "AHB_DIV": "SYSCON0->AHBCLKDIV",
    "FC4_CLOCK": "SYSCON0->FCCLKSEL[4]",
    "FC4_DIV": "SYSCON0->FLEXCOMMCLKDIV[4]",
    "PORT0_10": "PORT0->PCR[10]",
    "PORT1_8": "PORT1->PCR[8]",
    "PORT1_9": "PORT1->PCR[9]",
    "GPIO_SET": "GPIO0->PSOR",
    "GPIO_TOGGLE": "GPIO0->PTOR",
    "GPIO_DIRECTION": "GPIO0->PDDR",
    "FC4_MODE": "LP_FLEXCOMM4->PSELID",
    "UART_BAUD": "LPUART4->BAUD",
    "UART_STATUS": "LPUART4->STAT",
    "UART_CONTROL": "LPUART4->CTRL",
    "UART_DATA": "LPUART4->DATA",
    "TICK_CONTROL": "SysTick->CTRL",
    "TICK_LOAD": "SysTick->LOAD",
    "TICK_VALUE": "SysTick->VAL",
}
source = Path(__file__).with_name("blink.alloy").read_text()
addresses = {name: addr for addr, name in re.findall(
    r"^#register\(\w+, (0x[0-9a-fA-F]+)\) (\w+): u32;", source, re.M)}
if addresses.keys() != registers.keys():
    parser.error("register list differs from blink.alloy")
checks = ['#include "fsl_device_registers.h"',
          '_Static_assert(NUMBER_OF_INT_VECTORS == 172, "vectors");',
          '_Static_assert(FSL_FEATURE_PORT_PCR_MUX_GPIO == 0, "GPIO mux");']
for name, reg in registers.items():
    checks.append(f'_Static_assert((uintptr_t)&({reg}) == {addresses[name]}u, "{name}");')
    checks.append(f'_Static_assert(sizeof({reg}) == 4, "{name} width");')
subprocess.run(["arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
                "-DCPU_MCXN947VDF_cm33_core0", "-I", args.mcxn / "MCXN947",
                "-I", args.mcxn / "periph", "-I", args.cmsis,
                "-std=c11", "-fsyntax-only", "-x", "c", "-"],
               check=True, text=True, input="\n".join(checks))
print(f"Verified {len(registers)} register addresses and widths, vector count and GPIO mux")
