"""Embedded primitives and board images."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
root = Path(__file__).resolve().parents[1]
m33 = "thumbv8m.main-none-eabi"


class Embedded(unittest.TestCase):
    def compile(self, source, mode="check", target=m33, error=None):
        args = [compiler, mode]
        if target:
            args.append("--target=" + target)
        result = subprocess.run([*args, "-"], input=source, text=True,
                                capture_output=True, timeout=15)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def example(self, name):
        path = root / "examples" / name
        subprocess.run([compiler, "test", path], check=True, timeout=15)
        return path.read_text()

    def test_registers(self):
        source = self.example("registers.alloy")
        ir = self.compile(source, "ir")
        self.assertIn("load volatile i32, ptr inttoptr (i32 1073745920", ir)
        self.assertIn("store volatile i16 7", ir)
        self.compile(source, "ir", None, "embedded target")
        for decl, error in [("(rw, 3) R:u32;", "aligned"),
                            ("(rw, 0x100000000) R:u8;", "32-bit"),
                            ("(bad, 4) R:u8;", "ro, wo"),
                            ("(ro, 4) R:f32;", "u8, u16")]:
            self.compile("#register" + decl, error=error)
        for body, error in [
            ("reg_load(STATUS);", "requires #unsafe"),
            ("#unsafe reg_load(COMMAND);", "write-only"),
            ("#unsafe reg_store(STATUS, 1);", "read-only"),
            ("#unsafe reg_store(COMMAND, 65536);", "out of range"),
            ("#unsafe reg_load();", "argument count"),
            ("#unsafe reg_load(1);", "register name"),
            ("r := &CONTROL;", "use reg_load"),
            ("#unsafe { r := #run reg_load(STATUS); }", "unsafe #run")]:
            self.compile(source + "f :: () {" + body + "}", error=error)


if __name__ == "__main__":
    unittest.main()
