"""Load telemetry.elf into RAM and send it requests over its serial port.

Build the image with --stack, which also writes the .resources.json file read
here. Needs pyserial, arm-none-eabi-gdb and a free MCU-Link. Starts LinkServer
itself, loads SRAM only and never writes flash.
"""
import json
from pathlib import Path
import random
import sys
import tempfile
import threading
import time
import zlib

import serial

sys.dont_write_bytecode = True
from check_stack import Target  # noqa: E402

LED = 0x400  # GPIO0 pin 10, active low
COUNTERS = ["answered", "dropped", "rejected", "timeouts", "read_errors", "write_errors"]


def frame(payload):
    body = bytes([len(payload)]) + payload
    return b"\xa5\x5a" + body + zlib.crc32(body).to_bytes(4, "big")


def decode(stream):
    """The payloads of all valid frames."""
    out, i = [], 0
    while (i := stream.find(b"\xa5\x5a", i)) >= 0 and i + 2 < len(stream):
        size = stream[i + 2]
        payload = stream[i + 3:i + 3 + size]
        if size <= 64 and stream[i:i + size + 7] == frame(payload):
            out.append(payload)
            i += size + 7
        else:
            i += 1
    return out


def read(sequence):
    return frame(bytes([1, sequence]))


def answer(sequence):
    return bytes([0x81, sequence]) + (20000 + 25 * sequence).to_bytes(4, "big")


class Board:
    """The running service, with its serial port and a debug session."""

    def __init__(self, port, target):
        self.port, self.target = port, target
        self.running = False
        self.failed = 0

    def check(self, name, good, detail=""):
        self.failed += not good
        print("PASS" if good else "FAIL", name, detail, flush=True)

    def go(self):
        self.target.go()
        self.running = True
        time.sleep(0.2)  # GDB takes a moment to resume the core

    def halt(self):
        if self.running:
            self.target.halt()
            self.running = False

    def status(self):
        return self.target.value("*(unsigned *)&alloy_status")

    def led_on(self):
        return not self.target.value("*(unsigned *)0x50096040") & LED

    def collect(self, quiet=0.3):
        out, end = b"", time.monotonic() + quiet
        while time.monotonic() < end:
            more = self.port.read(4096)
            if more:
                out, end = out + more, time.monotonic() + quiet
        return out

    def exchange(self, data, quiet=0.3):
        # Read while writing, or the serial buffer of the host overflows.
        writer = threading.Thread(target=self.port.write, args=(data,))
        writer.start()
        out = self.collect(quiet)
        writer.join()
        return out

    def counters(self):
        """Ask the service for its counters. The answer is counted afterwards."""
        raw = self.exchange(frame(b"\x02\x63"))
        replies = decode(raw)
        if len(replies) != 1 or len(replies[0]) != 26 or replies[0][:2] != b"\x82\x63":
            sys.exit(f"no counters, received {raw.hex() or 'nothing'}")
        return {name: int.from_bytes(replies[0][2 + 4 * i:6 + 4 * i], "big") for i, name in enumerate(COUNTERS)}

    def changes(self, before):
        """Changed counters, which include the previous counter reply."""
        return {name: value - before[name] for name, value in self.counters().items() if value != before[name]}


def exercise(board):
    check, port = board.check, board.port
    time.sleep(0.2)  # attaching resets the board, which can leave noise on the line
    port.reset_input_buffer()
    board.go()
    got = board.collect()
    check("silent until asked", got == b"", got.hex())
    board.halt()
    check("ready with the LED dark", board.status() == 0x10000 and not board.led_on(), hex(board.status()))
    board.go()
    got = board.exchange(read(7))
    check("documented reply", got == frame(answer(7)), got.hex(" "))
    board.halt()
    check("LED toggled", board.led_on())
    board.go()

    before = board.counters()
    good = all(decode(board.exchange(read(i), 0.04)) == [answer(i)] for i in range(256))
    check("every sequence number", good)
    check("unknown kind", decode(board.exchange(frame(b"\x07\x03"))) == [b"\xff\x03"])
    changes = board.changes(before)
    check("counters", changes == {"answered": 258}, changes)

    before = board.counters()
    damaged = bytearray(read(9))
    damaged[-1] ^= 1
    got = decode(board.exchange(damaged + b"\xa5\x5a\xffnoise" + frame(b"") + read(10)))
    changes = board.changes(before)
    check("damaged frames", got == [answer(10)] and changes == {"answered": 2, "rejected": 3}, changes)

    before = board.counters()
    port.write(read(11)[:5])
    time.sleep(0.1)
    got = decode(board.exchange(read(12)))
    changes = board.changes(before)
    check("truncated frame", got == [answer(12)] and changes == {"answered": 2, "timeouts": 1}, changes)

    # Replies are longer than requests, so some requests have to be dropped.
    before = board.counters()
    sequences = [i % 256 for i in range(4000)]
    got = decode(board.exchange(b"".join(map(read, sequences)), 0.5))
    changes = board.changes(before)
    left = iter(sequences)
    check("4000 requests without a pause", len(got) > 2000 and all(any(x == answer(i) for i in left) for x in got),
          f"{len(got)} replies")
    check("every one accounted for", set(changes) <= {"answered", "dropped"} and sum(changes.values()) == 4001
          and changes["answered"] == len(got) + 1, changes)

    before, good, rng = board.counters(), True, random.Random(1)
    for _ in range(300):
        burst = [rng.randrange(256) for _ in range(rng.randint(1, 4))]
        good &= decode(board.exchange(b"".join(map(read, burst)), 0.03)) == [answer(i) for i in burst]
    changes = board.changes(before)
    check("300 random bursts", good and set(changes) == {"answered"}, changes)

    # Zeros at a lower speed hold the line long enough for a framing error.
    before = board.counters()
    port.baudrate = 9600
    port.write(b"\0\0")
    port.flush()
    time.sleep(0.1)
    port.baudrate = 115200
    time.sleep(0.1)
    port.reset_input_buffer()
    got = decode(board.exchange(read(13)))
    changes = board.changes(before)
    check("framing error", got == [answer(13)] and changes.get("read_errors", 0) > 0, changes)

    # Nothing takes the bytes while the core is halted, so the UART overruns.
    before = board.counters()
    board.halt()
    port.write(read(14) * 3)
    port.flush()
    time.sleep(0.2)
    board.go()
    board.collect()
    got = decode(board.exchange(read(15)))
    changes = board.changes(before)
    check("overrun", got == [answer(15)] and changes.get("read_errors", 0) > 0, changes)

    answered = board.counters()["answered"] + 1
    board.halt()
    check("status counts replies", board.status() == 0x10000 | (answered & 0xFFFF), hex(board.status()))


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(f"usage: {sys.argv[0]} /dev/ttyACM0 [telemetry.elf]")
    default = Path(__file__).resolve().parents[2] / "build/alloy/thumbv8m.main-none-eabi/telemetry.elf"
    elf = Path(sys.argv[2]) if len(sys.argv) == 3 else default
    bound = json.loads(elf.with_suffix(".resources.json").read_text())["stack"]
    with tempfile.TemporaryDirectory() as tmp, serial.Serial(sys.argv[1], 115200, timeout=0.02) as port:
        target = Target(elf, Path(tmp))
        board = Board(port, target)
        try:
            exercise(board)
            used = target.deepest_write()
            board.check("stack", bound is not None and used <= bound, f"{used} of {bound} bytes")
        finally:
            board.halt()
            target.close()
    sys.exit(board.failed != 0)


if __name__ == "__main__":
    main()
