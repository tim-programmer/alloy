"""Native project driver, publication and embedded link integration."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33 = "thumbv8m.main-none-eabi"


class Project(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="alloy project ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.plan = self.root / "build.alloy"
        self.dest = self.root / "build/alloy"
        shutil.copy(repo / "examples/math.alloy", self.root / "math.alloy")

    def invoke(self, code=None, target=None, error=None):
        if code is not None:
            self.plan.write_text("#run { " + code + " }")
        args = [compiler, "project"]
        if target:
            args.extend(["--target=" + target, self.plan])
        result = subprocess.run(args, cwd=self.root if not target else repo,
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def test_project(self):
        shutil.copy(repo / "build.alloy", self.plan)
        shutil.copytree(repo / "examples", self.root / "examples")
        shutil.copytree(repo / "std", self.root / "std")
        self.assertIn("PASS reflection", self.invoke())
        subprocess.run([self.dest / "host/sensor"], check=True, timeout=5)
        self.assertIn("PASS heartbeat", self.invoke(target=m33))
        for name in ["blink", "diagnostic"]:
            elf = self.dest / m33 / (name + ".elf")
            self.assertEqual(subprocess.check_output(["llvm-nm", "-u", elf]), b"")
            image = elf.with_suffix(".bin").read_bytes()
            self.assertEqual(int.from_bytes(image[:4], "little"), 0x30008000)
        for target in ["riscv32-unknown-elf", "thumbv7em-none-eabi"]:
            self.invoke(target=target)
            self.assertTrue((self.dest / target / "embedded.o").is_file())

    def test_failure_preserves_outputs(self):
        (self.root / "bad.alloy").write_text("#test bad :: () { #assert(false); }")
        cmd = 'build_exe("math.alloy", "hello world");'
        self.invoke(cmd)
        binary = self.dest / "host/hello world"
        binary.write_text("previous")
        self.invoke(cmd + 'build_test("bad.alloy");', error="assertion failed")
        self.assertEqual(binary.read_text(), "previous")
        self.assertFalse(list(binary.parent.glob(".stage*")))
        self.invoke(cmd)
        subprocess.run([binary], check=True, timeout=5)

    def test_validation(self):
        for body, reason in [
            ('build_exe("math.alloy","../outside");', "artifact name"),
            ('build_test("missing.alloy");', "missing project input"),
            ('build_object("math.alloy","math.o");', "embedded target"),
            ('build_exe("math.alloy","x");' * 2, "duplicate project output"),
            ('build_check("math.alloy"); #error("cancelled");', "cancelled"),
            ('run("anything");', "unknown project action"),
            ('build_firmware("math.alloy");', "embedded target"),
            ("", "no actions")]:
            with self.subTest(body=body):
                self.invoke(body, error=reason)
        self.assertFalse(self.dest.exists())
        self.plan.write_text('#run { build_test("math.alloy"); }')
        check = subprocess.run([compiler, "check", self.plan], capture_output=True,
                               text=True, timeout=10)
        self.assertEqual(check.returncode, 1)
        self.assertIn("project action", check.stderr)


if __name__ == "__main__":
    unittest.main()
