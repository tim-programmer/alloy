"""Exercise Alloy's embedded tests, LLVM IR and native host driver."""
import subprocess
import sys
import tempfile
import unittest
from decimal import Decimal
from pathlib import Path

compiler = sys.argv.pop(1)
example = Path(__file__).resolve().parents[1] / "examples/math.alloy"


WRAPPING = """\
#test wrapping :: () {
    a: u8 = 250;
    #assert(a +% 10 == 4);
    #assert(a -% 251 == 255);
    #assert(a *% 2 == 244);
    #assert(-%a == 6);
    b: i8 = 127;
    #assert(b +% 1 == -128);
    #assert(-%(b +% 1) == -128);
    #assert(wrapping_add(a, 10) == 4 && wrapping_sub(a, 251) == 255);
    #assert(wrapping_mul(b, 2) == -2 && wrapping_neg(b) == -127);
    mut c: u32 = 0xFFFFFFFF;
    c +%= 2;
    #assert(c == 1);
    c -%= 2;
    #assert(c == 0xFFFFFFFF);
    c *%= 3;
    #assert(c == 0xFFFFFFFD);
}
#test saturating :: () {
    a: u8 = 250;
    #assert(a +| 10 == 255 && a -| 251 == 0 && a *| 2 == 255 && a +| 1 == 251);
    b: i8 = -100;
    #assert(b +| -100 == -128 && b -| 100 == -128 && b *| 2 == -128 && b *| -2 == 127);
    #assert(saturating_add(a, 10) == 255 && saturating_sub(b, 100) == -128 && saturating_mul(b, -2) == 127);
    mut big: u64 = 0xFFFFFFFFFFFFFFF0;
    big +|= 100;
    #assert(big == 0xFFFFFFFFFFFFFFFF);
    big *|= 2;
    #assert(big == 0xFFFFFFFFFFFFFFFF);
    mut s: i64 = 0x7FFFFFFFFFFFFFFF;
    s *|= -2;
    #assert(s == -0x7FFFFFFFFFFFFFFF - 1);
    s -|= 1;
    #assert(s == -0x7FFFFFFFFFFFFFFF - 1);
}
LIMIT: u8 : 200;
WRAPPED: u8 : LIMIT +% 100;
#assert(WRAPPED == 44);
#assert(saturating_add(LIMIT, 100) == 255 && LIMIT -| 201 == 0);
twice :: (x: i8) -> i8 { return x *| 2; }
#assert(#run (twice(100) == 127 && twice(-100) == -128));
"""

GENERATED = """\
#run {
    x := 18446744073709551615 +% 2;
    y := 3 -| 5;
    z := 18446744073709551615 *| 2;
    mut w := 0;
    w -%= 1;
    #insert "A: u64 : " + str(x) + "; B: u64 : " + str(y) + "; C: u64 : " + str(z) + "; D: u64 : " + str(w) + "; E: u64 : " + str(-%1) + ";";
}
#assert(A == 1 && B == 0 && C == 18446744073709551615 && D == 18446744073709551615 && E == D);
"""


