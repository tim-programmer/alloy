"""Exercise real cross builds and a recording LinkServer substitute."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
board = "--board=frdm-mcxn947"
probe = "--probe=ALLOY_TEST_NO_HARDWARE"


def program(path, text):
    """Writes a Python script that runs as a program, and gives the path that runs it.
    Windows runs no script by itself, so there a .cmd file starts it."""
    path.write_text(text)
    path.chmod(0o755)
    if sys.platform != "win32":
        return path
    wrapper = path.with_suffix(".cmd")
    wrapper.write_text(f'@"{sys.executable}" "{path}" %*\n')
    return wrapper


class Flash(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="alloy flash ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.dest = self.root / "build/alloy/frdm-mcxn947"
        self.plan = self.root / "build.alloy"
        shutil.copy(repo / "build.alloy", self.plan)
        shutil.copytree(repo / "examples", self.root / "examples", ignore=shutil.ignore_patterns("build", "kernel"))
        shutil.copytree(repo / "std", self.root / "std")
        self.log = self.root / "log"
        self.tool = program(self.root / "LinkServer", """#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
args = sys.argv[1:]
with open("log", "a") as out:
    print(json.dumps(args), file=out)
if args[0] == "flash":
    assert Path(args[-1]).read_bytes() == Path("build/alloy/frdm-mcxn947/blink-flash.bin").read_bytes()
if os.environ.get("FAIL") in args:
    sys.exit(1)
""")

    def invoke(self, *args, failure="", error=None):
        env = dict(os.environ, ALLOY_LINKSERVER=str(self.tool), FAIL=failure)
        self.log.unlink(missing_ok=True)
        result = subprocess.run([compiler, "project", *args], cwd=self.root,
                                env=env, text=True, capture_output=True, timeout=30)
        if error:
            self.assertNotEqual(result.returncode, 0, result)
            self.assertIn(error, result.stderr)
        else:
            self.assertEqual(result.returncode, 0, result)
        if not self.log.exists():
            return []
        return [json.loads(line) for line in self.log.read_text().splitlines()]

    def test_build_and_flash(self):
        self.assertEqual(self.invoke(board, "-g"), [])
        image = (self.dest / "blink-flash.bin").read_bytes()
        words = struct.unpack_from("<172I", image)
        self.assertEqual(words[:2], (0x30008000, 0x10000401))
        self.assertEqual(words[8:11], (0, 0, 0))
        self.assertEqual(words[13], 0)
        symbols = subprocess.check_output(["llvm-nm", self.dest / "blink-flash.elf"], text=True)
        self.assertIn(f"{words[15] - 1:08x} T SysTick_Handler", symbols)
        self.assertTrue((self.dest / "blink.bin").exists())
        load, verify, reset = self.invoke("--flash", probe, board)
        common = ["--update-mode", "none", "--probe", probe.split("=")[1],
                  "MCXN947:FRDM-MCXN947"]
        image_args = ["--addr", "0x10000000", load[-1]]
        self.assertEqual(load, ["flash", *common, "load", "--no-reset", *image_args])
        self.assertEqual(verify, ["flash", *common, "verify", *image_args])
        self.assertEqual(reset, ["reset", *common])
        for step, count in [("load", 1), ("verify", 2), ("reset", 3)]:
            calls = self.invoke(board, "--flash", probe, failure=step,
                                error="project step failed")
            self.assertEqual(len(calls), count)

    def test_reset_handler(self):
        try:
            from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS
            from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_SP
        except ImportError:
            self.skipTest("install unicorn for reset handler emulation")
        # Blink has no initialised data. Inject two words in the test copy.
        script = self.root / "examples/frdm-mcxn947/flash.ld"
        script.write_text(script.read_text().replace(
            "__data_start = .;", "__data_start = .; LONG(0xabcdef12) LONG(0x12345678)"))
        self.assertEqual(self.invoke(board), [])
        nm = subprocess.check_output(["llvm-nm", self.dest / "blink-flash.elf"], text=True)
        symbols = {s.split()[2]: int(s.split()[0], 16) for s in nm.splitlines()}
        image = (self.dest / "blink-flash.bin").read_bytes()
        sp, pc = struct.unpack_from("<II", image)
        cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        cpu.mem_map(0x10000000, 0x20000)
        cpu.mem_map(0x30000000, 0x8000)
        cpu.mem_map(0xe000e000, 0x1000)
        cpu.mem_write(0x10000000, image)
        cpu.mem_write(0x30000000, b"\xaa" * 0x8000)
        cpu.reg_write(UC_ARM_REG_SP, sp)
        cpu.emu_start(pc, symbols["firmware"], count=10000)
        self.assertEqual(cpu.reg_read(UC_ARM_REG_PC), symbols["firmware"])
        self.assertEqual(cpu.reg_read(UC_ARM_REG_R0), symbols["alloy_status"])
        self.assertEqual(cpu.reg_read(UC_ARM_REG_SP), sp)
        self.assertEqual(cpu.mem_read(0xe000ed08, 4), struct.pack("<I", 0x10000000))
        start = symbols["__bss_start"]
        self.assertFalse(any(cpu.mem_read(start, symbols["__bss_end"] - start)))
        self.assertEqual(cpu.mem_read(0x30000000, 8),
                         struct.pack("<II", 0xabcdef12, 0x12345678))

    def test_reject(self):
        for args, error in [
            (["--flash"], "requires --board"),
            ([board, probe], "requires --flash"),
            (["--board=unknown"], "expected a single"),
            ([board, "--target=thumbv8m.main-none-eabi"], "omit --target"),
        ]:
            self.assertEqual(self.invoke(*args, error=error), [])
        ram = '("examples/frdm-mcxn947/blink.alloy", "blink-flash", "examples/frdm-mcxn947/blink_start.S", "examples/frdm-mcxn947/blink.ld");'
        for action, error in [
            ("build_firmware" + ram, "requires a build_flash"),
            ("build_flash" + ram, "invalid FRDM-MCXN947 flash vector"),
            (("build_flash" + ram) * 2, "single flash image"),
        ]:
            self.plan.write_text("#run { " + action + " }")
            self.assertEqual(self.invoke(board, "--flash", probe, error=error), [])
        self.assertFalse((self.dest / "blink-flash.bin").exists())


if __name__ == "__main__":
    unittest.main()
