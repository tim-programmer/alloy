#!/bin/sh
set -eu
here=$(CDPATH='' cd "$(dirname "$0")" && pwd)
compiler=${1:-build/alloyc}
out=${2:-build/frdm-mcxn947}
mkdir -p "$out"
"$compiler" object --target=thumbv8m.main-none-eabi "$here/blink.alloy" "$out/blink.o"
clang --target=thumbv8m.main-none-eabi -mcpu=cortex-m33 -mfloat-abi=soft -c "$here/blink_start.S" -o "$out/blink_start.o"
ld.lld -T "$here/blink.ld" --gc-sections --no-undefined "$out/blink_start.o" "$out/blink.o" -o "$out/blink.elf"
llvm-objcopy -O binary "$out/blink.elf" "$out/blink.bin"
llvm-nm -n "$out/blink.elf"
