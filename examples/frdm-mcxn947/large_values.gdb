# Pass the RAM large_values ELF on the GDB command line. Run with -batch.
set pagination off
set confirm off
set mem inaccessible-by-default off
target remote localhost:3333
load
set $sp = *(unsigned int *)0x30000000
set $pc = (*(unsigned int *)0x30000004) & 0xfffffffe
# Guard the lowest free words. An overflow could corrupt data yet still pass.
set $guard = (unsigned int *)&__bss_end
set $i = 0
while $i < 64
    set $guard[$i] = 0xa5a5a5a5
    set $i = $i + 1
end
thbreak finished
continue
printf "Alloy status 0x%08x\n", *(unsigned int *)&alloy_status
if *(unsigned int *)&alloy_status != 0x414c4c59
    quit 1
end
set $i = 0
while $i < 64
    if $guard[$i] != 0xa5a5a5a5
        echo Stack overflow\n
        quit 1
    end
    set $i = $i + 1
end
detach
