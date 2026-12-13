# Pass the RAM blink ELF on the GDB command line. Run with -batch.
set pagination off
set confirm off
set mem inaccessible-by-default off
target remote localhost:3333
load
set $sp = *(unsigned int *)0x30000000
set $pc = (*(unsigned int *)0x30000004) & 0xfffffffe
hbreak stopped
hbreak Default_Handler
thbreak SysTick_Handler
continue
if ($xpsr & 511) != 15
    echo Did not reach SysTick\n
    quit 1
end
watch *(unsigned int *)&alloy_status
set $expected = 500
set $led = 0
while $expected <= 1500
    continue
    set $ms = *(unsigned int *)&alloy_status
    set $gpio = *(unsigned int *)0x50096040 & 0x400
    printf "Alloy tick %u GPIO0.10=%u\n", $ms, $gpio >> 10
    if $ms != $expected || $gpio != $led
        echo Unexpected heartbeat\n
        quit 1
    end
    set $led = $led ^ 0x400
    set $expected = $expected + 500
end
detach
