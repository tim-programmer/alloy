"""Cross-check the board registers against a local NXP MCUX SDK and CMSIS checkout."""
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
registers |= {
    "DMA_REQUESTS": "DMA0->MP_HRS",
    "DMA_CSR": "DMA0->CH[0].CH_CSR",
    "DMA_ERROR": "DMA0->CH[0].CH_ES",
    "DMA_INTERRUPT": "DMA0->CH[0].CH_INT",
    "DMA_SOURCE": "DMA0->CH[0].CH_MUX",
    "TCD_SADDR": "DMA0->CH[0].TCD_SADDR",
    "TCD_SOFF_ATTR": "DMA0->CH[0].TCD_SOFF",
    "TCD_NBYTES": "DMA0->CH[0].TCD_NBYTES_MLOFFNO",
    "TCD_SLAST": "DMA0->CH[0].TCD_SLAST_SDA",
    "TCD_DADDR": "DMA0->CH[0].TCD_DADDR",
    "TCD_DOFF_CITER": "DMA0->CH[0].TCD_DOFF",
    "TCD_DLAST": "DMA0->CH[0].TCD_DLAST_SGA",
    "TCD_CSR_BITER": "DMA0->CH[0].TCD_CSR",
    "DMA_ROUTE_SET2": "INPUTMUX0->DMA0_REQ_ENABLE2_SET",
    "IRQ_ENABLE0": "NVIC->ISER[0]",
    "UART_STATUS_CLEAR": "LPUART4->STAT",
    "UART_FIFO": "LPUART4->FIFO",
    "UART_WATER": "LPUART4->WATER",
}
# Written as one word together with the 16-bit field that follows.
pairs = {"TCD_SOFF_ATTR": "TCD_ATTR", "TCD_DOFF_CITER": "TCD_CITER_ELINKNO",
         "TCD_CSR_BITER": "TCD_BITER_ELINKNO"}
here = Path(__file__).parent
source = "".join((here / name).read_text().split("#test")[0]
                 for name in ["board.alloy", "uart_rx.alloy"])
source = source.split("// Host tests live here")[0]
addresses = {name: addr for addr, name in re.findall(
    r"^#register\(\w+, (0x[0-9a-fA-F]+)\) (\w+): u32;", source, re.M)}
if addresses.keys() != registers.keys():
    parser.error("register list differs from the Alloy sources")
checks = ['#include "fsl_device_registers.h"',
          '_Static_assert(NUMBER_OF_INT_VECTORS == 172, "vectors");',
          '_Static_assert(FSL_FEATURE_PORT_PCR_MUX_GPIO == 0, "GPIO mux");',
          '_Static_assert(EDMA_0_CH0_IRQn == 1, "DMA interrupt");',
          '_Static_assert(kDma0RequestMuxLpFlexcomm4Rx == 77, "DMA request");',
          '_Static_assert((uintptr_t)&LPUART4->DATA == 0x500B401C, "DMA source");',
          '_Static_assert(LPUART_BAUD_RDMAE_MASK == 0x200000, "RDMAE");',
          '_Static_assert(LPUART_STAT_TC_MASK == 0x400000, "TC");',
          '_Static_assert((LPUART_STAT_OR_MASK | LPUART_STAT_NF_MASK | LPUART_STAT_FE_MASK'
          ' | LPUART_STAT_PF_MASK) == 0xF0000, "faults");',
          '_Static_assert((LPUART_FIFO_RXFE_MASK | LPUART_FIFO_RXFLUSH_MASK) == 0x4008, "FIFO");',
          '_Static_assert((DMA_TCD_CSR_INTMAJOR_MASK | DMA_TCD_CSR_DREQ_MASK) == 0xA, "TCD");']
for name, reg in registers.items():
    checks.append(f'_Static_assert((uintptr_t)&({reg}) == {addresses[name]}u, "{name}");')
    width = 2 if name in pairs else 4
    checks.append(f'_Static_assert(sizeof({reg}) == {width}, "{name} width");')
    if name in pairs:
        high = "DMA0->CH[0]." + pairs[name]
        checks.append(f'_Static_assert((uintptr_t)&({high}) == {addresses[name]}u + 2, "{name} high");')
subprocess.run(["arm-none-eabi-gcc", "-mcpu=cortex-m33", "-mthumb", "-mcmse",
                "-DCPU_MCXN947VDF_cm33_core0", "-I", args.mcxn / "MCXN947",
                "-I", args.mcxn / "periph", "-I", args.cmsis,
                "-std=c11", "-fsyntax-only", "-x", "c", "-"],
               check=True, text=True, input="\n".join(checks))
print(f"Verified {len(registers)} register addresses and widths, vector count and GPIO mux")
