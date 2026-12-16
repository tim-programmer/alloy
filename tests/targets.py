"""Check target-dependent types, folded values and ELF machine headers."""
import shutil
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
        for target, machine in [("thumbv8m.main-none-eabi", 40), ("thumbv7em-none-eabi", 40), ("thumbv7m-none-eabi", 40), ("thumbv8m.base-none-eabi", 40), ("thumbv6m-none-eabi", 40), ("riscv32-unknown-elf", 243)]:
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

    def test_export(self):
        """Only exported functions, main and interrupt handlers become global symbols."""
        source = ("helper :: (x: u32) -> u32 { return x * 3; }\n"
                  "#export api :: (x: u32) -> u32 { return helper(x) + 1; }\n"
                  "#export #unsafe raw :: (p: *mut u32) { #unsafe { *p = helper(*p); } }\n"
                  "#interrupt(15) SysTick_Handler :: () {}\n"
                  "main :: () {}\n")
        with tempfile.TemporaryDirectory() as directory:
            obj = Path(directory) / "export.o"
            for level in ("-O0", "-O2"):
                with self.subTest(level=level):
                    self.compile("object", "thumbv8m.main-none-eabi", source, obj, options=[level])
                    symbols = subprocess.check_output(["llvm-nm", obj], text=True)
                    for name in ("api", "raw", "SysTick_Handler", "main"):
                        self.assertRegex(symbols, rf" T {name}\n")
                    # Private, so -O2 inlines it and leaves it out.
                    if level == "-O0":
                        self.assertRegex(symbols, r" t helper\n")
                    else:
                        self.assertNotIn("helper", symbols)
        for code, message in [("#export Point :: struct { x: u32; }", "#export requires a function"),
                              ("#export #async run :: () {}", "#export requires a function"),
                              ("#export LIMIT :: 3;", "no imported header defines a macro LIMIT"),
                              ("#export #generic(T: type) f :: (x: T) {}", "#export requires a function")]:
            with self.subTest(code=code):
                self.assertIn(message, self.compile("check", "thumbv8m.main-none-eabi", code, status=1).stderr)

    def test_stack_note(self):
        """Objects for a microcontroller leave out the note that GNU ld reads as stack permissions."""
        def sections(path):
            return subprocess.check_output(["llvm-readelf", "-S", path], text=True)
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            obj = folder / "sample.o"
            for target in ("thumbv8m.main-none-eabi", "thumbv6m-none-eabi", "riscv32-unknown-elf"):
                for options in ([], ["-g"], ["--cache-dir=" + str(folder / "cache")]):
                    with self.subTest(target=target, options=options):
                        self.compile("object", target, sample, obj, options=options)
                        text = sections(obj)
                        self.assertNotIn(".note.GNU-stack", text)
                        self.assertIn(".stack_sizes", text)
            # Programs on the computer still ask for a stack that is not
            # executable, where the computer reads ELF.
            if sys.platform != "win32":
                result = subprocess.run([compiler, "object", "-", obj], input=sample, text=True,
                                        capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 0, result)
                self.assertIn(".note.GNU-stack", sections(obj))
            archive = folder / "runtime.a"
            subprocess.run([compiler, "runtime", "--target=thumbv8m.main-none-eabi", archive],
                           check=True, timeout=120)
            self.assertNotIn(".note.GNU-stack", sections(archive))
            gcc = shutil.which("arm-none-eabi-gcc")
            if not gcc:
                return
            # GCC's own objects have no note, so GNU ld would warn of them.
            self.compile("object", "thumbv8m.main-none-eabi", sample, obj)
            main = folder / "main.c"
            main.write_text("int main(void) { return 0; }\nvoid _exit(int code) { for (;;) {} }\n")
            image = folder / "image.elf"
            result = subprocess.run([gcc, "-mcpu=cortex-m33", "-mthumb", "--specs=nosys.specs", main,
                                     obj, archive, "-o", image], text=True, capture_output=True,
                                    timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn("executable stack", result.stderr)
            self.assertNotIn("GNU_STACK", subprocess.check_output(["llvm-readelf", "-l", image], text=True))

    def test_float_abi(self):
        """--float-abi=hard passes values in FPU registers, and only cores with an FPU have it."""
        source = "#export scale :: (x: f32, y: f32) -> f32 { return x * y + 1.0f; }\n"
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

    def test_cpu(self):
        """--cpu names the exact core. Without it, code runs on every core of the family."""
        source = ("#export mac :: (a: []i16, b: []i16) -> i32 {\n    mut acc: i32 = 0;\n"
                  "    for (i in 0..a.len) { if (i < b.len) { acc += widen(i32, a[i]) * widen(i32, b[i]); } }\n"
                  "    return acc;\n}\n"
                  "#export add :: (total: u32, data: []u8) -> u32 {\n    mut sum := total;\n"
                  "    for (b in &data) { sum += widen(u32, *b); }\n    return sum;\n}\n")
        target = "thumbv8m.main-none-eabi"
        def without_dsp(path):
            code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=cortex-m33", "--mattr=-dsp", path],
                                           text=True)
            return code.count("<unknown>")
        with tempfile.TemporaryDirectory() as directory:
            obj = Path(directory) / "mac.o"
            archive = Path(directory) / "runtime.a"
            for cpu, dsp in ((None, False), ("cortex-m33+nodsp", False), ("cortex-m33", True),
                             ("cortex-m33+dsp+nofp", True)):
                with self.subTest(cpu=cpu):
                    options = ["-O2"] + (["--cpu=" + cpu] if cpu else [])
                    self.compile("object", target, source, obj, options=options)
                    self.assertEqual(without_dsp(obj) > 0, dsp)
                    subprocess.run([compiler, "runtime", "--target=" + target, *options[1:], archive], check=True,
                                   timeout=120)
                    self.assertEqual(without_dsp(archive) > 0, dsp)
            # The Cortex-M3 has no DSP extension, unlike the M4.
            for family, has_dsp in (("thumbv7m-none-eabi", False), ("thumbv7em-none-eabi", True)):
                self.compile("object", family, source, obj, options=["-O2"])
                code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=cortex-m3", obj], text=True)
                self.assertEqual("<unknown>" in code, has_dsp, family)
        for mode in ("check", "ir", "lint"):
            self.compile(mode, target, source, options=["--cpu=cortex-m35p+nodsp"])
        self.compile("check", "thumbv7em-none-eabi", source, options=["--cpu=cortex-m4+nofp"])
        # The FPU of a Cortex-M7 can do double precision.
        with tempfile.TemporaryDirectory() as directory:
            obj = Path(directory) / "wide.o"
            wide = "#export mul :: (x: f64, y: f64) -> f64 { return x * y; }\n"
            for cpu, hardware in (("cortex-m7", True), ("cortex-m7+nofp.dp", False), ("cortex-m4", False)):
                with self.subTest(cpu=cpu):
                    self.compile("object", "thumbv7em-none-eabi", wide, obj,
                                 options=["--cpu=" + cpu, "--float-abi=hard"])
                    code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=cortex-m7", obj], text=True)
                    self.assertEqual("vmul.f64\td0, d0, d1" in code, hardware)
                    self.assertEqual("__aeabi_dmul" in subprocess.check_output(["llvm-nm", "-u", obj], text=True),
                                     not hardware)
            archive = Path(directory) / "runtime.a"
            subprocess.run([compiler, "runtime", "--target=thumbv7em-none-eabi", "--cpu=cortex-m7",
                            "--float-abi=hard", archive], check=True, timeout=120)
        self.compile("check", "thumbv6m-none-eabi", source, options=["--cpu=cortex-m0"])
        for target, options, error in [
                ("thumbv8m.main-none-eabi", ["--cpu=cortex-m4"], "cortex-m4 is not a thumbv8m.main-none-eabi core"),
                ("thumbv8m.main-none-eabi", ["--cpu=cortex-m99"], "unknown core cortex-m99"),
                ("thumbv8m.main-none-eabi", ["--cpu=cortex-m33+mve"], "has no optional extension mve"),
                ("thumbv8m.main-none-eabi", ["--cpu=cortex-m33+dsp+nodsp"], "names dsp twice"),
                ("thumbv7em-none-eabi", ["--cpu=cortex-m7+nofp+fp.dp"], "cannot take away fp and keep fp.dp"),
                ("thumbv7em-none-eabi", ["--cpu=cortex-m7+nofp", "--float-abi=hard"], "needs an FPU"),
                ("thumbv8m.main-none-eabi", ["--cpu=cortex-m33+nofp", "--float-abi=hard"], "needs an FPU"),
                ("thumbv6m-none-eabi", ["--cpu=cortex-m0+nofp"], "has no optional extension nofp"),
                ("riscv32-unknown-elf", ["--cpu=cortex-m33"], "needs a Cortex-M target")]:
            with self.subTest(options=options):
                self.assertIn(error, self.compile("check", target, source, status=2, options=options).stderr)

    def test_c_types_follow_the_core(self):
        """C headers are read for the target, its core and its float ABI."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "api.h").write_text("#include <stddef.h>\nsize_t count(void);\n"
                                        "#ifdef __ARM_FEATURE_DSP\nint with_dsp(void);\n"
                                        "#else\nint without_dsp(void);\n#endif\n")
            main = root / "main.alloy"
            def check(call, *options, status=0):
                main.write_text('#c_import "api.h";\nf :: () -> usize { return #unsafe count(); }\n'
                                f"g :: () -> i32 {{ return #unsafe {call}(); }}\n")
                result = subprocess.run([compiler, "check", "--target=thumbv8m.main-none-eabi", *options, main],
                                        text=True, capture_output=True, timeout=15)
                self.assertEqual(result.returncode, status, result)
            for abi in ("soft", "hard"):
                check("without_dsp", "--float-abi=" + abi)
                check("with_dsp", "--float-abi=" + abi, "--cpu=cortex-m33")
            check("with_dsp", status=1)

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

    @unittest.skipIf(sys.platform == "win32", "runs a shell script")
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
