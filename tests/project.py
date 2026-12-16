"""Native project driver, publication and embedded link integration."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33 = "thumbv8m.main-none-eabi"


class Project(unittest.TestCase):
    @staticmethod
    def settle():
        """The cache keeps no results of inputs that changed just before a build."""
        time.sleep(0.01)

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
        for target in ["riscv32-unknown-elf", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi"]:
            self.invoke(target=target)
            self.assertTrue((self.dest / target / "embedded.o").is_file())
        # Every instruction exists on a Cortex-M0+, helpers included.
        elf = self.dest / "thumbv6m-none-eabi/m0plus.elf"
        self.assertEqual(subprocess.check_output(["llvm-nm", "-u", elf]), b"")
        code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=cortex-m0plus", elf], text=True)
        self.assertIn(" T __aeabi_uidiv\n", subprocess.check_output(["llvm-nm", elf], text=True))
        self.assertNotIn("<unknown>", code)

    def test_host_object(self):
        """build_object makes a position-independent object on the host, from the cache the second time."""
        (self.root / "lib.alloy").write_text(
            "TABLE: [2]u32 = [3, 4];\n#export lookup :: (i: u32) -> u32 { return TABLE[i]; }\n")
        self.plan.write_text('#run { build_object("lib.alloy", "lib.o"); }')
        args = [compiler, "project", "--explain-cache", self.plan]
        self.settle()
        result = subprocess.run(args, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result)
        self.assertIn("cache miss object lib.alloy", result.stdout)
        if sys.platform == "win32":
            # A DLL exports only what is marked for it, so read the object.
            self.assertIn(" T lookup", subprocess.check_output(["llvm-nm", self.dest / "host/lib.o"], text=True))
        else:
            library = self.root / "liblookup.so"
            subprocess.run(["clang", "-shared", self.dest / "host/lib.o", "-o", library], check=True, timeout=30)
            self.assertIn("T lookup", subprocess.check_output(["nm", "-D", library], text=True))
        result = subprocess.run(args, text=True, capture_output=True, timeout=60)
        self.assertIn("cache hit  object lib.alloy", result.stdout)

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
                          "from_a :: () -> u32; }\n#export offset :: () -> u32 { return 7; }\n"
                          "#export firmware :: (status: &mut u32) { #unsafe volatile_store(&mut *status, "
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

    def modules(self, target=m33, inputs="", error=None, args=()):
        """Builds main.alloy as firmware. Returns what was printed and the addresses of the symbols."""
        board = repo / "examples" / ("frdm-mcxn947" if target == m33 else "cortex-m0plus")
        start, script = ("blink_start.S", "blink.ld") if target == m33 else ("start.S", "m0plus.ld")
        shutil.copy(board / start, self.root / "start.S")
        shutil.copy(board / script, self.root / "image.ld")
        self.plan.write_text(f'#run {{ build_firmware("main.alloy", "image", "start.S", "image.ld"{inputs}); }}')
        self.settle()
        result = subprocess.run([compiler, "project", "--target=" + target, "--explain-cache", *args, self.plan],
                                text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
            return result.stderr, {}
        lines = subprocess.check_output(["llvm-nm", self.dest / target / "image.elf"], text=True).splitlines()
        # The linker drops what it does not need, so a second copy would be an error.
        return result.stdout, {line.split()[-1]: line.split()[0] for line in lines}

    def test_firmware_modules(self):
        """Modules imported by name are compiled and linked, each of them once."""
        files = {
            "main.alloy": '#import limits;\n#import uart;\n#import "drivers/led.alloy" as led;\n#import "shared.alloy";\n'
                          "#import shared as again;\n#export firmware :: (status: &mut u32) {\n"
                          "    #unsafe volatile_store(&mut *status, uart.send(limits.TOP) + led.toggle() + part());\n}\n",
            "limits.alloy": "TOP: u32 : 9;\n",
            "shared.alloy": "#export part :: () -> u32 { return 1; }\n",
            # Found through another module, by name and by path.
            "uart.alloy": '#import "buffer.alloy";\n#import "drivers/led.alloy" as lamp;\n#import clock;\n'
                          "#c_import \"uart.h\";\n#import shared;\n#shared sent: u32 = 0;\n"
                          "#export send :: (x: u32) -> u32 {\n"
                          "    _ := atomic_add(sent, 1);\n"
                          "    return push(x) + lamp.toggle() + clock.now() + shared.part() + #unsafe uart_id();\n}\n",
            "uart.h": "unsigned uart_id(void);\n",
            "uart.c": '#include "uart.h"\nunsigned uart_id(void) { return 3; }\n',
            "buffer.alloy": "mut last: u32 = 0;\n#export push :: (x: u32) -> u32 { #unsafe { last = x; return last; } }\n",
            "clock.alloy": "#import buffer;\n#shared ticks: u32 = 0;\n"
                           "#export now :: () -> u32 { return atomic_load(ticks) + buffer.push(1); }\n"
                           "#interrupt(15) SysTick_Handler :: () { _ := atomic_add(ticks, 1); }\n"
                           "#test unused :: () { #assert(false); }\n",
            "drivers/led.alloy": "#shared state: u32 = 0;\n#export toggle :: () -> u32 { return atomic_add(state, 1); }\n"}
        (self.root / "drivers").mkdir()
        for name, text in files.items():
            (self.root / name).write_text(text)
        for target in (m33, "thumbv6m-none-eabi"):
            with self.subTest(target=target):
                if target != m33:
                    (self.root / "main.alloy").write_text(files["main.alloy"] + "#export main :: () {}\n")
                printed, symbols = self.modules(target, ', "uart.c"')
                objects = [line.split("object ")[1].split()[0] for line in printed.splitlines() if "cache miss object" in line]
                # Constants need no object. The other files are part of these.
                self.assertEqual(sorted(objects), ["clock.alloy", "led.alloy", "main.alloy", "uart.alloy"], printed)
                if target == m33:
                    for name in ("send", "toggle", "now", "push", "part", "SysTick_Handler"):
                        self.assertIn(name, symbols)
        (self.root / "main.alloy").write_text(files["main.alloy"])
        # Only a changed module is compiled again.
        (self.root / "clock.alloy").write_text(files["clock.alloy"].replace("push(1)", "push(2)"))
        printed, _ = self.modules(inputs=', "uart.c"', args=["--stack"])
        self.assertIn("cache miss object clock.alloy (clock.alloy changed)", printed)
        self.assertIn("cache hit  object led.alloy", printed)
        self.assertIn("cache part object uart.alloy (clock.alloy changed, same generated code)", printed)
        self.assertIn("cache miss link image.elf (linked input changed)", printed)
        self.assertRegex(printed, r"image +stack=\d+")
        # The vector table has the handler of the module.
        _, symbols = self.modules(inputs=', "uart.c"')
        image = (self.dest / m33 / "image.bin").read_bytes()
        self.assertEqual(int.from_bytes(image[60:64], "little") & ~1, int(symbols["SysTick_Handler"], 16) & ~1)
        # An error in a module is an error of the build, also where the program does not use it.
        (self.root / "clock.alloy").write_text(files["clock.alloy"] + "wrong :: () -> u32 { return nothing; }\n")
        self.modules(inputs=', "uart.c"', error="unknown name 'nothing'")

    def test_module_objects(self):
        """An object among the inputs takes the place of the module that it was built from."""
        (self.root / "angles.alloy").write_text(
            "#export twice :: (x: u32) -> u32 { return x *% 2; }\n#export half :: (x: u32) -> u32 { return x / 2; }\n")
        (self.root / "main.alloy").write_text(
            "#import angles;\n#export firmware :: (status: &mut u32) { "
            "#unsafe volatile_store(&mut *status, angles.twice(angles.half(8))); }\n")
        built = subprocess.run([compiler, "object", "--target=" + m33, self.root / "angles.alloy", self.root / "angles.o"],
                               text=True, capture_output=True, timeout=30)
        self.assertEqual(built.returncode, 0, built)
        self.modules()
        printed, _ = self.modules(inputs=', "angles.o"')
        self.assertIn("using angles.o for module angles.alloy", printed)
        # An archive adds only what is still missing.
        subprocess.run(["llvm-ar", "rc", self.root / "angles.a", self.root / "angles.o"], check=True, timeout=30)
        printed, _ = self.modules(inputs=', "angles.a"')
        self.assertNotIn("using", printed)
        # Only the linker reads bitcode.
        (self.root / "other.c").write_text("int other(void) { return 1; }\n")
        subprocess.run(["clang", "--target=" + m33, "-mcpu=cortex-m33", "-mfloat-abi=soft", "-flto", "-c",
                        self.root / "other.c", "-o", self.root / "other.o"], check=True, timeout=30)
        self.modules(inputs=', "other.o"')
        # One of its functions from elsewhere is a mistake.
        (self.root / "twice.c").write_text("unsigned twice(unsigned x) { return x; }\n")
        self.modules(inputs=', "twice.c"', error="duplicate symbol: twice")
        subprocess.run(["clang", "--target=" + m33, "-mcpu=cortex-m33", "-mfloat-abi=soft", "-c", self.root / "twice.c",
                        "-o", self.root / "twice.o"], check=True, timeout=30)
        self.modules(inputs=', "twice.o"', error="duplicate symbol: twice")

    def test_host_modules(self):
        """A host program is linked with its modules, and with C code that calls them."""
        (self.root / "angles.alloy").write_text(
            "#import units;\nmut calls: i32 = 0;\n"
            "#export twice :: (x: i32) -> i32 { #unsafe { calls += 1; } return x * units.two(); }\n"
            "#export count :: () -> i32 { return #unsafe calls; }\n#test unused :: () { #assert(false); }\n")
        (self.root / "units.alloy").write_text("#export two :: () -> i32 { return 2; }\n")
        (self.root / "names.alloy").write_text("OFFSET: i32 : 4;\n")
        (self.root / "main.alloy").write_text(
            "#import angles;\n#import names;\n#foreign \"C\" { from_c :: () -> i32; }\n"
            "#export main :: () -> i32 { return angles.twice(names.OFFSET) + #unsafe from_c() + angles.count() - 16; }\n")
        (self.root / "part.c").write_text("int twice(int x);\nint from_c(void) { return twice(3); }\n")
        step = 'build_exe("main.alloy", "app", "part.c"'
        for level in ("-O0", "-O2"):
            self.plan.write_text("#run { " + step + '); build_exe("main.alloy", "second", "part.c"); }')
            result = subprocess.run([compiler, "project", level, "-g", "--explain-cache", self.plan], text=True,
                                    capture_output=True, timeout=60)
            self.assertEqual(result.returncode, 0, result)
            for name in ("angles", "units"):
                self.assertIn(f"object {name}.alloy", result.stdout)
            self.assertNotIn("object names.alloy", result.stdout)
            for name in ("app", "second"):
                self.assertEqual(subprocess.run([self.dest / "host" / name], timeout=10).returncode, 0)
        # An object that was built before takes the place of a module.
        built = subprocess.run([compiler, "object", self.root / "angles.alloy", self.root / "angles.o"], text=True,
                               capture_output=True, timeout=30)
        self.assertEqual(built.returncode, 0, built)
        self.assertIn("using angles.o for module angles.alloy", self.invoke(step + ', "angles.o");'))
        subprocess.run([self.dest / "host/app"], check=True, timeout=10)
        (self.root / "angles.alloy").write_text("#export twice :: (x: i32) -> i32 { return nothing; }\n")
        self.invoke(step + ");", error="unknown name 'nothing'")
        (self.root / "main.alloy").write_text('#import "units.alloy";\n#import angles;\n#export main :: () -> i32 { return 0; }\n')
        (self.root / "angles.alloy").write_text('#import "units.alloy";\n#export twice :: (x: i32) -> i32 { return x; }\n')
        self.invoke(step + ");", error="units.alloy would be compiled into the objects of both")

    def test_shared_files(self):
        """Two objects cannot both have the variables or functions of a file."""
        main = '#import "timer.alloy";\n#import uart;\n#export firmware :: (status: &mut u32) { uart.send(); }\n'
        (self.root / "uart.alloy").write_text('#import "timer.alloy";\n#export send :: () {}\n')
        message = ("timer.alloy would be compiled into the objects of both main.alloy and uart.alloy, each with its own "
                   "functions and variables. Import it by name in one of them")
        for owned in ("mut n: u32 = 0;", "#shared n: u32 = 0;", "#protected n: u32 = 0;", "#event n;",
                      "#export n :: () {}", "#interrupt(15) SysTick_Handler :: () {}"):
            with self.subTest(owned=owned):
                (self.root / "timer.alloy").write_text(owned + "\n")
                (self.root / "main.alloy").write_text(main)
                self.modules(error=message)
                (self.root / "main.alloy").write_text(main.replace('"timer.alloy"', "timer"))
                self.modules()
        # Constants, types and private functions can be in both.
        (self.root / "timer.h").write_text("#define N 1\n")
        (self.root / "timer.alloy").write_text("#c_import \"timer.h\";\n#export N: u32 : 1;\nT :: struct { x: u32; }\nf :: () -> u32 { return N; }\n")
        (self.root / "main.alloy").write_text(main)
        self.modules()

    def test_runtime(self):
        """Helpers of compiler-rt join an image if its code needs them."""
        (self.root / "main.alloy").write_text(
            "average :: (total: u64, count: u64) -> u64 { return total / count; }\n"
            "half :: (x: f32) -> f32 { return x * 0.5f; }\n"
            "#export firmware :: (status: &mut u32) {\n"
            "    seen := #unsafe volatile_load(&*status);\n"
            "    if (half(widen(f32, narrow(u16, seen & 0xFF))) > 1.0f) {\n"
            "        #unsafe volatile_store(&mut *status, narrow(u32, average(widen(u64, seen) * 1000, widen(u64, seen) + 3)));\n"
            "    }\n}\n")
        board = repo / "examples/frdm-mcxn947"
        shutil.copy(board / "blink_start.S", self.root / "start.S")
        shutil.copy(board / "blink.ld", self.root / "image.ld")
        self.plan.write_text('#run { build_firmware("main.alloy", "image", "start.S", "image.ld"); }')
        args = [compiler, "project", "--target=" + m33, "--stack", "--explain-cache", self.plan]
        self.settle()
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
        # The other ABI has its own folder and cached results, and the FPU
        # does the work of the helpers.
        hard = args[:2] + ["--float-abi=hard"] + args[2:]
        result = subprocess.run(hard, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result)
        for step in ("object main.alloy", "runtime compiler-rt", "link image.elf"):
            self.assertIn("cache miss " + step, result.stdout)
        elf = self.dest / (m33 + "-hard") / "image.elf"
        code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=cortex-m33", elf], text=True)
        self.assertIn("vmul.f32", code)
        symbols = subprocess.check_output(["llvm-nm", elf], text=True)
        self.assertIn(" T __aeabi_uldivmod\n", symbols)
        self.assertNotIn("__aeabi_fmul", symbols)
        report = json.loads(elf.with_suffix(".resources.json").read_text())
        self.assertEqual(report["exception_frame"], 108)
        result = subprocess.run(args, text=True, capture_output=True, timeout=60)
        self.assertNotIn("cache miss", result.stdout)
        # With the helpers of its own ABI, so without FPU instructions.
        self.assertIn("exception 36 >", result.stdout)
        # The same archive every time.
        archives = [self.root / "a.a", self.root / "b.a"]
        for archive in archives:
            subprocess.run([compiler, "runtime", "--target=" + m33, "--float-abi=hard", archive], check=True)
        self.assertEqual(archives[0].read_bytes(), archives[1].read_bytes())

    def test_cpu(self):
        """Each core has its own folder, cached results and runtime helpers, and build scripts see it."""
        (self.root / "main.alloy").write_text(
            "mac :: (a: []i16, b: []i16) -> i32 {\n    mut acc: i32 = 0;\n"
            "    for (i in 0..a.len) { if (i < b.len) { acc += widen(i32, a[i]) * widen(i32, b[i]); } }\n"
            "    return acc;\n}\n"
            "// Never runs: the image only has to keep mac.\n"
            "#export firmware :: (a: []i16, b: []i16) -> i32 { return mac(a, b); }\n")
        board = repo / "examples/frdm-mcxn947"
        shutil.copy(board / "blink_start.S", self.root / "start.S")
        shutil.copy(board / "blink.ld", self.root / "image.ld")
        self.plan.write_text('#run { #print(cpu()); build_firmware("main.alloy", "image", "start.S", "image.ld"); }')
        def build(*options):
            self.settle()
            result = subprocess.run([compiler, "project", "--explain-cache", *options, self.plan], text=True,
                                    capture_output=True, timeout=120)
            self.assertEqual(result.returncode, 0, result)
            return result.stdout + result.stderr
        def dsp(folder):
            code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=cortex-m33", "--mattr=-dsp",
                                            self.dest / folder / "image.elf"], text=True)
            return "<unknown>" in code
        out = build("--target=" + m33)
        self.assertIn("cortex-m33+nodsp", out)
        self.assertFalse(dsp(m33))
        out = build("--target=" + m33, "--cpu=cortex-m33")
        self.assertIn("cache miss runtime compiler-rt", out)
        self.assertTrue(dsp(m33 + "-cortex-m33"))
        out = build("--target=" + m33, "--cpu=cortex-m33+nodsp")
        self.assertNotIn("cache miss", out)
        # The board has the core with DSP.
        out = build("--board=frdm-mcxn947")
        self.assertIn("cortex-m33\n", out)
        self.assertTrue(dsp("frdm-mcxn947"))
        build("--board=frdm-mcxn947", "--cpu=cortex-m33+nodsp")
        self.assertFalse(dsp("frdm-mcxn947-cortex-m33+nodsp"))
        # So does each level of critical sections.
        build("--target=" + m33, "--basepri=0x20")
        self.assertTrue((self.dest / (m33 + "-basepri32") / "image.elf").exists())

    def test_float_abi(self):
        """Build scripts can choose by the float ABI."""
        self.plan.write_text('#run { if (float_abi() == "hard") { build_object("main.alloy", "hard.o"); } '
                             'else { build_object("main.alloy", "soft.o"); } }')
        (self.root / "main.alloy").write_text("half :: (x: f32) -> f32 { return x * 0.5f; }\n")
        for abi in ("soft", "hard"):
            subprocess.run([compiler, "project", "--target=" + m33, "--float-abi=" + abi, self.plan],
                           check=True, capture_output=True, timeout=60)
            folder = self.dest / (m33 + ("-hard" if abi == "hard" else ""))
            self.assertEqual([p.name for p in folder.iterdir() if p.suffix == ".o"], [abi + ".o"])
        result = subprocess.run([compiler, "project", "--float-abi=hard", self.plan], text=True,
                                capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 2, result)
        self.assertIn("needs a core with an FPU", result.stderr)

    def test_emulated_cores(self):
        """Division, 64-bit and floating point and atomics on emulated Cortex-M0, M3 and M23 cores."""
        try:
            from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS
            from unicorn.arm_const import (UC_ARM_REG_PC, UC_ARM_REG_SP, UC_CPU_ARM_CORTEX_M0,
                                           UC_CPU_ARM_CORTEX_M3, UC_CPU_ARM_CORTEX_M33)
        except ImportError:
            self.skipTest("install unicorn to emulate Cortex-M cores")
        example = repo / "examples/cortex-m0plus"
        for name in ("start.S", "m0plus.ld"):
            shutil.copy(example / name, self.root / name)
        results = ["quotient", "remainder", "wide", "signed", "float", "atomic", "saturated", "wrapped", "done"]
        # Results go to the end of RAM through volatile stores, which the
        # optimizer keeps.
        (self.root / "main.alloy").write_text(
            "".join(f"#register(rw, {0x20001000 + 4 * i:#x}) {name.upper()}: u32;\n"
                    for i, name in enumerate(results)) +
            "#shared counter: u32 = 0;\n"
            "unknown :: (v: u32) -> u32 {\n    x := v;\n    return #unsafe volatile_load(&x);\n}\n"
            "#export firmware :: () {\n    #unsafe {\n"
            "    reg_store(QUOTIENT, unknown(1000003) / unknown(7));\n"
            "    reg_store(REMAINDER, unknown(1000003) % unknown(7));\n"
            "    big := widen(u64, unknown(0xFFFFFFFF)) * 1000003;\n"
            "    reg_store(WIDE, narrow(u32, big / widen(u64, unknown(0xFFFFF))));\n"
            "    q := -widen(i32, narrow(u16, unknown(50000))) / widen(i32, narrow(u16, unknown(7)));\n"
            "    reg_store(SIGNED, narrow(u32, -q));\n"
            "    y := widen(f64, widen(f32, narrow(u16, unknown(3)))) * 0.5 + 0.25;\n"
            "    if (y > 1.74 && y < 1.76) { reg_store(FLOAT, 1); }\n"
            "    atomic_add(counter, unknown(40));\n"
            "    _ := atomic_exchange(counter, atomic_load(counter) + 2);\n"
            "    reg_store(ATOMIC, atomic_load(counter));\n"
            "    s := widen(i64, unknown(0x7FFFFFFF)) *| widen(i64, unknown(0x7FFFFFFF)) *| 4;\n"
            "    m := widen(i64, unknown(5)) -| 0x7FFFFFFFFFFFFFFF -| 10;\n"
            "    if (s == 0x7FFFFFFFFFFFFFFF && m == -0x7FFFFFFFFFFFFFFF - 1 &&\n"
            "        unknown(0xFFFFFFF0) +| unknown(0x100) == 0xFFFFFFFF) { reg_store(SATURATED, 1); }\n"
            "    w := widen(u64, unknown(0xFFFFFFFF)) *% widen(u64, unknown(0xFFFFFFFF)) +% 0xFFFFFFFF;\n"
            "    reg_store(WRAPPED, narrow(u32, w >> 32) +% narrow(u32, w & 0xFFFFFFFF));\n"
            "    reg_store(DONE, 1);\n    }\n}\n")
        for target, model, cpu in (("thumbv6m-none-eabi", UC_CPU_ARM_CORTEX_M0, "cortex-m0plus"),
                                   ("thumbv7m-none-eabi", UC_CPU_ARM_CORTEX_M3, "cortex-m3"),
                                   # Unicorn has no Cortex-M23, whose instructions the M33 also has.
                                   ("thumbv8m.base-none-eabi", UC_CPU_ARM_CORTEX_M33, "cortex-m23")):
            with self.subTest(target=target):
                self.emulate(target, model, cpu, results, Uc, UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS,
                             UC_ARM_REG_PC, UC_ARM_REG_SP)

    def emulate(self, target, model, core, results, Uc, arch, mode, pc, sp):
        self.invoke('build_firmware("main.alloy", "image", "start.S", "m0plus.ld");', target=target)
        elf = self.dest / target / "image.elf"
        code = subprocess.check_output(["llvm-objdump", "-d", "--mcpu=" + core, elf], text=True)
        self.assertNotIn("<unknown>", code)
        # Only the Cortex-M0 lacks a divide instruction.
        self.assertEqual("<__aeabi_uidiv>:" in code or " T __aeabi_uidiv" in
                         subprocess.check_output(["llvm-nm", elf], text=True), target == "thumbv6m-none-eabi")
        flash = elf.with_suffix(".bin").read_bytes()
        cpu = Uc(arch, mode)
        cpu.ctl_set_cpu_model(model)
        cpu.mem_map(0, 64 * 1024)
        cpu.mem_map(0x20000000, 8 * 1024)
        cpu.mem_write(0, flash)
        cpu.reg_write(sp, int.from_bytes(flash[:4], "little"))
        def word(name):
            return int.from_bytes(cpu.mem_read(0x20001000 + 4 * results.index(name), 4), "little")
        start = int.from_bytes(flash[4:8], "little")
        for _ in range(100):
            cpu.emu_start(start, 0xFFFFFFFF, count=1000)
            start = cpu.reg_read(pc) | 1
            if word("done"):
                break
        self.assertEqual([word(name) for name in results],
                         [142857, 4, 0xFFFFFFFF * 1000003 // 0xFFFFF, 50000 // 7, 1, 42, 1,
                          0xFFFFFFFF, 1])

    def test_validation(self):
        for body, reason in [
            ('build_exe("math.alloy","../outside");', "artifact name"),
            ('build_test("missing.alloy");', "missing project input"),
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
