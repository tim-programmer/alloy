# Run from the repository root after starting LinkServer for core 0.
file build/frdm-mcxn947/blink.elf
target remote localhost:3333
monitor reset
load
set $sp = *(unsigned int *)0x30000000
set $pc = (*(unsigned int *)0x30000004) & 0xfffffffe
display /x *(unsigned int *)&alloy_status
continue
