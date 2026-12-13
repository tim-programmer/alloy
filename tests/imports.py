from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
example = Path(__file__).resolve().parents[1] / "examples/interop"


class Imports(unittest.TestCase):
    def invoke(self, *args, status=0):
        result = subprocess.run([compiler, *args], text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, status, result)
        return result.stdout if not status else result.stderr

    def test_c(self):
        main = example / "main.alloy"
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "test"
            self.invoke("build", main, out, example / "sensor.c")
            subprocess.run([out], timeout=5, check=True)
            for target in ("thumbv7em-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                self.invoke("object", "--target=" + target, main, out)
                self.assertIn(b"calibrate", out.read_bytes())
            self.assertIn("i16 signext", self.invoke("ir", main))
            self.assertIn("PASS computed", self.invoke("test", main))

    def test_imports(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            main = root / "main.alloy"
            lib = root / "module.alloy"
            main.write_text('#import "module.alloy"; #import "./module.alloy";')
            lib.write_text('#test once :: () { #assert(true); }')
            self.assertEqual(self.invoke("test", main).count("PASS once"), 1)
            lib.write_text('#import "main.alloy";')
            self.assertIn("cyclic import", self.invoke("check", main, status=1))
            lib.write_text("bad :: () { missing; }")
            self.assertIn("module.alloy:1:", self.invoke("check", main, status=1))
            main.write_text('#c_import "api.h"; f :: () { bump(1); }')
            header = root / "api.h"
            header.write_text("int bump(int);")
            self.assertIn("requires #unsafe", self.invoke("check", main, status=1))
            header.write_text("int bump(int, ...);")
            self.assertIn("unsupported C prototype", self.invoke("check", main, status=1))
            header.write_text("void bump(int *p);")
            main.write_text('#c_import "api.h"; f :: () { x:=1; #unsafe bump(&x); }')
            self.assertIn("expected *mut", self.invoke("check", main, status=1))


if __name__ == "__main__":
    unittest.main()
