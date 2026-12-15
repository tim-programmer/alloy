"""Native project driver, publication and embedded link integration."""
import json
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
        shutil.copytree(repo / "examples", self.root / "examples", ignore=shutil.ignore_patterns("build", "kernel"))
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

    def test_firmware_inputs(self):
        """C, assembly, objects, archives and header directories join an image."""
        (self.root / "parts").mkdir()
        (self.root / "parts/scale.h").write_text("#define SCALE 3\n")
        files = {
            "main.alloy": '#foreign "C" { scaled :: (x: u32) -> u32; from_s :: () -> u32; from_o :: () -> u32; '
                          "from_a :: () -> u32; }\noffset :: () -> u32 { return 7; }\n"
                          "firmware :: (status: &mut u32) { #unsafe volatile_store(&mut *status, "
                          "scaled(1) + from_s() + from_o() + from_a()); }",
            "scaled.c": "#include <scale.h>\nunsigned offset(void);\nint unused(void) { return missing(); }\n"
                        "unsigned scaled(unsigned x) { return x * SCALE + offset(); }\n",
            "extra.S": "#include \"scale.h\"\n.syntax unified\n.thumb\n.global from_s\n.thumb_func\nfrom_s:\n"
                       "movs r0, #SCALE\nbx lr\n",
            "object.c": "unsigned from_o(void) { return 5; }", "archive.c": "unsigned from_a(void) { return 6; }"}
        files["scaled.c"] = files["scaled.c"].replace("missing()", "0")
        for name, text in files.items():
            (self.root / name).write_text(text)
        for name in ("object", "archive"):
            subprocess.run(["clang", "--target=" + m33, "-mcpu=cortex-m33", "-mfloat-abi=soft", "-O2", "-fstack-size-section", "-c",
                            self.root / (name + ".c"), "-o", self.root / (name + ".o")], check=True)
        subprocess.run(["llvm-ar", "rc", self.root / "archive.a", self.root / "archive.o"], check=True)
        board = repo / "examples/frdm-mcxn947"
        shutil.copy(board / "blink_start.S", self.root / "start.S")
        shutil.copy(board / "blink.ld", self.root / "image.ld")
        start = 'build_firmware("main.alloy", "image", "start.S", "image.ld"'
        self.plan.write_text("#run { " + start + ', "scaled.c", "extra.S", "object.o", "archive.a", "parts"); }')
        result = subprocess.run([compiler, "project", "--target=" + m33, "--stack", self.plan], text=True,
                                capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result)
        # The bound of the C function is known.
        self.assertRegex(result.stdout, r"image +stack=\d+")
        self.assertIn("firmware", result.stdout)
        symbols = subprocess.check_output(["llvm-nm", self.dest / m33 / "image.elf"], text=True)
        for name in ("scaled", "offset", "from_s", "from_o", "from_a"):
            self.assertRegex(symbols, rf" T {name}\n")
        self.assertNotIn("unused", symbols)
        for extra, reason in [("math.alloy", "expected C, assembly"), ("image.ld", "expected C, assembly"),
                              ("none.c", "missing project input none.c"), ("archive.c", "undefined symbol: scaled")]:
            with self.subTest(extra=extra):
                self.plan.write_text("#run { " + start + f', "{extra}"); }}')
                result = subprocess.run([compiler, "project", "--target=" + m33, self.plan], text=True,
                                        capture_output=True, timeout=30)
                self.assertEqual(result.returncode, 1, result)
                self.assertIn(reason, result.stderr)

    def test_runtime(self):
        """Helpers of compiler-rt join an image if its code needs them."""
        (self.root / "main.alloy").write_text(
            "average :: (total: u64, count: u64) -> u64 { return total / count; }\n"
            "half :: (x: f32) -> f32 { return x * 0.5f; }\n"
            "firmware :: (status: &mut u32) {\n"
            "    seen := #unsafe volatile_load(&*status);\n"
            "    if (half(widen(f32, narrow(u16, seen & 0xFF))) > 1.0f) {\n"
            "        #unsafe volatile_store(&mut *status, narrow(u32, average(widen(u64, seen) * 1000, widen(u64, seen) + 3)));\n"
            "    }\n}\n")
        board = repo / "examples/frdm-mcxn947"
        shutil.copy(board / "blink_start.S", self.root / "start.S")
        shutil.copy(board / "blink.ld", self.root / "image.ld")
        self.plan.write_text('#run { build_firmware("main.alloy", "image", "start.S", "image.ld"); }')
        args = [compiler, "project", "--target=" + m33, "--stack", "--explain-cache", self.plan]
        result = subprocess.run(args, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result)
        self.assertIn("cache miss runtime compiler-rt", result.stdout)
        # Assembly helpers without loops have a known bound.
        self.assertRegex(result.stdout, r"image +stack=\d+")
        report = json.loads((self.dest / m33 / "image.resources.json").read_text())
        frames = {f["name"]: f["frame"] for f in report["functions"]}
        self.assertEqual(frames["__aeabi_uldivmod"], 24)
        symbols = subprocess.check_output(["llvm-nm", self.dest / m33 / "image.elf"], text=True)
        for name in ("__aeabi_uldivmod", "__aeabi_fmul", "__aeabi_fcmpgt"):
            self.assertRegex(symbols, rf" T {name}\n")
        self.assertNotIn("__aeabi_dmul", symbols)
        result = subprocess.run(args, text=True, capture_output=True, timeout=60)
        self.assertIn("cache hit  runtime compiler-rt", result.stdout)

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
