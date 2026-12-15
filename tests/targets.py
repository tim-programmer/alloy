"""Check target-dependent types, folded values and ELF machine headers."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

compiler = sys.argv.pop(1)
sample = (Path(__file__).resolve().parents[1] / "examples/embedded.alloy").read_text()


class Targets(unittest.TestCase):
    def compile(self, mode, target, source, *args, status=0, options=()):
        result = subprocess.run([compiler, mode, "--target=" + target, *options, "-", *args],
                                input=source, text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, status, result)
        return result

    def test_targets(self):
        for target, machine in [("thumbv8m.main-none-eabi", 40), ("thumbv7em-none-eabi", 40), ("thumbv6m-none-eabi", 40), ("riscv32-unknown-elf", 243)]:
            with self.subTest(target=target), tempfile.TemporaryDirectory() as directory:
                obj = Path(directory) / "sample.o"
                self.compile("object", target, sample, obj)
                data = obj.read_bytes()
                self.assertEqual(data[:6], b"\x7fELF\x01\x01")
                self.assertEqual(int.from_bytes(data[16:18], "little"), 1)
                self.assertEqual(int.from_bytes(data[18:20], "little"), machine)
                self.assertIn(b"scale_sample", data)
                self.assertNotIn(b"scale_sample_rounds_down", data)
                ir = self.compile("ir", target, sample).stdout
                self.assertIn("define i32 @scale_sample(i32", ir)
                self.assertIn("p:32:32", ir)
                self.assertIn("out of range", self.compile(
                    "check", target, "x: usize = 4294967296;", status=1).stderr)
                self.assertIn("overflow", self.compile(
                    "check", target, "x: usize : #run (4294967295 + 1);", status=1).stderr)

    def test_float_abi(self):
        """--float-abi=hard passes values in FPU registers, and only cores with an FPU have it."""
        source = "scale :: (x: f32, y: f32) -> f32 { return x * y + 1.0f; }\n"
        for target, cpu in (("thumbv7em-none-eabi", "cortex-m4"), ("thumbv8m.main-none-eabi", "cortex-m33")):
            for abi, fpu in (("soft", False), ("hard", True)):
                with self.subTest(target=target, abi=abi), tempfile.TemporaryDirectory() as directory:
                    obj = Path(directory) / "scale.o"
                    self.compile("object", target, source, obj, options=["--float-abi=" + abi])
                    code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=" + cpu, obj], text=True)
                    self.assertEqual("vmul.f32\ts0, s0, s1" in code, fpu, code)
                    undefined = subprocess.check_output(["llvm-nm", "-u", obj], text=True)
                    self.assertEqual("__aeabi_fmul" in undefined, not fpu)
                    attributes = subprocess.check_output(["llvm-readelf", "-A", obj], text=True)
                    self.assertEqual("ABI_VFP_args" in attributes, fpu)
        # Accepted by every command that takes a target.
        for mode in ("check", "ir", "lint"):
            self.compile(mode, "thumbv7em-none-eabi", source, options=["--float-abi=hard"])
        for target, abi, error in [("thumbv6m-none-eabi", "hard", "needs a core with an FPU"),
                                   ("riscv32-unknown-elf", "hard", "needs a core with an FPU"),
                                   ("thumbv7em-none-eabi", "softfp", "expected --float-abi=soft or hard")]:
            self.assertIn(error, self.compile("check", target, source, status=2, options=["--float-abi=" + abi]).stderr)
        result = subprocess.run([compiler, "check", "--float-abi=hard", "-"], input=source, text=True,
                                capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 2)
        self.assertIn("needs a core with an FPU", result.stderr)

    def test_table_object(self):
        source = (Path(__file__).resolve().parents[1] / "examples/tables.alloy").read_text()
        target = "thumbv8m.main-none-eabi"
        ir = self.compile("ir", target, source).stdout
        self.assertIn("@alloy.data.SQUARES = internal constant [16 x i32]", ir)
        self.assertNotRegex(ir, r"call .*@make_squares")
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "tables.o"
            self.compile("object", target, source, obj)
            self.assertIn(b"".join((i*i).to_bytes(4, "little") for i in range(16)),
                          obj.read_bytes())

    def test_ram_image(self):
        board = Path(__file__).resolve().parents[1] / "examples/frdm-mcxn947"
        with tempfile.TemporaryDirectory() as tmp:
            result = subprocess.run([board / "build.sh", compiler, tmp],
                                    check=True, capture_output=True, text=True, timeout=15)
            symbols = {name: int(address, 16) for address, _, name in
                       (line.split() for line in result.stdout.splitlines())}
            image = (Path(tmp) / "diagnostic.bin").read_bytes()
            elf = (Path(tmp) / "diagnostic.elf").read_bytes()
            self.assertEqual(int.from_bytes(image[:4], "little"), 0x30008000)
            entry = int.from_bytes(image[4:8], "little")
            self.assertEqual(entry, symbols["Reset_Handler"] | 1)
            self.assertEqual(entry, int.from_bytes(elf[24:28], "little"))
            self.assertLessEqual(len(image), 0x7000)
            self.assertGreaterEqual(symbols["alloy_status"], 0x30000000 + len(image))
            self.assertLess(symbols["alloy_status"], 0x30007000)
            self.assertIn("finished", symbols)
            self.assertNotIn("mailbox", symbols)
            subprocess.run([compiler, "test", board / "diagnostic.alloy"], check=True, timeout=15)

    def test_volatile(self):
        target = "thumbv8m.main-none-eabi"
        ir = self.compile("ir", target, """
            f :: (p: *mut u32) { #unsafe { volatile_store(p, volatile_load(p)); } }
        """).stdout
        self.assertIn("load volatile i32", ir)
        self.assertIn("store volatile i32", ir)
        self.assertIn("requires #unsafe", self.compile("check", target,
            "f :: (p: *u32) { volatile_load(p); }", status=1).stderr)
        self.assertIn("writable", self.compile("check", target,
            "f :: (p: *u32) { #unsafe volatile_store(p, 1); }", status=1).stderr)

    def test_unknown(self):
        self.assertIn("unknown target", self.compile("check", "unknown", sample, status=2).stderr)


if __name__ == "__main__":
    unittest.main()
