# Pass the RAM diagnostic ELF built with -g on the GDB command line.
set pagination off
set confirm off
set mem inaccessible-by-default off
target remote localhost:3333
load
set $sp = *(unsigned int *)0x30000000
set $pc = (*(unsigned int *)0x30000004) & 0xfffffffe
thbreak diagnostic.alloy:11
continue
p samples
p *status
if samples[2] != 21 || *status != 21
    quit 1
end
thbreak finished
continue
x/wx &alloy_status
if *(unsigned int *)&alloy_status != 0x414c4c59
    quit 1
end
detach