class Backend(unittest.TestCase):
    def invoke(self, source, mode="test", *args, status=0):
        result = subprocess.run([compiler, mode, "-", *args], input=source,
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, status, result)
        return result

    def test_tables(self):
        source = example.with_name("tables.alloy").read_text()
        self.assertIn("PASS table", self.invoke(source).stdout)
        self.assertIn("PASS constants", self.invoke("""
F :: #run [1.5f, 2.5f];
B :: [true; 3];
#assert(B.len == 3);
#assert(F[1] == 2.5f);
adjust :: () -> [3]int {
    mut a := [1; 3];
    a[2] += a[0];
    return a;
}
A :: #run adjust();
#test constants :: () { #assert(B[0] && F[0] == 1.5f && A[2] == 2); }
""").stdout)
        for source, reason in [
            ("f :: () { x := 1; a := [x; 2]; }", "scalar constant"),
            ("a :: [0; 65537];", "array count"),
            ("f :: () -> int { a := [0; 3]; i := 3; return a[i]; }",
             "array index out of bounds"),
            ("f :: () -> int { mut a := [0; 3]; i := -1; a[i] = 2; return a[0]; }",
             "array index out of bounds"),
            ("f :: () -> int { a := [0; 60000]; b := [0; 60000]; return 0; }",
             "evaluation limit")
        ]:
            if "-> int" in source:
                source += " X :: #run f();"
            with self.subTest(source=source):
                self.assertIn(reason, self.invoke(source, "check", status=1).stderr)

    def test_inline(self):
        result = self.invoke(example.read_text())
        self.assertEqual(result.stdout, "PASS square_negative\nPASS sum_squares\n2 passed, 0 failed\n")
        self.assertEqual(result.stderr, "")

    def test_continue_after_failure(self):
        result = self.invoke("""#test bad :: () {
    #assert(true);
    #assert(2 * 3 == 5);
}
#test good :: () { #assert(true); }
""", status=1)
        self.assertIn(":3:5: error: assertion failed", result.stderr)
        self.assertIn("FAIL bad\nPASS good\n1 passed, 1 failed", result.stdout)

    def test_rules(self):
        for source, message in [
            ("#test f :: (a: int) {}", "zero-argument"),
            ("#test f :: () -> bool { return true; }", "returning void"),
            ("#test f :: () { #assert(1); }", "expected bool"),
            ("#test f :: () { #assert(missing); }", "unknown name"),
            ("#test f :: () {} #test f :: () {}", "duplicate declaration"),
            ("#test f :: () {} g :: () { f(); }", "cannot be called"),
            ("f :: () { #assert(true); }", "only supported inside"),
            ("#test f :: () { x := 1; x = 2; }", "immutable"),
            ('#foreign "C" { f :: (); } #test g :: () { f(); }', "requires #unsafe"),
        ]:
            with self.subTest(source=source):
                self.assertIn(message, self.invoke(source, status=1).stderr)
        self.assertIn("0 passed, 0 failed", self.invoke("x := 1;").stdout)

    def test_reachability(self):
        self.invoke("""
        #foreign "C" { device_only :: (); }
        main :: () { #unsafe { device_only(); } }
        #test pure :: () { #assert(fib(8) == 21); }
        fib :: (i: int) -> int {
            if (i < 2) { return i; }
            else { return fib(i - 1) + fib(i - 2); }
        }
        """)

    def test_scalars(self):
        self.invoke("""
        #foreign "C" { abs :: (v: i32) -> i32; }
        #test numbers :: () {
            lo: i8 = -128;
            hi: u64 = 0xffffffffffffffff;
            #assert(lo < 0 && hi > 1);
            #assert(hi / 2 == 9223372036854775807);
            #assert(5 % 3 == 2);
            #assert(2.0f * 0.5f == 1.0f);
            #assert(#unsafe abs(-4) == 4);
            #assert(true || 1 / 0 == 42);
            #assert(!(false && 1 / 0 == 42));
            x := 1;
            if (true) { mut x := 2; x += 1; #assert(x == 3); }
            #assert(x == 1);
        }
        """)

    def test_arithmetic_failures(self):
        result = self.invoke("""
        inc :: (i: i8) -> i8 { return i + 1; }
        #test overflow :: () { inc(127); }
        #test divide :: () { x := 3 / 0; }
        #test later :: () { #assert(inc(1) == 2); }
        """, status=1)
        self.assertIn("error: integer overflow", result.stderr)
        self.assertIn("error: invalid integer division", result.stderr)
        self.assertIn("PASS later", result.stdout)
        self.assertIn("1 passed, 2 failed", result.stdout)

    def test_aggregate(self):
        self.invoke(example.with_name("packet.alloy").read_text())
        result = self.invoke("#test bounds :: () { a := [1, 2]; i := 2; a[i]; }", status=1)
        self.assertIn("array index out of bounds", result.stderr)
        self.invoke("f :: () { a: [2]int = [1]; }", "check", status=1)

    def test_comptime(self):
        source = example.with_name("comptime.alloy").read_text()
        self.invoke(source)
        ir = self.invoke(source, "ir").stdout.split("define internal i32 @answer")[1]
        self.assertIn("ret i32 720", ir)
        self.assertNotIn("call ", ir)
        self.invoke("""fib :: (n: int) -> int {
            if (n < 2) { return n; }
            return fib(n - 1) + fib(n - 2);
        }
        #test folded :: () { #assert(#run (fib(8) == 21)); }""")
        for src, msg in [
            ("x :: #run (1 / 0);", "compile-time division"),
            ("x: u8 : #run (255 + 1);", "overflow"),
            ("f :: (n: int) { x := #run n; }", "capture runtime"),
            ('x :: #run "hello";', "numbers, booleans, enums and null"),
            ("#assert(1 == 2);", "compile-time assertion failed"),
            ("#assert(offset_of(i32, x) == 0);", "expected a struct"),
            ("f :: () -> int { return f(); } x :: #run f();", "limit"),
            ("f :: () -> int { while (true) {} return 1; } x :: #run f();", "limit"),
            ('#foreign "C" { f :: () -> int; } x :: #run #unsafe f();', "unsafe"),
        ]:
            with self.subTest(source=src):
                self.assertIn(msg, self.invoke(src, "check", status=1).stderr)

    def test_layout_queries(self):
        self.invoke(example.with_name("reflection.alloy").read_text())
        self.invoke("x :: #run (0.5 * 3.0); #assert(x == 1.5);", "check")
        self.invoke("x :: #run (16777216.0f + 1.0f); #assert(x == 16777216.0f);", "check")
        self.invoke("#assert(size_of(usize) == size_of(*void));", "check")

    def test_enums_and_bits(self):
        self.invoke(example.with_name("flags.alloy").read_text())
        self.invoke("""
            #assert((-8 >> 1) == -4);
            #assert((3 ^ 1 | 4) == 6);
            #test bits :: () {
                mut x: u8 = 0x80;
                x >>= 2;
                x |= 1;
                x ^= 1;
                x &= 0x7f;
                #assert(x == 32);
            }
        """)
        for source, message in [
            ("E :: enum u8 { a=255, b }", "out of range"),
            ("E :: enum { a=2, b=2 }", "duplicate enum value"),
            ("E :: enum { a } x:E = 0;", "expected E"),
            ("E :: enum { a } x := E.b;", "unknown enum member"),
            ("x :: 1 << 32;", "shift count out of range"),
            ("#test bad :: () { x: u8 = 1; x << 8; }", "shift count out of range"),
            ("x := 2.0 & 3.0;", "invalid operands"),
        ]:
            with self.subTest(source=source):
                self.assertIn(message, self.invoke(source, status=1).stderr)

    def test_defer(self):
        self.invoke(example.with_name("cleanup.alloy").read_text())
        self.invoke("""
        mut history := [0];
        append :: (v:int) { #unsafe { history[0] = history[0] * 10 + v; } }
        demo :: () -> int {
            mut i := 1;
            defer append(i);
            while (i < 3) {
                defer append(i);
                i += 1;
            }
            defer append(4);
            #unsafe { return history[0]; }
        }
        #test order :: () {
            #assert(demo() == 12);
            #unsafe { #assert(history[0] == 1241); }
        }
        """)
        for src, msg in [
            ("f :: () { defer 1; }", "direct call"),
            ("g :: (x:&int) {} f :: () { mut x:=0; defer g(&x); x=1; }", "active borrow"),
            ("g :: (x:[1]int) {} f :: () { x:=[0]; defer g(x); g(x); }", "moved"),
        ]:
            self.assertIn(msg, self.invoke(src, "check", status=1).stderr)

    def test_ir(self):
        result = self.invoke(example.read_text(), "ir")
        self.assertIn("define internal i32 @square", result.stdout)
        self.assertNotIn("square_negative", result.stdout)
        self.assertNotIn("sum_squares", result.stdout)

    def test_runtime_symbol_collision(self):
        # The assertion makes the runner declare the functions it reports with
        # first: write and _Exit, or on Windows GetStdHandle and ExitProcess.
        if sys.platform == "win32":
            handle, stop = "GetStdHandle(-12) != null", "ExitProcess(3)"
            declarations = "GetStdHandle :: (which: i32) -> *u8;\n    ExitProcess :: (status: u32);"
            failing = '#foreign "C" { GetStdHandle :: (which: i32) -> *u8; }\n' \
                      "#test fails :: () { #assert(#unsafe GetStdHandle(-12) == null); }"
        else:
            handle, stop = "write(1, null, 0) == 0", "_Exit(3)"
            declarations = "write :: (fd: i32, data: *u8, count: usize) -> isize;\n    _Exit :: (status: i32);"
            failing = '#foreign "C" { write :: (fd: i32, data: *u8, count: usize) -> isize; }\n' \
                      "#test fails :: () { #assert(#unsafe write(1, null, 0) == 1); }"
        self.invoke(f"""#foreign "C" {{
    {declarations}
}}
#test calls :: () {{
    x := 1;
    #assert(x == 1);
    #assert(#unsafe {handle});
    if (x == 2) {{ #unsafe {stop}; }}
}}""")
        result = self.invoke(failing, status=1)
        self.assertIn("assertion failed", result.stderr)

    def test_large_arrays(self):
        source = """
Buffer :: struct { data: [65536]u8; used: u32; }
ramp :: () -> [512]u32 {
    mut a: [512]u32 = [0; 512];
    mut i: u32 = 0;
    while (i < 512) { a[i] = i; i += 1; }
    return a;
}
RAMP :: #run ramp();
check :: (n: u32) -> bool {
    mut zero: [65536]u8 = [0; 65536];
    zero[3] = 1;
    mut sevens: [65536]u8 = [7; 65536];
    table := RAMP;
    mut b := Buffer.{[9; 65536], n};
    if (zero[2] != 0 || zero[3] != 1 || zero[65535] != 0) { return false; }
    if (sevens[0] != 7 || sevens[65535] != 7) { return false; }
    if (table[0] != 0 || table[511] != 511) { return false; }
    if (b.data[0] != 9 || b.data[65535] != 9 || b.used != n) { return false; }
    sevens = zero;
    b = Buffer.{[4; 65536], n + 1};
    moved := b;
    return sevens[3] == 1 && sevens[4] == 0 && moved.data[65535] == 4 && moved.used == n + 1;
}
"""
        self.invoke(source + "#test large :: () { #assert(check(5)); }")
        with tempfile.TemporaryDirectory() as directory:
            for flags in [[], ["-g"]]:
                with self.subTest(flags=flags):
                    exe = Path(directory) / "large"
                    path = Path(directory) / "large.alloy"
                    path.write_text(source + "main :: () -> i32 { if (check(5)) { return 0; } return 1; }")
                    result = subprocess.run([compiler, "build", *flags, path, exe],
                                            capture_output=True, text=True, timeout=20)
                    self.assertEqual(result.returncode, 0, result)
                    self.assertEqual(subprocess.run([exe], timeout=5).returncode, 0)
                    obj = Path(directory) / "large.o"
                    subprocess.run([compiler, "object", *flags, "--target=thumbv8m.main-none-eabi",
                                    path, obj], check=True, capture_output=True, timeout=20)
                    # Per-element stores for the large arrays would exceed this.
                    self.assertLess(obj.stat().st_size, 32 * 1024)
                    self.assertNotIn(b"memset", obj.read_bytes())
                    self.assertNotIn(b"memcpy", obj.read_bytes())

    def test_rotates(self):
        # Compare runtime and compile-time results with an independent model.
        lines, constants = [], []
        for width in (8, 16, 32, 64):
            mask = (1 << width) - 1
            value = 0x8123456789ABCDE5 & mask
            for count in (0, 1, width // 2 + 1, width - 1, width, width + 3, 100):
                k = count % width
                left = (value << k | value >> (width - k)) & mask
                right = (value >> k | value << (width - k)) & mask
                for op, want in (("<<<", left), (">>>", right)):
                    ty, name = f"u{width}", f"C{len(constants)}"
                    constants.append(f"{name}: {ty} : #run r{width}{'l' if op == '<<<' else 'r'}({value}, {count});")
                    lines.append(f"#assert(r{width}{'l' if op == '<<<' else 'r'}({value}, {count}) == {want});")
                    lines.append(f"#assert({name} == {want});")
            constants += [f"r{width}l :: (x: u{width}, n: u{width}) -> u{width} {{ return x <<< n; }}",
                          f"r{width}r :: (x: u{width}, n: u{width}) -> u{width} {{ mut y := x; y >>>= n; return y; }}"]
        self.invoke("\n".join(constants) + "#test model :: () {" + "\n".join(lines) + "}")
        self.invoke("""
back :: (x: i8, n: i8) -> i8 { return x <<< n; }
SIGNED :: #run back(-127, -1);
#test signed :: () {
    #assert(back(-127, 1) == 3 && back(-127, -1) == -64 && SIGNED == -64);
    x: u8 = 0x81;
    #assert(x >>> 1 + 3 == 0x18);
    #assert((x <<< 1 | 0x40) == 0x43);
}""")
        for body in ["x := 1.0; x <<< 2.0;", "mut x := 1.0; x >>>= 1.0;", "true <<< true;"]:
            with self.subTest(body=body):
                self.invoke("f :: () {" + body + "}", "check", status=1)
        with tempfile.TemporaryDirectory() as directory:
            path, out = Path(directory) / "r.alloy", Path(directory) / "r.o"
            path.write_text("#export f :: (x: u32, n: u32) -> u32 { return x >>> n; }")
            subprocess.run([compiler, "object", "--target=thumbv8m.main-none-eabi", path, out], check=True)
            asm = subprocess.run(["llvm-objdump", "-d", "--no-show-raw-insn", out], check=True,
                                 capture_output=True, text=True).stdout
            self.assertRegex(asm, r"\brors?(\.w)?\b")

    def test_wrapping_and_saturating(self):
        """+% -% *% wrap around, +| -| *| stop at the limits, and so do their builtins."""
        source = WRAPPING
        self.assertIn("2 passed, 0 failed", self.invoke(source).stdout)
        self.invoke(GENERATED, "check")
        with tempfile.TemporaryDirectory() as directory:
            path, out = Path(directory) / "s.alloy", Path(directory) / "s.o"
            path.write_text("#export add :: (x: i32, y: i32) -> i32 { return x +| y; }")
            subprocess.run([compiler, "object", "--target=thumbv7em-none-eabi", path, out], check=True)
            asm = subprocess.run(["llvm-objdump", "-d", "--mcpu=cortex-m4", out], check=True,
                                 capture_output=True, text=True).stdout
            # The DSP extension of the Cortex-M4 saturates in one instruction.
            self.assertIn("qadd", asm)
        formatted = self.invoke("f :: (a: u8, b: u8) -> u8 {\n    mut c := a+%b*|-%a;\n    c -|=b;\n"
                                "    return wrapping_neg( c ) +| -%  c;\n}\n", "fmt").stdout
        self.assertEqual(formatted, "f :: (a: u8, b: u8) -> u8 {\n    mut c := a +% b *| -%a;\n    c -|= b;\n"
                                    "    return wrapping_neg(c) +| -%c;\n}\n")
        for body, message in [("x := 1.0 +% 2.0;", "invalid operands for '+%'"),
                              ("x := true *| false;", "invalid operands for '*|'"),
                              ("x := -%1.5;", "expected integer operand"),
                              ("mut x := 1.0; x +|= 1.0;", "wrapping or saturating assignment requires integer operands"),
                              ("x := wrapping_add(1);", "wrapping_add takes two arguments"),
                              ("x := wrapping_neg(1, 2);", "wrapping_neg takes one argument"),
                              ("a: u8 = 1; b: u16 = 2; x := a +% b;", "expected u8, found u16")]:
            with self.subTest(body=body):
                self.assertIn(message, self.invoke("f :: () { " + body + " }", "check", status=1).stderr)

    def test_negative_literal_first(self):
        self.invoke("""
A :: -1 == -1;
#test literals :: () {
    x: i64 = -1;
    y: u8 = 15;
    f: f32 = -1.5;
    #assert(-1 == x && x == -1 && -2 < x);
    #assert(-1 + x == -2 && -9223372036854775808 < x);
    #assert((~15 & y) == 0 && (~240 & y) == 15);
    #assert(-1.5 == f && 1.5 == -(-1.5f));
    #assert(A);
}""")
        for body, reason in [("x: i8 = 1; -129 == x;", "out of range for i8"),
                             ("x: u8 = 1; -1 == x;", "signed number")]:
            with self.subTest(body=body):
                self.assertIn(reason, self.invoke("f :: () {" + body + "}", "check", status=1).stderr)

    def test_float_literal_range(self):
        self.invoke("""
#test literals :: () {
    // The largest and smallest values, also where they are only reached by rounding.
    a: f32 = 3.4028235e38; b: f32 = -3.40282350001e38; c := 1.4e-45f; d := 1.7976931348623157e308; e := -4.9e-324;
    #assert(a == -b && a > 3.4e38f && c > 0.0f && d > 1.7e308 && e < 0.0);
    zero: f32 = 0.0e-999; other := 0.0e999;
    #assert(zero == 0.0f && other == 0.0);
    // Infinity is still there for those who ask.
    #assert(1.0 / zero > a);
}""")
        for body, kind in [("x: f32 = 1e39;", "f32"), ("x: f32 = 3.4028236e38;", "f32"), ("x := 1e39f;", "f32"),
                           ("x: f32 = -1e39;", "f32"), ("x: f32 = 1e-60;", "f32"), ("x := 1e309;", "f64"),
                           ("x := -1e-400;", "f64"), ("x: f32 = 1.0; x < 1e40;", "f32"), ("x := 1e99999999999;", "f64"),
                           ("x := [1.0f, 1e39f];", "f32")]:
            with self.subTest(body=body):
                error = self.invoke("f :: () {" + body + "}", "check", status=1).stderr
                self.assertIn("float literal out of range for " + kind, error)
        # The exact value of the smallest f64 has more than a thousand digits.
        digits = format(Decimal(5e-324), "f")
        self.invoke(f"#test exact :: () {{ x := {digits}; #assert(x == 4.9e-324); }}")
        error = self.invoke("f :: () { x := 1" + "0" * 25000 + "e-25000; }", "check", status=1).stderr
        self.assertIn("float literal has more than 2000 characters", error)
        for source in ("x: f32 = 1e39;", "X :: 1e309;", "g :: () -> f32 { return 1e39; } X :: #run g();"):
            with self.subTest(source=source):
                self.assertIn("float literal out of range", self.invoke(source, "check", status=1).stderr)

    def test_oversized_layouts(self):
        arm = "--target=thumbv8m.main-none-eabi"
        huge = "[0x2000000000000001]u64"
        host = [
            f"#assert(size_of({huge}) == 8);",
            "#assert(size_of([4294967296][4294967296]u8) == 0);",
            f"S :: struct {{ a: {huge}; }} #assert(size_of(S) == 8);",
            f"#assert(size_of(Option({huge})) == 16);",
            "P :: struct { x: u64; } #assert(size_of(#soa [0x2000000000000001]P) == 8);",
        ]
        small = ["#assert(size_of([4294967295]u16) == 0);",
                 "S :: struct { a: [4294967295]u8; b: u8; } #assert(size_of(S) == 0);",
                 "#assert(size_of([4294967295][4294967295][4294967295]u8) == 0);"]
        for flags, sources in [([], host), ([arm], small)]:
            for source in sources:
                with self.subTest(source=source):
                    result = subprocess.run([compiler, "check", *flags, "-"], input=source,
                                            capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 1, result)
                    self.assertIn("layout exceeds target usize", result.stderr)
        # Locals need the same limit even when nothing asks for their size.
        self.assertIn("layout exceeds", self.invoke(
            f"f :: (p: &{huge}) -> u64 {{ return p[0]; }}", "ir", status=1).stderr)
        self.invoke("#assert(size_of([4294967296]u8) == 4294967296);", "check")
        subprocess.run([compiler, "check", arm, "-"], check=True, text=True, timeout=10,
                       input="#assert(size_of([4294967295]u8) == 4294967295);")

    def test_large_values(self):
        source = Path(__file__).with_name("by_value.alloy").read_text()
        self.assertIn("19 passed, 0 failed", self.invoke(source).stdout)

    def test_moved_arguments(self):
        source = """
TABLE :: [1; 400];
take :: (mut a: [400]i32) { a[0] = 2; }
make :: () -> [400]i32 { return [3; 400]; }
"""
        # Count 1600-byte stack slots in the caller.
        for body, slots in [
            ("x := make(); take(x);", 1),
            ("x := make(); #unsafe take(#unsafe x);", 1),
            ("take(make());", 1),
            ("take(TABLE);", 1),
            ("mut x := make(); defer take(x); x = [4; 400];", 2),
        ]:
            with self.subTest(body=body):
                ir = self.invoke(source + "f :: () {" + body + "}", "ir").stdout
                body_ir = ir.split("define internal void @f()")[1].split("\n}")[0]
                self.assertEqual(body_ir.count("alloca [400 x i32]"), slots, body_ir)
                self.assertNotIn("@alloy.data.TABLE)", body_ir)

    def test_large_value_code_size(self):
        source = """
ramp :: () -> [4096]u32 {
    mut a: [4096]u32 = [0; 4096];
    mut i: u32 = 0;
    while (i < 4096) { a[i] = i; i += 1; }
    return a;
}
third :: (a: [4096]u32) -> u32 { return a[3]; }
use :: () -> u32 { return third(ramp()); }
"""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "ramp.alloy"
            path.write_text(source)
            for flags in [[], ["-g"]]:
                with self.subTest(flags=flags):
                    obj = Path(directory) / "ramp.o"
                    # Moving one scalar at a time took over 20 seconds at -O2.
                    subprocess.run([compiler, "object", *flags, "--target=thumbv8m.main-none-eabi",
                                    path, obj], check=True, capture_output=True, timeout=10)
                    self.assertLess(obj.stat().st_size, 16 * 1024)

    def test_slices(self):
        self.invoke(example.with_name("slices.alloy").read_text())
        for body, message in [
            ("x := [1]; n := 1; x[n..0];", "range out of bounds"),
            ('s := "hi"; s[2];', "index out of bounds"),
            ('s := "hi"; s[mut ..];', "writable storage"),
            ("mut x := [1]; s := x[..]; x[0] = 2; s[0];", "active borrow"),
            ("mut x := [1]; s := x[mut ..]; x[0]; s[0] = 2;", "active borrow"),
        ]:
            with self.subTest(body=body):
                result = self.invoke("#test bad :: () {" + body + "}", status=1)
                self.assertIn(message, result.stderr)

    def test_native(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "sample program"
            self.invoke('''#foreign "C" { abs :: (v: i32) -> i32; }
                        main :: () -> int { return #unsafe abs(-42); }
                        #test omitted :: () { #assert(false); }''', "build", exe)
            self.assertEqual(subprocess.run([exe], timeout=5).returncode, 42)
            self.invoke("main :: () {}", "build", exe)
            self.assertEqual(subprocess.run([exe], timeout=5).returncode, 0)


if __name__ == "__main__":
    unittest.main()
