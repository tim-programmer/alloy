"""Reproduce mcxn947.svd from NXP's CMSIS-SVD file for MCXN947 core 0.

Download MCXN947/MCXN947_cm33_core0.xml from
https://github.com/nxp-mcuxpresso/mcux-soc-svd and pass its path. The result
keeps only the registers used by the HAL example and drops enumerated values
and interrupts. Register and field data is copied unchanged.
"""
from pathlib import Path
import argparse
import hashlib
import sys
import xml.etree.ElementTree as ET

REVISION = "07e9a66cb56a1057d384731104be07f95aa984ab"
KEEP = {
    "SYSCON0": ["PRESETCTRLCLR[%s]", "AHBCLKCTRLSET[%s]", "FCCLKSEL[%s]", "AHBCLKDIV",
                "FLEXCOMMCLKDIV[%s]"],
    "SCG0": ["CSR", "RCCR", "TRIM_LOCK", "FIRCCSR", "FIRCCFG", "LDOCSR", "APLLCSR", "APLLCTRL", "APLLNDIV",
             "APLLMDIV", "APLLPDIV", "APLLLOCK_CNFG", "APLLSSCG0", "APLLSSCG1"],
    "SPC0": ["SC", "SRAMCTL", "ACTIVE_CFG"],
    "FMU0": ["FCTRL"],
    "PORT0": ["PCR10"],
    "PORT1": ["PCR8", "PCR9"],
    "GPIO0": ["PDOR", "PSOR", "PCOR", "PTOR", "PDIR", "PDDR"],
    "LP_FLEXCOMM0": ["PSELID"],
    "LP_FLEXCOMM4": [],
    "LPUART0": ["BAUD", "STAT", "CTRL", "DATA"],
    "LPUART4": [],
}

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument("source", type=Path)
parser.add_argument("--check", action="store_true", help="compare with the committed file instead of writing it")
args = parser.parse_args()
data = args.source.read_bytes()
device = ET.fromstring(data)
peripherals = device.find("peripherals")
found = {}
for peripheral in list(peripherals):
    name = peripheral.findtext("name")
    if name not in KEEP:
        peripherals.remove(peripheral)
        continue
    for interrupt in peripheral.findall("interrupt"):
        peripheral.remove(interrupt)
    registers = peripheral.find("registers")
    found[name] = []
    for register in list(registers if registers is not None else []):
        if register.findtext("name") not in KEEP[name]:
            registers.remove(register)
            continue
        found[name].append(register.findtext("name"))
        for field in register.iter("field"):
            for values in field.findall("enumeratedValues"):
                field.remove(values)
if {k: sorted(v) for k, v in found.items()} != {k: sorted(v) for k, v in KEEP.items()}:
    sys.exit(f"unexpected registers in {args.source}: {found}")
ET.indent(device)
header = f"""<?xml version="1.0" encoding="UTF-8"?>
<!-- Extract of MCXN947/MCXN947_cm33_core0.xml, made by extract_svd.py.
     https://github.com/nxp-mcuxpresso/mcux-soc-svd at {REVISION}
     SHA-256 of the source: {hashlib.sha256(data).hexdigest()}
     Copyright 2016-2026 NXP. SPDX-License-Identifier: BSD-3-Clause
     See mcxn947.svd.LICENSE for the license text. -->
"""
text = header + ET.tostring(device, encoding="unicode") + "\n"
target = Path(__file__).with_name("mcxn947.svd")
if args.check:
    if target.read_text() != text:
        sys.exit("mcxn947.svd differs from the extract")
    print("mcxn947.svd matches the source")
else:
    target.write_text(text)
    print(f"wrote {target} ({len(text)} bytes)")
