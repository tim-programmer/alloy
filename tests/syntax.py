"""else if, byte escapes, narrow and repeated borrows of a trait object."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
target = "--target=thumbv8m.main-none-eabi"
DEVICE = """#trait Device { next :: (d: &mut Self) -> u32; }
C :: struct { n: u32; } c_next :: (c: &mut C) -> u32 { return c.n; } #impl Device for C { next = c_next; }
both :: (a: &mut dyn Device, b: &mut dyn Device) {} use :: (d: &mut dyn Device) {} look :: (d: &dyn Device) {}
"""
conflict = "access conflicts with an active borrow"
only = "a trait object can only be borrowed again"
digits = r"\x needs two hexadecimal digits"
rejected = {
    "two at once": ("both(&mut *d, &mut *d);", conflict),
    "original while lent": ("a := &mut *d; d.next(); a.next();", conflict),
    "original moved while lent": ("a := &mut *d; use(d); a.next();", conflict),
    "exclusive while shared": ("a := &*d; use(&mut *d); look(a);", conflict),
    "after a move": ("use(d); use(&mut *d);", "use of moved value"),
    "value": ("x := *d;", only),
    "call": ("(*d).next();", only),
    "assignment": ("*d = *d;", only),
}
length = "array length requires a constant integer expression"
sources = {
    "shared to exclusive": (DEVICE + "f :: (d: &dyn Device) { use(&mut *d); }", "cannot modify an immutable location"),
    "no digits": (r'X :: "\x";', digits),
    "one digit": (r'X :: "\x4";', digits),
    "wrong digit": (r'X :: "\x4g";', digits),
    "unterminated": (r'X :: "\x41;', "unterminated string"),
    "missing else": ("f :: (a: bool) -> u32 { if (a) { return 1; } else if (!a) { return 2; } }",
                     "not all paths return a value"),
    "condition": ("f :: (a: bool) { if (a) {} else if (1) {} }", "expected bool, found i32"),
    "else while": ("f :: (a: bool) { if (a) {} else while (a) {} }", "expected '{'"),
    "long chain": ("f :: (a: bool) { if (a) {}" + " else if (a) {}" * 400 + " }", "nesting limit exceeded"),
    "narrow to wider": ("f :: (x: u32) -> u64 { return narrow(u64, x); }", "without widening"),
    "narrow to unsigned": ("f :: (x: i32) -> u8 { return narrow(u8, x); }", "between signed and unsigned"),
    "narrow signed to wider": ("f :: (x: i32) -> i64 { return narrow(i64, x); }", "without widening"),
    "widen signed to narrower": ("f :: (x: i32) -> i16 { return widen(i16, x); }", "without narrowing"),
    "widen to signed": ("f :: (x: u8) -> i32 { return widen(i32, x); }", "between signed and unsigned"),
    "length in a circle": ("A :: B; B :: A; f :: (x: [A]u8) {}", length),
    "growing circle": ("A :: B + B; B :: A + A; f :: (x: [A]u8) {}", length),
    "negative length": ("A :: 3; f :: (x: [A - 4]u8) {}", length),
    "length too large": ("f :: (x: [0xFFFFFFFFFFFFFFFF + 1]u8) {}", length),
    "shifted out": ("f :: (x: [3 << 63]u8) {}", length),
    "length by zero": ("f :: (x: [1 / 0]u8) {}", length),
    "length from a call": ("g :: () -> i32 { return 1; } f :: (x: [g() * 2]u8) {}", length),
    "length from a variable": ("f :: (n: usize) { x: [n * 2]u8 = [0; 4]; }", length),
    "shadowed constant": ("N :: 2; f :: (N: usize) { x: [N * 2]u8 = [0; 4]; }", length),
    "wrong computed length": ("N :: 2; f :: () { x: [N * 2]u8 = [0; N * 3]; }", "expected [4]u8, found [6]u8"),
    "computed index": ("N :: 2; f :: (x: [N * 2]u8) -> u8 { return x[N * 2]; }", "array index out of bounds"),
    "unstable constant": ("N: u8 : 200 + 100; f :: (x: [N]u8) {}", "integer overflow"),
    "widen float": ("f :: (x: f32) -> i64 { return widen(i64, x); }", "requires integers"),
    "narrow signed at compile time": ("X :: #run narrow(i8, f()); f :: () -> i32 { return -129; }",
                                      "value does not fit in narrower type"),
    "narrow at compile time": ("X :: #run narrow(u8, f()); f :: () -> u32 { return 256; }",
                               "value does not fit in narrower type"),
}


class Syntax(unittest.TestCase):
    def run_tool(self, *args, text=None, code=0):
        result = subprocess.run([compiler, *args], input=text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result.stdout + result.stderr

    def test_values(self):
        self.assertIn("4 passed, 0 failed", self.run_tool("test", repo / "tests/syntax.alloy"))

    def test_lengths(self):
        self.assertIn("1 passed, 0 failed", self.run_tool("test", repo / "tests/lengths.alloy"))
        # A length must fit the target.
        source = "f :: (x: &[1 << 32]u8) {}"
        self.run_tool("check", "-", text=source)
        self.assertIn("exceeds target usize", self.run_tool("check", target, "-", text=source, code=1))

    def test_rejected(self):
        cases = {name: (DEVICE + "f :: (d: &mut dyn Device) { " + body + " }", error)
                 for name, (body, error) in rejected.items()} | sources
        for name, (source, error) in cases.items():
            with self.subTest(name):
                self.assertIn(error, self.run_tool("check", "-", text=source, code=1))

    def test_narrow_traps(self):
        for value, code in ((255, 0), (256, 1), (0xFFFFFFFF, 1)):
            source = f"#test t :: () {{ x: u32 = {value}; #assert(narrow(u8, x) == 255); }}"
            output = self.run_tool("test", "-", text=source, code=code)
            self.assertEqual("value does not fit in narrower type" in output, code == 1)
        for value, code in ((127, 0), (128, 1), (-128, 0), (-129, 1), (-2147483648, 1)):
            source = f"#test t :: () {{ x: i32 = {value}; #assert(widen(i32, narrow(i8, x)) == x); }}"
            output = self.run_tool("test", "-", text=source, code=code)
            self.assertEqual("value does not fit in narrower type" in output, code == 1)
        # usize has the width of the target.
        source = "f :: (x: u64) -> usize { return narrow(usize, x); }"
        self.assertNotIn("icmp", self.run_tool("ir", "-", text=source))
        self.assertIn("icmp ugt i64", self.run_tool("ir", target, "-", text=source))

    def test_signed(self):
        """The sign survives at run time, at compile time and on the target."""
        source = """
            wide :: (x: i8) -> i64 { return widen(i64, x); }
            AT_BUILD: i64 : #run wide(-5);
            LOW: i8 : #run narrow(i8, widen(i32, narrow(i16, AT_BUILD)));
            same :: (x: i32) -> i32 { return widen(i32, narrow(i32, x)); }
            size :: (x: i32) -> isize { return widen(isize, x); }
            #test t :: () {
                #assert(wide(-5) == -5 && wide(127) == 127 && AT_BUILD == -5 && LOW == -5);
                #assert(same(-7) == -7 && size(-7) == -7);
            }
        """
        self.assertIn("1 passed", self.run_tool("test", "-", text=source))
        self.assertIn("sext i8", self.run_tool("ir", target, "-", text=source))

    def test_low_byte(self):
        """The check of a masked value disappears."""
        source = f'#import "{repo}/std/bits.alloy"; f :: (x: u32) -> u8 {{ return low_byte(x); }}'
        with tempfile.TemporaryDirectory() as tmp:
            for level in ("-O1", "-O2", "-Os", "-Oz"):
                self.run_tool("object", level, target, "-", Path(tmp) / "a.o", text=source)
                code = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", Path(tmp) / "a.o"], text=True)
                body = code.split("<f>:")[1].split("<")[0]
                self.assertEqual(re.findall(r":\s+(\w+)", body), ["uxtb", "bx"], (level, code))

    def test_generated_source(self):
        """Bytes that are no text are escaped again when inserted."""
        source = r'#run { #insert "X: []u8 : " + quote("\xA5\x01") + ";"; }'
        self.assertIn(r'"\xa5\x01"', self.run_tool("expand", "-", text=source))


if __name__ == "__main__":
    unittest.main()
