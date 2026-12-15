"""Hardware abstraction layer: host model, misuse and generated code."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
board = repo / "examples/frdm-mcxn947"
target = "--target=thumbv8m.main-none-eabi"
sys.path.insert(0, str(repo / "examples/hal/compare"))
sys.dont_write_bytecode = True
import compare  # noqa: E402

misuse = {
    "use after close": ("f :: (led: RedLed) { mut l := led; led_close(l); led_high(&mut l); }",
                        "use of moved value"),
    "double close": ("f :: (u: BoardUart) { uart_close(u); uart_close(u); }", "use of moved value"),
    "close in a loop": ("f :: (l: RedLed) { mut i := 0; while (i < 2) { led_close(l); i += 1; } }",
                        "use of moved value"),
    "copy": ("f :: (led: RedLed) { a := led; b := led; }", "use of moved value"),
    "forged handle": ("f :: () { l := RedLed.{}; }", "opaque outside its module"),
    "forged clocks": ("f :: () { c := BoardClocks.{}; }", "opaque outside its module"),
    "no clocks": ("f :: () { l := led_open(); }", "expected 1 argument"),
    "shared handle": ("f :: (l: &RedLed) { led_high(l); }", "expected &mut RedLed"),
    "close borrowed": ("f :: (l: &mut RedLed) { led_close(*l); }", "cannot move out of"),
    "two users": ("g :: (a: &mut RedLed, b: &mut RedLed) {}\n"
                  "f :: (led: RedLed) { mut l := led; g(&mut l, &mut l); }", "active borrow"),
    "wrong device": ('f :: (l: &mut RedLed) { n := serial_write(l, "x", 0); }',
                     "does not implement 'SerialPort'"),
    "read write-only": ("f :: () -> u32 { return #unsafe reg_load(GPIO0_PSOR); }",
                        "cannot read a write-only register"),
    "write read-only": ("f :: () { #unsafe reg_store(LPUART4_STAT, 1); }",
                        "cannot write a read-only register"),
    "read clear name": ("f :: () -> u32 { return #unsafe reg_load(LPUART4_STAT_CLEAR); }",
                        "cannot read a write-only register"),
    "wrong width": ("f :: (b: u8) { #unsafe reg_store(GPIO0_PSOR, b); }", "expected u32"),
    "unmarked access": ("f :: () { reg_store(GPIO0_PSOR, 1); }", "register access requires #unsafe"),
    "unmarked setup": ("f :: () { led_configure(); }", "call requires #unsafe"),
}


class Hal(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def run_compiler(self, *args, code=0):
        result = subprocess.run([compiler, *args], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, code, result)
        return result.stdout if code == 0 else result.stderr

    def test_host(self):
        for path, count in [(repo / "examples/hal/sim.alloy", 5), (board / "hal.alloy", 4)]:
            self.assertIn(f"{count} passed, 0 failed", self.run_compiler("test", path))

    def test_misuse(self):
        entry = self.root / "misuse.alloy"
        head = f'#import "{board.as_posix()}/hal.alloy";\n'
        entry.write_text(head + "f :: (led: RedLed) { mut l := led; led_high(&mut l); led_close(l); }")
        self.run_compiler("check", target, entry)
        for name, (code, error) in misuse.items():
            with self.subTest(name):
                entry.write_text(head + code)
                errors = self.run_compiler("check", target, entry, code=1)
                self.assertIn(error, errors)
                self.assertEqual(errors.count("error: "), 1, errors)

    def test_zero_cost(self):
        static, direct = compare.compare(compiler, "-O2")
        for name in ["pulse", "receive", "fault", "write"]:
            self.assertEqual(static[name], direct[name], name)
        # Same accesses as the direct version, arranged differently.
        self.assertLessEqual(compare.code_size(static["step"]), compare.code_size(direct["step"]))
        uart, pin = "0x500B40", "0x500960"
        want = {
            "pulse": [f"store32 {pin}44", f"store32 {pin}48", f"store32 {pin}4C"],
            "receive": [f"load32 {uart}14", f"load32 {uart}1C"],
            "fault": [f"load32 {uart}14", f"store32 {uart}14"],
            "step": [f"load32 {uart}14", f"load32 {uart}1C", f"store32 {pin}4C",
                     f"load32 {uart}14", f"store32 {uart}1C"]}
        found, plain = (compare.accesses(compiler, repo / f"examples/hal/compare/{n}.alloy", self.root)
                        for n in ["static", "direct"])
        for name in compare.operations:
            self.assertEqual(found[name], plain[name], name)
            self.assertEqual(found[name], want.get(name, found[name]), name)
            self.assertFalse([x for x in static[name] if re.search(r"R_ARM_THM_|\b(bl|blx)\b|\btrap\b", x)], name)

    def test_returned_options_fold(self):
        # Several returns of an Option must not leave a tag test in the caller.
        entry = self.root / "fold.alloy"
        entry.write_text("#register(ro, 0x40000000) DATA: u32;\n"
                         "pick :: (x: u32) -> Option(u32) {\n"
                         "    if (x > 9) { return .None; } return .Some(x | #unsafe reg_load(DATA)); }\n"
                         "#export use :: (x: u32, out: &mut u32) -> bool {\n"
                         "    match (pick(x)) { .Some(v) => { *out = v; return true; }, .None => { return false; }, }\n}\n"
                         "chain :: (x: u32) -> Result(u32, u8) { v := step(x)?; return .Ok(v + 1); }\n"
                         "step :: (x: u32) -> Result(u32, u8) { if (x > 9) { return .Err(3); } return .Ok(x); }\n"
                         "#test values :: () { mut v: u32 = 0; #assert(use(4, &mut v) && v == 4 && !use(10, &mut v));\n"
                         "    match (chain(4)) { .Ok(x) => { #assert(x == 5); }, .Err(e) => { #assert(false); }, }\n"
                         "    match (chain(10)) { .Ok(x) => { #assert(false); }, .Err(e) => { #assert(e == 3); }, } }\n")
        self.assertIn("1 passed, 0 failed", self.run_compiler("test", entry))
        obj = self.root / "fold.o"
        self.run_compiler("object", target, entry, obj)
        self.assertFalse([x for x in compare.functions(obj)["use"] if "trap" in x])

    def test_image(self):
        sizes, symbols = compare.link(compiler, board / "hal_echo.alloy", "-O2", self.root)
        self.assertNotRegex(symbols, r"(?i) U |vtable|malloc|alloc\b|free\b|mem(set|cpy)")
        # The only state besides the mailbox is one claim per device.
        self.assertEqual(sizes[".bss"], 4 + 3 * 4)
        self.assertNotIn(".data", sizes)
        self.assertLess(sizes[".text"], 2048)

    def test_opt_in_project(self):
        self.assertNotIn("hal", (repo / "build.alloy").read_text())
        for name in ["examples", "std"]:
            shutil.copytree(repo / name, self.root / name, ignore=shutil.ignore_patterns("build", "kernel"))
        shutil.copy(repo / "hal.build.alloy", self.root)
        project = self.root / "hal.build.alloy"
        self.assertIn("4 passed, 0 failed", self.run_compiler("project", project))
        self.run_compiler("project", target, project)
        out = self.root / "build/alloy/thumbv8m.main-none-eabi"
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["hal_echo.bin", "hal_echo.elf"])


if __name__ == "__main__":
    unittest.main()
