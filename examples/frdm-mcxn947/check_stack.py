"""Compare stack reports with the stack use of RAM images on the board.

Give the serial port and ELF files built with --stack, which also writes the
.resources.json files read here. Needs pyserial, arm-none-eabi-gdb and a free
MCU-Link. Starts LinkServer itself, loads SRAM only and never writes flash.

Each image first runs normally over a painted stack. Then it runs to the
deepest reported point, where every handler interrupts the one before.
"""
import json
import os
from pathlib import Path
import queue
import random
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time

import serial

TOP, PAINT = 0x30008000, 0xA5A5A5A5
TOOL = os.environ.get("ALLOY_LINKSERVER", "/opt/linkserver/LinkServer")
SERVER = [TOOL, "gdbserver", "--update-mode", "none", "--core", "cm33_core0", "--gdb-port", "3333",
          "MCXN947:FRDM-MCXN947"]


class Target:
    """One debug session, with the image loaded and its free stack painted."""

    def __init__(self, elf, work):
        self.work = work
        self.server = self.gdb = None
        self.lines, self.count = queue.Queue(), 0
        try:
            self.start(elf)
        except BaseException:
            self.close()
            raise

    def start(self, elf):
        log = self.work / "server.log"
        with open(log, "w") as out:
            self.server = subprocess.Popen(SERVER, stdout=out, stderr=subprocess.STDOUT, start_new_session=True)
        end = time.monotonic() + 25
        while "waiting" not in log.read_text().lower() and self.server.poll() is None and time.monotonic() < end:
            time.sleep(0.2)
        self.gdb = subprocess.Popen(["arm-none-eabi-gdb", "-nx", "-q", elf], stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        threading.Thread(target=lambda: [self.lines.put(x) for x in self.gdb.stdout], daemon=True).start()
        out = self.run("set pagination off\nset confirm off\nset mem inaccessible-by-default off\n"
                       "target remote localhost:3333\nload", 60)
        if "Transfer rate" not in out:
            raise RuntimeError("cannot load the image: " + out + log.read_text()[-500:])
        self.low = (self.value("(unsigned)&__bss_end") + 31) & ~31
        paint = self.work / "paint.bin"
        paint.write_bytes(PAINT.to_bytes(4, "little") * ((TOP - self.low) // 4))
        self.run(f"restore {paint} binary {self.low:#x}", 60)
        self.run("set $sp = *(unsigned int *)0x30000000\nset $pc = (*(unsigned int *)0x30000004) & 0xfffffffe")
        if self.deepest_write():
            raise RuntimeError("the stack was not painted")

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
        raise TimeoutError("GDB did not finish: " + out)

    def run(self, command, timeout=20):
        self.send(command)
        return self.wait(timeout)

    def value(self, expression):
        out = self.run(f'printf "VALUE %x\\n", {expression}')
        match = re.search(r"VALUE ([0-9a-f]+)", out)
        if not match:
            raise RuntimeError(f"cannot read {expression}: {out}")
        return int(match[1], 16)

    def write(self, size, address, value):
        self.run(f"set *(unsigned {size} *){address:#x} = {value:#x}")

    def go(self):
        self.send("continue")

    def halt(self):
        self.gdb.send_signal(signal.SIGINT)
        self.wait()

    def reach(self, address, condition="", timeout=8):
        self.run(f"hbreak *{address:#x} {condition}")
        self.go()
        try:
            self.wait(timeout)
            return True
        except TimeoutError:
            self.halt()
            return False
        finally:
            self.run("delete")

    def deepest_write(self):
        dump = self.work / "dump.bin"
        dump.unlink(missing_ok=True)
        self.run(f"dump binary memory {dump} {self.low:#x} {TOP:#x}", 60)
        data = dump.read_bytes()
        used = [i for i in range(0, len(data), 4) if data[i:i + 4] != PAINT.to_bytes(4, "little")]
        return len(data) - used[0] if used else 0

    def descend(self, functions, path, base):
        """Run to the end of a reported path and return the stack pointer."""
        want = base - sum(functions[name]["frame"] for name in path)
        last = functions[path[-1]]
        start = want + last["frame"]
        if self.value("(unsigned)$pc") != last["address"] or self.value("(unsigned)$sp") != start:
            if not self.reach(last["address"], f"if (unsigned)$sp == {start:#x}"):
                return None
        for _ in range(120):  # the prologue
            if self.value("(unsigned)$sp") <= want:
                return self.value("(unsigned)$sp")
            self.run("stepi")
        return None

    def close(self):
        if self.gdb:
            try:
                self.run("detach", 5)
                self.gdb.stdin.write("quit\n")
                self.gdb.stdin.flush()
                self.gdb.wait(5)
            except (OSError, TimeoutError, subprocess.TimeoutExpired):
                self.gdb.kill()
        if self.server:
            try:
                os.killpg(self.server.pid, signal.SIGTERM)
                self.server.wait(10)
            except ProcessLookupError:
                pass
            except subprocess.TimeoutExpired:
                os.killpg(self.server.pid, signal.SIGKILL)
        time.sleep(1)


def exercise(target, name, port):
    """Run the image as intended, with input where it takes any."""
    rng = random.Random(3)
    if name == "tasks":
        # Nothing on the board raises the sample interrupt of this example.
        for _ in range(25):
            target.write("int", 0xE000E100, 1)
            target.write("int", 0xE000E200, 1)
            target.go()
            time.sleep(rng.uniform(0.02, 0.2))
            target.halt()
        return
    target.go()
    time.sleep(0.5)
    if "echo" in name:
        port.reset_input_buffer()
        for _ in range(60):
            port.write(rng.randbytes(rng.randint(1, 16)))
            time.sleep(0.03)
            port.read(256)
        port.write(b"x" * 400)  # an overrun, then a framing error
        time.sleep(0.3)
        port.baudrate = 9600
        port.write(b"\0\0")
        port.flush()
        time.sleep(0.1)
        port.baudrate = 115200
        time.sleep(0.2)
        port.write(b"after")
        time.sleep(0.4)
    else:
        time.sleep(2.5)
    target.halt()


def nest(target, report, functions):
    """Return the stack used with everything nested, and a remark."""
    if any(functions[name]["frame"] is None for name in report["entry"]["path"]):
        return None, "the deepest path uses an assumed bound"
    sp = target.descend(functions, report["entry"]["path"], TOP)
    if sp is None:
        return None, "the deepest path did not run"
    remark = ""
    # Some startup files leave the vector table of the boot image in place.
    target.write("int", 0xE000ED08, 0x30000000)

    def vector(handler):
        return 100 if 100 in handler["vectors"] else max(handler["vectors"])

    # Raise a more urgent interrupt each time. Default handlers come last.
    handlers = sorted(report["interrupts"], key=lambda h: ("Default" in h["function"], vector(h)))
    for level, handler in enumerate(handlers):
        before = target.value("(unsigned)$sp")
        number, priority = vector(handler), (6 - level) << 5
        if number >= 16:
            line = number - 16
            target.write("char", 0xE000E400 + line, priority)
            target.write("int", 0xE000E100 + line // 32 * 4, 1 << line % 32)
            target.write("int", 0xE000E200 + line // 32 * 4, 1 << line % 32)
        else:
            target.write("char", 0xE000ED14 + number, priority)
            target.write("int", 0xE000ED04, {14: 1 << 28, 15: 1 << 26}[number])
        if target.value("$primask_s") & 1:
            # The debugger cannot clear the mask, so run cpsie i and a loop
            # from free memory. The stack pointer stays the same.
            remark = "interrupts are off at the deepest point, so the bound is cautious"
            target.write("int", target.low, 0xE7FEB662)
            target.run(f"set $pc = {target.low:#x}")
        if not target.reach(functions[handler["path"][0]]["address"]) or target.value("$xpsr") & 511 != number:
            return None, f"interrupt {number} did not start"
        base = target.value("(unsigned)$sp")
        if before - base not in (32, 36):
            return None, f"interrupt {number} did not start at the deepest point"
        sp = target.descend(functions, handler["path"], base)
        if sp is None:
            return None, f"the deepest path of interrupt {number} did not run"
    return TOP - sp, remark


def main():
    if len(sys.argv) < 3:
        sys.exit(f"usage: {sys.argv[0]} /dev/ttyACM0 firmware.elf ...")
    failed = 0
    with tempfile.TemporaryDirectory() as tmp, serial.Serial(sys.argv[1], 115200, timeout=0.05) as port:
        for elf in map(Path, sys.argv[2:]):
            report = json.loads(elf.with_suffix(".resources.json").read_text())
            functions = {f["name"]: f for f in report["functions"]}
            target = Target(elf, Path(tmp))
            try:
                exercise(target, elf.stem, port)
                running = target.deepest_write()
            finally:
                target.close()
            bound, forced, remark = report["stack"], None, "no bound to compare"
            if bound is not None:
                target = Target(elf, Path(tmp))
                try:
                    forced, remark = nest(target, report, functions)
                finally:
                    target.close()
            bad = bound is not None and max(running, forced or 0) > bound
            failed += bad
            verdict = "FAIL" if bad else "PASS" if forced is not None else "PART" if bound is not None else "NONE"
            print(f"{verdict} {elf.stem}: reported={bound} running={running} nested={forced}"
                  + (f" ({remark})" if remark else ""), flush=True)
    sys.exit(failed != 0)


if __name__ == "__main__":
    main()
