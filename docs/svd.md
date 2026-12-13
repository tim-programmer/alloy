# Generate registers from a CMSIS-SVD file

[std/svd.alloy](../std/svd.alloy) turns a CMSIS-SVD device description into
typed `#register` declarations and field constants. It is an ordinary
[generator](generators.md) library that runs on the build host. The firmware
contains only the register accesses you write.

```alloy
#import "../../std/svd.alloy";

#run {
    device := read_xml("demo.svd");
    #insert svd_registers(device, "TIMER0", [], 0);
    #insert svd_registers(device, "TIMER1", ["CTRL", "STATUS:read-only"], 0);
}
```

Try the [complete example](../examples/metaprogramming/device.alloy) with its
[fictional device](../examples/metaprogramming/demo.svd).

```sh
build/alloyc expand examples/metaprogramming/device.alloy
build/alloyc test examples/metaprogramming/device.alloy
build/alloyc object --target=thumbv8m.main-none-eabi examples/metaprogramming/device.alloy build/device.o
```

## Use a vendor file

1. Download the SVD for your exact part from the vendor or a CMSIS pack.
   It may have an `.xml` extension.
2. Put it in the directory of the Alloy file that reads it, or below.
   Generators cannot read outside that directory, even through a symlink.
3. Select the registers you need by name. Whole peripherals often contain
   a register outside the supported subset, and large ones generate
   thousands of constants.
4. Compare the result of `alloyc expand` with the reference manual before
   running on hardware. Vendor files contain mistakes.

Files up to 32 MiB work without preparation. The 18 MB description of the
MCXN947 adds about 0.4 seconds to each compilation. Every compilation that
imports the module parses the file again, including each `alloyc project`
step and each edit in the language server. Reduce the file to the needed
peripherals if that matters, as [extract_svd.py](../examples/frdm-mcxn947/extract_svd.py)
does for the [board example](../examples/frdm-mcxn947/mcxn947.svd). Check the
license before committing vendor data.

## svd_registers

`svd_registers(device, peripheral, select, alias)` returns declarations for
`#insert`.

- `device` is the root element from `read_xml`.
- `peripheral` is the exact peripheral name in the file.
- `select` lists register names without the peripheral prefix, in any case.
  Array elements and cluster members use their expanded name, such as
  `COMPARE2` or `CAPTURE_B_FILTER`. An empty list selects everything.
  Append `:read-only` or `:write-only` to narrow the access of a register.
- `alias` is added to the base address. Use 0 normally. The MCXN947 file
  lists non-secure addresses, so secure code passes `0x10000000`.

## Generated names

Names are upper case and joined by underscores. `[%s]` and `%s` become the
array index, so `CH[%s]` gives `CH0`.

| Name | Value |
|---|---|
| `TIMER0_CTRL` | The register, as `ro`, `wo` or `rw` |
| `TIMER0_STATUS_CLEAR`, `_SET`, `_TOGGLE` | Write-only name for a register where writing one has that effect |
| `TIMER0_CTRL_MODE_MASK`, `_SHIFT` | Bits of a field within the register, and the position of its lowest bit |
| `TIMER0_CTRL_RESET_VALUE` | Value after reset |
| `TIMER0_CTRL_RESET_KNOWN` | Bits with a defined reset value, if not all are |

Constants have the type of their register. Two names that differ only in
case or come from different registers can collide after conversion. The
compiler then reports both, with their lines in the SVD file.

## Writes with side effects

Reading a status register, changing a bit and writing it back would clear
every flag that happened to be set. A register whose writable fields all use
`oneToClear`, `oneToSet` or `oneToToggle` therefore gets two names. The plain
name is read-only and the second is write-only, so neither can appear on both
sides of a read-modify-write.

```alloy
#unsafe reg_store(TIMER0_STATUS_CLEAR, TIMER0_STATUS_OVERFLOW_MASK);
```

Generation stops for a register that

- mixes these fields with ordinary writable fields, or with each other
- uses `zeroToClear`, `zeroToSet`, `zeroToToggle`, `clear` or `set`
- allows only one write (`writeOnce`, `read-writeOnce`)
- is readable but has write-only fields, which a read-modify-write would
  overwrite with whatever they read as

Select it with `:read-only`, or leave it out and declare it by hand from the
manual. `:write-only` also works if all writes are ordinary.

The generator can only act on what the file says. NXP describes the GPIO set
register `PSOR` as an ordinary read-write register, so the board example
selects `PSOR:write-only`. Access checks apply to whole registers. Writing
to a read-only field of a writable register is not detected.

## Supported constructs

| Construct | Support |
|---|---|
| `size`, `access`, `resetValue`, `resetMask` | Nearest of register, clusters, peripheral, device. `size` is required. Access falls back to the fields, then is an error. |
| `derivedFrom` | Peripherals, clusters, registers and fields. A sibling name, or a path starting at a peripheral such as `TIMER0.CTRL.MODE`, using array names as written in the file. |
| `dim`, `dimIncrement`, `dimIndex` | Register, cluster and field arrays with up to 4,096 elements. Index lists `A,B`, ranges `0-3` and `A-D`, or 0 upward. |
| Clusters | Nested to any practical depth, with members prefixed by the cluster name |
| Field positions | `bitOffset` with `bitWidth`, `lsb` with `msb`, or `bitRange` |
| `modifiedWriteValues` | On registers and fields, as described above |
| Numbers | Decimal, `0x`, `0b` and `#` binary, with an optional `+` |

A derived element copies what its source states directly. Properties that the
source got from its own parents come from the parents of the new element.

These stop generation with the affected element and its line:

- Derivation cycles, unknown or ambiguous sources, derivation from an array
  without a new `dim`, and derived elements that replace the inherited
  registers or fields
- Widths other than 8, 16 and 32 bits, misaligned addresses, address zero,
  addresses beyond 32 bits, and arithmetic overflow
- Fields outside their register, fields sharing bits that are both readable
  or both writable, and array elements closer than their width
- Reset values wider than the register, field access beyond that of the
  register, and any `readAction`
- Peripheral arrays, and devices with `addressUnitBits` other than 8

The library ignores enumerated values, write constraints, interrupts, address
blocks, protection, alternate groups and registers, display and header names,
CPU data and vendor extensions.
