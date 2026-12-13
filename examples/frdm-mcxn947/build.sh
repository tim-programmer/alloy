#!/bin/sh
set -eu
here=$(CDPATH='' cd "$(dirname "$0")" && pwd)
compiler=${1:-build/alloyc}
out=${2:-build/frdm-mcxn947}
mkdir -p "$out"
"$compiler" object --target=thumbv8m.main-none-eabi "$here/diagnostic.alloy" "$out/diagnostic.o"
clang --target=thumbv8m.main-none-eabi -mcpu=cortex-m33 -mfloat-abi=soft -c "$here/startup.S" -o "$out/startup.o"
ld.lld -T "$here/ram.ld" --gc-sections --no-undefined "$out/startup.o" "$out/diagnostic.o" -o "$out/diagnostic.elf"
llvm-objcopy -O binary "$out/diagnostic.elf" "$out/diagnostic.bin"
llvm-nm -n "$out/diagnostic.elf"
