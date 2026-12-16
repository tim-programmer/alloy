#!/bin/sh
# Runs the tests on a connected FRDM-MCXN947. Options go to alloyc.
set -e
cd "$(dirname "$0")"
port=kernel/portable/GCC/ARM_CM33_NTZ/non_secure
exec "${ALLOYC:-../../build/alloyc}" test --board=frdm-mcxn947 --basepri=0x20 "$@" test.alloy \
    rtos.c runtime.c kernel/tasks.c kernel/queue.c kernel/list.c \
    $port/port.c $port/portasm.c include kernel/include $port
