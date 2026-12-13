"""Exercise the running uart_echo image over its serial port. Needs pyserial."""
import random
import sys
import time

import serial

port = serial.Serial(sys.argv[1], 115200, timeout=0.3)
FAULT = b"<fault>"


def exchange(data, wait=0.3):
    port.write(data)
    out, end = b"", time.monotonic() + wait
    while time.monotonic() < end:
        more = port.read(256)
        if more:
            out, end = out + more, time.monotonic() + wait
    return out


# Let a chunk in progress time out, and drop anything from before.
time.sleep(0.2)
port.reset_input_buffer()
failed = 0


def check(name, good, detail=b""):
    global failed
    failed += not good
    print("PASS" if good else "FAIL", name, "" if good else detail)


for n in [1, 2, 15, 16]:
    data = bytes(range(65, 65 + n))
    got = exchange(data)
    check(f"{n} bytes", got == data, got)
data = bytes(range(256))
got = b"".join(exchange(data[i:i + 16], 0.05) for i in range(0, 256, 16))
check("every byte value", got == data, got)
rng = random.Random(1)
good = True
for _ in range(100):
    data = rng.randbytes(rng.randint(1, 16))
    good &= exchange(data, 0.08) == data
check("100 random messages", good)

# One buffer cannot keep up with a long burst. The loss must be reported.
got = exchange(b"x" * 400)
check("overrun is reported", FAULT in got and got.replace(FAULT, b"").strip(b"x") == b"", got)
check("recovers from overrun", exchange(b"after") == b"after")
# The reply comes back while the port is at the wrong speed, so only the
# status word of the image shows the framing error itself.
port.baudrate = 9600
port.write(b"\x00\x00")
port.flush()
time.sleep(0.1)
port.baudrate = 115200
time.sleep(0.1)
port.reset_input_buffer()
check("recovers from framing error", exchange(b"after") == b"after")
sys.exit(failed != 0)
