"""Check target-dependent types, folded values and ELF machine headers."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

compiler = sys.argv.pop(1)
sample = (Path(__file__).resolve().parents[1] / "examples/embedded.alloy").read_text()


class Targets(unittest.TestCase):
    def compile(self, mode, target, source, *args, status=0):
        result = subprocess.run([compiler, mode, "--target=" + target, "-", *args],
                                input=source, text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, status, result)
        return result

    def test_targets(self):
        for target, machine in [("thumbv8m.main-none-eabi", 40), ("thumbv7em-none-eabi", 40), ("riscv32-unknown-elf", 243)]:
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

    def test_unknown(self):
        self.assertIn("unknown target", self.compile("check", "unknown", sample, status=2).stderr)


if __name__ == "__main__":
    unittest.main()
