"""Run each semantic case through the driver, including diagnostic locations."""
from pathlib import Path
import subprocess
import sys
import unittest

compiler = sys.argv.pop(1)


class Semantics(unittest.TestCase):
    def check(self, source, error=None):
        result = subprocess.run([compiler, "check", "-"], input=source,
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, int(error is not None), result)
        self.assertEqual(result.stdout, "")
        if error is None:
            self.assertEqual(result.stderr, "")
        else:
            self.assertIn(error, result.stderr)

    def test_valid(self):
        self.check((Path(__file__).resolve().parents[1] /
                    "examples/demo.alloy").read_text())
        for source in [
            "Item :: struct { next: *Item; }",
            "read :: (a: [N]u8) -> u8 { return a[0]; } N :: 1;",
            "x := 32.0f; a: f32 = x; y: int = 12; z: i32 = y;",
            "small: i8 = -128; big: u64 = 0xffffffffffffffff; p: *void = null;",
            "a :: 3; b :: a + 2; c := b;",
            "f :: (n: u16) -> u16 { return 1 + n; }",
            # Arithmetic on literals takes the type of the other operand too.
            "f :: (n: i64) -> i32 { return wrap(i32, (1 << 62) / n); }",
            "f :: (n: i64) { x: i64 = (1 + 2) * n; y := n * (1 + 2); z := -(1 + 2) * n; b := 1 + 2 < n; }",
            "f :: (n: u32) -> u32 { return (1 << 4 | ~(3 + 1)) | n; }",
            "f :: (n: f32) { x := (1.5 + 2.0) * n; y: f32 = x; }",
            "f :: (n: usize) { for (i in 2 * 3..n) { j: usize = i; } for (i in n..2 * 30) { j: usize = i; } }",
            "x := 2 * 3 + 1; y: i32 = x;",
            "f :: () { x := 0; if (true) { mut x := x; x += 1; } }",
            """main :: () -> int { return fib(8); }
               fib :: (n: int) -> int {
                 if (n < 2) { return n; }
                 else { return fib(n - 1) + fib(n - 2); }
               }""",
            """increment :: (v: &mut int) { *v += 1; }
               main :: () { mut i := 1; increment(&mut i); }""",
            "f :: (mut x: i8) { x = 127; return; }",
            """N :: 4; Packet :: struct { data: [N]u8; }
               set :: (p: &mut Packet, idx: usize) { p.data[idx] = 255; }""",
            "f :: (s: []mut u8) { s[0] = 1; }",
            """#foreign "C" { put :: (n: i32); read :: () -> i32; }
               f :: () { v := #unsafe read(); #unsafe { put(v); } }""",
            """#unsafe read :: (p: *i32) -> i32 { return #unsafe *p; }
               f :: (p: *mut i32) { if (p != null) { #unsafe { *p = 4; } } }""",
            "mut g := 0; f :: () { #unsafe { g += 1; } }",
        ]:
            with self.subTest(source=source):
                self.check(source)

    def test_invalid(self):
        for source, error in [
            ("A :: struct { b: [2]B; } B :: struct { a: A; }", "infinite size"),
            ("f :: (p: & &mut i32) { **p = 1; }", "immutable"),
            ("f :: (p: &[]mut i32) { p[0] = 1; }", "immutable"),
            ("f :: (s: []int) { s[-1]; }", "negative index"),
            ("x := x;", "unknown name 'x'"),
            ("x := 1; x := 2;", "duplicate declaration"),
            ("f :: (x: int, x: i32) {}", "duplicate declaration"),
            ("f :: (x: int) { x := 2; }", "duplicate declaration"),
            ("f :: () { if (true) { y := 0; } y; }", "unknown name"),
            ("f :: () { x := 1; x = 2; }", ":1:19: error: cannot modify"),
            ("f :: (p: int) { p += 1; }", "immutable"),
            ("f :: () { x := 1; r := &mut x; }", "immutable"),
            ("f :: (p: &int) { *p = 2; }", "immutable"),
            ("f :: (s: []u8) { s[1] = 0; }", "immutable"),
            ("P :: struct { x: int; } f :: (p: P) { p.x = 0; }", "immutable"),
            ("f :: () { 1 + 2 = 4; }", "assignable"),
            ("x: Thing = 1;", "unknown type"),
            ("x: u8 = 256;", "out of range"),
            ("x: i8 = -129;", "out of range"),
            ("x: i32 = true;", "expected i32, found bool"),
            ("x := 32.0f; y: i32 = x;", "found f32"),
            ("x := 1 + false;", "expected i32"),
            ("f :: (n: i64, m: i32) -> i64 { return (1 + m) * n; }", "expected i64, found i32"),
            ("f :: (n: u8) -> bool { return (300 - 1) > n; }", "integer literal out of range for u8"),
            ("f :: (n: i64) { x := (1 < 2) == n; }", "expected"),
            ("x := 1; y :: x;", "constant initializer"),
            ("f :: () { while (1) {} }", "expected bool"),
            ("f :: (a: [2]int) { a[2]; }", "out of bounds"),
            ("f :: () { g(); }", "unknown function"),
            ("f :: () { x := 1; x(); }", "not callable"),
            ("f :: (x: i32) {} g :: () { f(); }", "expected 1 argument,"),
            ("f :: (x: i32) {} g :: () { f(false); }", "expected i32"),
            ("f :: () -> bool { return 1; }", "expected bool"),
            ("f :: () -> int { if (true) { return 1; } }", "not all paths"),
            ("f :: () -> int { return; }", "missing return"),
            ("f :: () { return 1; }", "void function"),
            ("f :: () {} x := f();", "cannot bind"),
            ('#foreign "C" { f :: (); } g :: () { f(); }', "requires #unsafe"),
            ("#unsafe f :: () {} g :: () { #unsafe f(); f(); }", "requires #unsafe"),
            ("#unsafe f :: (p: *int) { *p; }", "dereference requires #unsafe"),
            ("f :: (p: *int) { #unsafe { *p = 2; } }", "immutable"),
            ("mut g := 0; f :: () { g; }", "global access requires #unsafe"),
            ("x := " + "1+" * 1000 + "1;", "nesting limit"),
        ]:
            with self.subTest(source=source):
                self.check(source, error)


if __name__ == "__main__":
    unittest.main()
