"""Load hal_echo.elf into RAM and exercise it over its serial port.

Needs pyserial, arm-none-eabi-gdb and a fresh LinkServer gdbserver on port 3333.
"""
from pathlib import Path
import queue
import random
import re
import signal
import subprocess
import sys
import threading
import time

import serial

elf = Path(__file__).resolve().parents[2] / "build/alloy/thumbv8m.main-none-eabi/hal_echo.elf"
LED = 0x400  # GPIO0 pin 10, active low


class Debugger:
    """GDB commands, and a core that runs between go() and stop()."""

    def __init__(self):
        self.gdb = subprocess.Popen(["arm-none-eabi-gdb", "-nx", "-q", elf], stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        self.lines = queue.Queue()
        threading.Thread(target=lambda: [self.lines.put(x) for x in self.gdb.stdout], daemon=True).start()
        self.count = 0

    def send(self, command):
        self.count += 1
        self.gdb.stdin.write(f"{command}\necho \\nDONE{self.count}\\n\n")
        self.gdb.stdin.flush()

    def wait(self, timeout=20):
        out, end = "", time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                line = self.lines.get(timeout=0.2)
            except queue.Empty:
                if self.gdb.poll() is not None:
                    break
                continue
            if line.strip() == f"DONE{self.count}":
                return out
            out += line
        sys.exit("GDB did not finish:\n" + out)

    def run(self, command):
        self.send(command)
        return self.wait()

    def go(self):
        self.send("continue")
        time.sleep(0.1)

    def stop(self):
        """Halt and return the status word, the LED level and some registers."""
        self.gdb.send_signal(signal.SIGINT)
        self.wait()
        names = {"status": "&alloy_status", "pins": "0x50096040", "directions": "0x50096054",
                 "baud": "0x500B4010", "control": "0x500B4018", "uart": "0x500B4014"}
        form = " ".join(["%x"] * len(names))
        out = self.run(f'printf "STATE {form}\\n", ' + ", ".join(f"*(unsigned int *){a}" for a in names.values()))
        match = re.search(r"STATE (.+)", out)
        if not match:
            sys.exit("cannot read the target:\n" + out)
        return dict(zip(names, (int(x, 16) for x in match[1].split())))


failed = 0


def check(name, good, detail=""):
    global failed
    failed += not good
    print("PASS" if good else "FAIL", name, "" if good else detail, flush=True)


def read(quiet=0.3):
    out, end = b"", time.monotonic() + quiet
    while time.monotonic() < end:
        more = port.read(512)
        if more:
            out, end = out + more, time.monotonic() + quiet
    return out


def exchange(data, quiet=0.3):
    # Read while writing, or the serial buffer of the host overflows.
    writer = threading.Thread(target=port.write, args=(data,))
    writer.start()
    out = read(quiet)
    writer.join()
    return out


if len(sys.argv) != 2:
    sys.exit(f"usage: {sys.argv[0]} /dev/ttyACM0")
port = serial.Serial(sys.argv[1], 115200, timeout=0.05)
target = Debugger()
try:
    log = target.run("set pagination off\nset confirm off\nset mem inaccessible-by-default off\n"
                     "target remote localhost:3333\nload\n"
                     "set $sp = *(unsigned int *)0x30000000\n"
                     "set $pc = (*(unsigned int *)0x30000004) & 0xfffffffe")
    if "Transfer rate" not in log:
        sys.exit("cannot load the image:\n" + log)
    # Attaching resets the board, which can leave noise on the line.
    time.sleep(0.2)
    port.reset_input_buffer()
    target.go()
    got = read(1)
    state = target.stop()
    check("greeting", got == b"Alloy HAL echo\r\n", got)
    check("echoing", state["status"] == 2, state)
    if failed:
        sys.exit(1)
    check("UART setup", state["baud"] == 0x0C000008 and state["control"] == 0xC0000, state)
    check("LED is a dark output", state["directions"] & LED and state["pins"] & LED, state)

    count = 0
    for data in [b"A", b"B", b"abc"]:
        target.go()
        got = exchange(data)
        count += len(data)
        state = target.stop()
        check(f"{len(data)} bytes", got == data, got)
        check(f"LED after {count} bytes", bool(state["pins"] & LED) == (count % 2 == 0), state)

    target.go()
    data = bytes(range(256))
    got = exchange(data)
    check("every byte value", got == data, got)
    rng = random.Random(1)
    good = True
    for _ in range(100):
        data = rng.randbytes(rng.randint(1, 64))
        good &= exchange(data, 0.08) == data
    check("100 random messages", good)
    data = rng.randbytes(65536)
    got = exchange(data)
    check("64 KiB without a pause", got == data, f"{len(got)} bytes returned")
    state = target.stop()
    check("no receive errors", state["status"] == 2, state)

    # Zeros at a lower speed hold the line long enough for a framing error.
    target.go()
    port.baudrate = 9600
    port.write(b"\x00\x00")
    port.flush()
    time.sleep(0.1)
    port.baudrate = 115200
    time.sleep(0.1)
    port.reset_input_buffer()
    data = rng.randbytes(200)
    got = exchange(data)
    check("recovers from framing error", got == data, got)
    state = target.stop()
    check("framing error reported and cleared", state["status"] == 3 and not state["uart"] & 0xF0000, state)
    target.run("detach")
finally:
    if target.gdb.poll() is None:
        target.gdb.kill()
sys.exit(failed != 0)
