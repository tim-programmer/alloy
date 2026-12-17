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
    "narrow to wider unsigned": ("f :: (x: i8) -> u32 { return narrow(u32, x); }", "without widening"),
    "narrow to float": ("f :: (x: f64) -> f32 { return narrow(f32, x); }", "requires integers"),
    "trunc of two": ("f :: (x: f32) -> f32 { return trunc(x, x); }", "trunc takes one argument"),
    "other C function": ('#foreign "C" { round :: (x: i32) -> i32; } f :: () -> i32 { return round(1); }',
                         "call requires #unsafe"),
    "round of a bool": ("f :: (x: bool) { _ := round(x); }", "round requires f32 or f64"),
    "pointer named like a builtin": ("f :: (floor: *(f64) -> f64) -> f64 { return #unsafe floor(0.5); }",
                                     "to call the function pointer write (floor)(...), as floor(x) rounds a float"),
    "trunc of an integer": ("f :: (x: i32) -> i32 { return trunc(x); }", "trunc requires f32 or f64"),
    "narrow signed to wider": ("f :: (x: i32) -> i64 { return narrow(i64, x); }", "without widening"),
    "widen signed to narrower": ("f :: (x: i32) -> i16 { return widen(i16, x); }", "without narrowing"),
    "widen to unsigned": ("f :: (x: i8) -> u32 { return widen(u32, x); }", "cannot keep negative values"),
    "widen to signed of equal size": ("f :: (x: u32) -> i32 { return widen(i32, x); }", "without narrowing"),
    "widen to float": ("f :: (x: i32) -> f32 { return widen(f32, x); }", "represents every i32 exactly"),
    "widen to double": ("f :: (x: u64) -> f64 { return widen(f64, x); }", "represents every u64 exactly"),
    "widen float down": ("f :: (x: f64) -> f32 { return widen(f32, x); }", "represents every f64 exactly"),
    "widen bool to float": ("f :: (x: bool) -> f32 { return widen(f32, x); }", "requires integers"),
    "negative at compile time": ("X :: #run narrow(u32, f()); f :: () -> i32 { return -1; }",
                                 "value does not fit in narrower type"),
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
    "slice beyond an array": ("f :: (x: &[4]u8) { _ := x[0..5]; }", "slice range out of bounds"),
    "slice from beyond an array": ("N :: 5; f :: (x: &[4]u8) { _ := x[N..]; }", "slice range out of bounds"),
    "reversed array slice": ("f :: (x: &[4]u8) { _ := x[3..2]; }", "ends before it starts"),
    "reversed slice": ("f :: (x: []u8) { _ := x[3..2]; }", "ends before it starts"),
    "negative slice": ("f :: (x: []u8) { _ := x[-1..]; }", "negative slice bound"),
    "read discard": ("f :: () -> u32 { _ := 1; return _; }", "unknown name '_'"),
    "read discarded parameter": ("f :: (_: u32) -> u32 { return _; }", "unknown name '_'"),
    "duplicate parameter": ("f :: (a: u32, a: u32) {}", "duplicate declaration of 'a'"),
    "duplicate local": ("f :: () { a := 1; a := 2; }", "duplicate declaration of 'a'"),
    "unstable constant": ("N: u8 : 200 + 100; f :: (x: [N]u8) {}", "integer overflow"),
    "widen float": ("f :: (x: f32) -> i64 { return widen(i64, x); }", "requires integers"),
    "narrow signed at compile time": ("X :: #run narrow(i8, f()); f :: () -> i32 { return -129; }",
                                      "value does not fit in narrower type"),
    "narrow at compile time": ("X :: #run narrow(u8, f()); f :: () -> u32 { return 256; }",
                               "value does not fit in narrower type"),
}

# Windows has the functions of math.h in its C library.
math = [] if sys.platform == "win32" else ["-lm"]


class Syntax(unittest.TestCase):
    def run_tool(self, *args, text=None, code=0):
        result = subprocess.run([compiler, *args], input=text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result.stdout + result.stderr

    def test_values(self):
        self.assertIn("4 passed, 0 failed", self.run_tool("test", repo / "tests/syntax.alloy"))

    def test_lengths(self):
        self.assertIn("1 passed, 0 failed", self.run_tool("test", repo / "tests/lengths.alloy"))
        # Slices can be empty, also at the end.
        self.run_tool("check", "-", text="N :: 4; f :: (x: &[4]u8, y: []u8, n: usize) "
                      "{ x[N..]; x[4..4]; x[0..N]; x[n..2]; y[2..]; y[0..9]; }")
        # A length must fit the target.
        source = "f :: (x: &[1 << 32]u8) {}"
        self.run_tool("check", "-", text=source)
        self.assertIn("exceeds target usize", self.run_tool("check", target, "-", text=source, code=1))

    def test_discard(self):
        """Discarded values are dropped in the usual order."""
        source = """
            #shared order: u32 = 0;
            Token :: struct { n: u32; }
            #impl Drop for Token { drop = release; }
            release :: (t: &mut Token) { atomic_store(order, atomic_load(order) * 10 + t.n); }
            run :: (_: u32, _: bool) -> u32 { _ := Token.{1}; _ := Token.{2}; _: u32 = 5; mut _ := 6; return 7; }
            #test t :: () { #assert(run(1, true) == 7 && atomic_load(order) == 21); }
        """
        self.assertIn("1 passed", self.run_tool("test", "-", text=source))

    def test_compile_time_match(self):
        self.assertIn("2 passed, 0 failed", self.run_tool("test", repo / "tests/matching.alloy"))
        half = "half :: (x: u32) -> Option(u32) { if (x % 2 == 1) { return .None; } return .Some(x / 2); } "
        for source, error in [
            ("f :: () -> Option(u32) { return .Some(#run (half(1)?)); }", "cannot return through #run"),
            ("g :: (x: u32) -> u32 { match (half(x)) { .Some(y) => { return y; }, .None => { #trap(\"odd\"); }, } }"
             " X: u32 : #run g(3);", "odd"),
        ]:
            self.assertIn(error, self.run_tool("check", "-", text=half + source, code=1))

    def test_rejected(self):
        cases = {name: (DEVICE + "f :: (d: &mut dyn Device) { " + body + " }", error)
                 for name, (body, error) in rejected.items()} | sources
        for name, (source, error) in cases.items():
            with self.subTest(name):
                self.assertIn(error, self.run_tool("check", "-", text=source, code=1))

    def test_float_conversions(self):
        """Float conversions agree with C, trap for the reason they give, and link with the runtime."""
        names = {f"{s}{b}": (f"{'u' * (s == 'u')}int{b}_t", -(1 << b - 1) if s == "i" else 0, 1 << b - (s == "i"))
                 for s in "iu" for b in (8, 16, 32, 64)}
        alloy, c = [], ["""#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static uint64_t state = 1;
static uint64_t next(void) { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state; }
"""]
        checks = []
        for f, ctype, word, cut in (("f32", "float", "uint32_t", "truncf"), ("f64", "double", "uint64_t", "trunc")):
            suffix = "f" if f == "f32" else ""
            for op in ("trunc", "floor", "ceil", "round"):
                alloy.append(f"#export {op}_{f} :: (x: {f}) -> {f} {{ return {op}(x); }}")
                alloy.append(f"#export {op}_int_{f} :: (x: {f}) -> i32 {{ return narrow(i32, {op}(x)); }}")
                c.append(f"{ctype} {op}_{f}({ctype}); int32_t {op}_int_{f}({ctype});")
                checks.append(f"{{ {ctype} a = {op}_{f}(x{f}), b = {op}{suffix}(x{f});"
                              f" if ((memcmp(&a, &b, sizeof a) && x{f} == x{f}) || (a == a) != (x{f} == x{f})"
                              f" || (b >= -2147483648.0 && b < 2147483648.0 && {op}_int_{f}(x{f}) != (int32_t)b))"
                              f' {{ printf("{op} {f} %a %a\\n", x{f}, a); return 1; }} }}')
            for to, (cto, low, end) in names.items():
                alloy.append(f"#export {to}_{f} :: (x: {f}) -> {to} {{ return narrow({to}, trunc(x)); }}")
                alloy.append(f"#export whole_{to}_{f} :: (x: {f}) -> {to} {{ return narrow({to}, x); }}")
                c.append(f"{cto} {to}_{f}({ctype}); {cto} whole_{to}_{f}({ctype});")
                checks.append(f"{{ {ctype} t = {cut}(x{f}); if (t >= {float(low)!r} && t < {float(end)!r}) {{"
                              f" if ({to}_{f}(x{f}) != ({cto})x{f} || whole_{to}_{f}(t) != ({cto})t)"
                              f' {{ printf("{to} {f} %a\\n", x{f}); return 2; }} }} }}')
        c.append("""int main(void) {
    for (int i = 0; i < 400000; ++i) {
        uint64_t bits = next();
        uint32_t low = (uint32_t)bits;
        float xf32;
        double xf64;
        /* Every other value has an exponent near the range of the integers. */
        if (i & 1) {
            low = (low & 0x807FFFFF) | (uint32_t)(120 + next() % 76) << 23;
            bits = (bits & 0x800FFFFFFFFFFFFF) | (1015 + next() % 76) << 52;
        }
        memcpy(&xf32, &low, 4);
        memcpy(&xf64, &bits, 8);
        /* Halves, whole numbers and the floats beside them. */
        if (i % 8 == 0) {
            xf64 = (double)(int)(next() % 4097 - 2048) / 2;
            xf32 = (float)xf64;
            if (i % 3) {
                xf64 = nextafter(xf64, i % 3 == 1 ? -1e9 : 1e9);
                xf32 = nextafterf(xf32, i % 3 == 1 ? -1e9f : 1e9f);
            }
        }
        """ + "\n        ".join(checks) + "\n    }\n    return 0;\n}\n")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "a.alloy"
            source.write_text("\n".join(alloy))
            (root / "main.c").write_text("\n".join(c))
            for level in ("-O0", "-O2"):
                self.run_tool("object", level, source, root / "a.o")
                subprocess.run(["clang", "-O1", root / "main.c", root / "a.o", *math, "-o", root / "a"], check=True, timeout=60)
                result = subprocess.run([root / "a"], capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout)
            for flags in (["--target=thumbv6m-none-eabi"], ["--target=thumbv7em-none-eabi", "--float-abi=hard"],
                          ["--target=thumbv8m.main-none-eabi"], ["--target=thumbv8m.main-none-eabi", "--float-abi=hard"],
                          ["--target=riscv32-unknown-elf"]):
                with self.subTest(flags=flags):
                    self.run_tool("object", *flags, source, root / "a.o")
                    self.run_tool("runtime", *flags, root / "rt.a")
                    used = subprocess.run(["llvm-nm", "-u", root / "a.o"], capture_output=True, text=True, check=True).stdout
                    given = subprocess.run(["llvm-nm", "--defined-only", root / "rt.a"], capture_output=True, text=True, check=True).stdout
                    missing = {line.split()[-1] for line in used.splitlines()} - {
                        line.split()[-1] for line in given.splitlines() if line.strip()}
                    self.assertEqual(missing, set())
        fraction, nan = "value has a fraction, which trunc can drop", "cannot narrow NaN to an integer"
        for to, f, value, error in (
                ("i32", "f32", "1.5f", fraction), ("u8", "f64", "-0.5", fraction), ("i8", "f32", "127.5f", fraction),
                ("i8", "f32", "128.0f", "value is out of range for i8"), ("u8", "f32", "-1.0f", "value is out of range for u8"),
                ("i32", "f32", "2147483648.0f", "value is out of range for i32"),
                ("i32", "f64", "-2147483649.0", "value is out of range for i32"),
                ("u64", "f32", "18446744073709551616.0f", "value is out of range for u64"),
                ("i64", "f64", "1.0e300 * 1.0e300", "value is out of range for i64"),
                ("i16", "f64", "0.0 / 0.0", nan)):
            for wrap in ("{}", "trunc({})"):
                want = None if wrap != "{}" and error == fraction else error
                with self.subTest(to=to, value=value, wrap=wrap):
                    cast = f"f :: () -> {to} {{ x: {f} = {value}; return narrow({to}, {wrap.format('x')}); }}\n"
                    for use, mode in (("#test t :: () { _ := f(); }", "test"), (f"X: {to} : #run f();", "check")):
                        output = self.run_tool(mode, "-", text=cast + use, code=int(want is not None))
                        if want:
                            self.assertIn(want, output)

    def test_wrap(self):
        """wrap gives what a cast gives in C, for all pairs of integer types and at compile time."""
        widths = {f"{sign}{bits}": f"{'u' * (sign == 'u')}int{bits}_t" for sign in "iu" for bits in (8, 16, 32, 64)}
        types = widths | {"usize": "uintptr_t", "isize": "intptr_t"}
        samples = [0, 1, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0x12345678, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
                   0x100000000, 0x123456789ABCDEF0, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0xFFFFFFFFFFFFFFFE]
        alloy, c, checks = [], ["#include <stdint.h>"], []
        for f, cf in types.items():
            for t, ct in types.items():
                alloy.append(f"#export {f}_{t} :: (x: {f}) -> {t} {{ return wrap({t}, x); }}")
                c.append(f"{ct} {f}_{t}({cf});")
                checks.append(f"if ({f}_{t}(({cf})x) != ({ct})({cf})x) return 1;")
        c.append("int main(void) { static const uint64_t samples[] = {" + ", ".join(f"{x}u" for x in samples) + "};\n"
                 "for (unsigned i = 0; i < sizeof samples / sizeof *samples; ++i) { uint64_t x = samples[i];\n" +
                 "\n".join(checks) + "}\nreturn 0; }")

        def fold(value, name):
            bits = int(name[1:])
            value &= (1 << bits) - 1
            return value - (1 << bits) if name[0] == "i" and value >> (bits - 1) else value
        for f in widths:
            for t in widths:
                for i, sample in enumerate(samples):
                    x = fold(sample, f)
                    # The smallest i64 has no literal.
                    if min(x, fold(x, t)) > -(1 << 63):
                        alloy.append(f"X{i}_{f}_{t}: {f} : {x};\n#assert(wrap({t}, X{i}_{f}_{t}) == {fold(x, t)});")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "wrap.alloy").write_text("\n".join(alloy))
            (root / "main.c").write_text("\n".join(c))
            for level in ("-O0", "-O2"):
                self.run_tool("object", level, root / "wrap.alloy", root / "wrap.o")
                subprocess.run(["clang", "-o", root / "wrap", root / "main.c", root / "wrap.o"], check=True, timeout=60)
                subprocess.run([root / "wrap"], check=True, timeout=10)
            for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                self.run_tool("object", "--target=" + target, root / "wrap.alloy", root / "wrap.o")
        self.run_tool("check", "-", text="#generic(T: type) low :: (_like: &T, x: i64) -> T { return wrap(T, x); }\n"
                      "#test t :: () { wrap: u8 = 0; #assert(low(&wrap, 300) == 44); }")
        # A program can have a function of this name, also beside the conversion.
        self.run_tool("test", "-", text="""
wrap :: (x: i32, n: i32) -> i32 { return wrap(i32, widen(i64, x) * 10) + n; }
#generic(T: type) both :: (x: T, n: i32) -> i32 { return wrap(n, 5) + wrap(i32, wrap(T, n)); }
#run { #insert syntax("made :: (x: i64) -> u8 { return wrap(u8, x); }"); }
#test t :: () { T := 1; #assert(wrap(2, 3) == 23 && wrap(T, 3) == 13 && both(wrap(u8, 0), 258) == 2587 && made(257) == 1); }
""")
        for source, error in (
                ("f :: () -> i32 { return wrap(1, 2); }", "unknown function 'wrap'"),
                ("f :: (x: f32) -> i32 { return wrap(i32, x); }", "wrap requires integers"),
                ("f :: (x: i32) -> f32 { return wrap(f32, x); }", "wrap requires integers"),
                ("f :: (x: bool) -> i32 { return wrap(i32, x); }", "wrap requires integers"),
                ("f :: (x: i64) -> i32 { return wrap(i16, x); }", "expected i32, found i16")):
            with self.subTest(source=source):
                self.assertIn(error, self.run_tool("check", "-", text=source, code=1))

    def test_own_trunc(self):
        """A function that the program declares comes before the builtin."""
        for source in (
                "trunc :: (x: i32) -> i32 { return x * 3; } #test t :: () { #assert(trunc(2) == 6); }",
                "trunc :: (x: f64) -> f64 { return x; } #test t :: () { #assert(trunc(-1.5) == -1.5); }",
                "trunc :: (x: i32, n: i32) -> i32 { return x / n; } #test t :: () { #assert(trunc(7, 2) == 3); }",
                "trunc :: (x: f64) -> i32 { return 9; } X: i32 : #run trunc(1.5); #test t :: () { #assert(X == 9); }",
                "#generic(T: type) trunc :: (x: T) -> T { return x; } #test t :: () { #assert(trunc(5) == 5); }",
                'trunc :: (x: i32) -> i32 { return x * 3; } #run { #insert syntax("f :: () -> i32 { return trunc(2); }"); }\n'
                "#test t :: () { #assert(f() == 6); }",
                # The functions of math.h do the same as the builtins, others do not.
                '#foreign "C" { round :: (x: f64) -> f64; } #test t :: () { x: f32 = 2.5f; #assert(round(x) == 3.0f); }',
                '#foreign "C" { abs :: (x: i32) -> i32; } trunc :: (x: i32) -> i32 { return #unsafe abs(x); } '
                "#test t :: () { #assert(trunc(-4) == 4); }",
                "round :: (x: f64) -> i32 { return 9; } #test t :: () { #assert(round(1.5) == 9 && floor(1.5) == 1.0); }",
                "h :: (x: f64) -> f64 { return 7.0; } f :: (ceil: *(f64) -> f64) -> f64 { return #unsafe (ceil)(0.5); } "
                "#test t :: () { #assert(f(&h) == 7.0); }",
                # Trait methods are called in another way.
                "#trait R { round :: (b: &Self) -> f32; copy :: (b: &Self) -> f32; } B :: struct { v: f32; } "
                "b_round :: (b: &B) -> f32 { return b.v; } #impl R for B { round = b_round; copy = b_round; } "
                "#test t :: () { x: f32 = 2.5; #assert(round(x) == 3.0 && copy(x) == 2.5); }",
                "S :: struct { trunc: i32; } #test t :: () { s := S.{4}; #assert(s.trunc == 4 && trunc(1.5) == 1.0); }"):
            with self.subTest(source=source):
                self.assertIn("PASS t", self.run_tool("test", "-", text=source))

    def test_repeated_arrays(self):
        """Constant arrays repeat like scalars, in functions, module storage and #run."""
        source = """
Color :: enum { Red, Green }
Slot :: struct { id: u32; }
release :: (s: &mut Slot) {}
#impl Drop for Slot { drop = release; }
row :: () -> [3]u16 { return [1, 2, 3]; }
ROW :: #run row();
COUNT :: 4;
TABLE: [2][3]u16 = [ROW; 2];
mut state: [300][200]u32 = [[7; 200]; 300];
grid :: () -> i32 { a := [[[2; 3]; 4]; 5]; return a[4][3][2] + a[0][0][0]; }
GRID :: #run grid();
#test t :: () {
    x: [4][2]i64 = [[0; 2]; 4];
    y := [[[3; 2]; 5]; COUNT];
    z := [ROW; 2];
    e := [[Color.Green, Color.Red]; 3];
    f: [2][2]f32 = [[1.5, -2.0]; 2];
    slots: [3][2]Option(Slot) = [[.None; 2]; 3];
    big := [[9; 100]; 100];
    // Repeating a constant does not move it.
    view := &ROW;
    again := [ROW; 3];
    #assert(again[2][0] == view[0]);
    #assert(x[3][1] == 0 && y[3][4][1] == 3 && y.len == 4 && z[1][2] == 3 && TABLE[1][1] == 2);
    #assert(e[2][0] == Color.Green && e[2][1] == Color.Red && f[1][1] == -2.0 && GRID == 4);
    #assert(big[99][99] == 9 && big[0][0] == 9);
    for (i in 0..3) { for (j in 0..2) {
        match (&slots[i][j]) { .None => {}, .Some(s) => { #assert(false); } }
    } }
    #unsafe { #assert(state[299][199] == 7); state = [[5; 200]; 300]; #assert(state[299][199] == 5); }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "a.alloy"
            path.write_text(source)
            self.assertIn("PASS t", self.run_tool("test", path))
            for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
                for level in ("-O0", "-O2"):
                    self.run_tool("object", level, "--target=" + target, path, Path(tmp) / "a.o")
        needs = "array repetition needs a constant number, boolean or enum, an array of these"
        for code, error in (
                ("f :: () { x := [[0; 300]; 300]; }", "array repetition is limited to 65536 values in all"),
                ("f :: () { x := [[[0; 41]; 40]; 40]; }", "array repetition is limited to 65536 values in all"),
                ("f :: (v: u32) { x := [[v; 2]; 3]; }", needs),
                ("f :: (v: u32) { x := [[1, v]; 3]; }", needs),
                ("f :: () { a := [1, 2]; x := [a; 3]; }", needs),
                ("P :: struct { a: u32; } f :: () { x := [[P.{1}]; 3]; }", needs),
                ("f :: () { x: [3][2]Option(u8) = [[.Some(1); 2]; 3]; }", needs),
                ("f :: () { x: [3][2]u8 = [[300; 2]; 3]; }", "integer literal out of range for u8"),
                ("f :: () { x: [3][2]u8 = [[1; 3]; 3]; }", "expected [3][2]u8, found [3][3]u8")):
            with self.subTest(code=code):
                self.assertIn(error, self.run_tool("check", "-", text=code, code=1))

    def test_copy(self):
        """copy duplicates values that nothing else has to keep unique."""
        source = """
S :: struct { g: [3]i32; big: [200]u32; o: Option([2]u8); }
#protected shared: [4]u32 = [3; 4];
take :: (d: &mut S, s: &S) { d.g = copy(s.g); d.big = copy(s.big); d.o = copy(s.o); }
sum :: (a: [200]u32, b: u32) -> u32 { return a[199] + b; }
bump :: (s: &mut S) -> u32 { s.big[199] += 100; return 1; }
twin :: () -> i32 { mut a := [1, 2]; b := copy(a); a[1] = 9; return a[0] + b[1]; }
TWIN :: #run twin();
#generic(T: type) dup :: (x: &T) -> T { return copy(*x); }
pair :: (s: &S) -> S { return dup(s); }
#test t :: () {
    mut s := S.{[1, 2, 3], [5; 200], .Some([8, 9])};
    mut d := copy(s);
    s.g[0] = 50;
    s.big[199] = 6;
    #assert(d.g[0] == 1 && d.big[199] == 5);
    take(&mut d, &s);
    #assert(d.g[0] == 50 && d.big[199] == 6);
    s.g = copy(s.g);
    s.big = copy(s.big);
    #assert(sum(copy(s.big), bump(&mut s)) == 7 && s.big[199] == 106);
    r := &s;
    p := copy(*r);
    q := pair(r);
    #assert(p.big[199] == r.big[199] && q.g[0] == 50 && TWIN == 3 && copy(5) == 5);
    match (copy(s.o)) { .Some(v) => { #assert(v[1] == 9); }, .None => { #assert(false); } }
    mut now: [4]u32 = [0; 4];
    critical { now = copy(shared); shared[0] = 1; }
    #assert(now[0] == 3);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "a.alloy"
            path.write_text(source)
            self.assertIn("PASS t", self.run_tool("test", path))
            for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
                for level in ("-O0", "-O2"):
                    self.run_tool("object", level, "--target=" + target, path, Path(tmp) / "a.o")
            (Path(tmp) / "token.alloy").write_text(
                "#opaque Token :: struct { id: u32; }\nsame :: (t: &Token) -> Token { return copy(*t); }\n")
            head = '#import "token.alloy";\n'
            path.write_text(head + "f :: (t: &Token) -> Token { return same(t); }\n")
            self.run_tool("check", path)
            for code in ("f :: (t: &Token) -> Token { return copy(*t); }",
                         "H :: struct { a: [2]Option(Token); } f :: (h: &H) -> H { return copy(*h); }",
                         "#generic(T: type) dup :: (x: &T) -> T { return copy(*x); } "
                         "f :: (t: &Token) -> Token { return dup(t); }"):
                path.write_text(head + code + "\n")
                with self.subTest(code=code):
                    self.assertIn("cannot copy 'Token', which is opaque outside its module",
                                  self.run_tool("check", path, code=1))
        types = "P :: struct { a: u32; b: u32; } T :: struct { id: u32; } free_t :: (t: &mut T) {} " \
                "#impl Drop for T { drop = free_t; } W :: struct { t: [2]Option(T); }\n"
        for code, error in (
                ("f :: (w: &W) { x := copy(w.t); }", "cannot copy 'T', which has a destructor"),
                ("f :: (x: &P) { y := copy(x); }", "copy takes the value itself, as in copy(*x)"),
                ("f :: (x: &mut P) { y := copy(x); }", "copy takes the value itself, as in copy(*x)"),
                ("f :: (x: []u8) { y := copy(x); }", "cannot copy a borrow"),
                ("R :: struct { r: &u32; } f :: (x: &u32) { a := R.{x}; b := copy(a); }", "cannot copy a borrow"),
                ("f :: (p: P) { y := copy(p, 1); }", "copy takes one argument"),
                ("g :: () {} f :: () { copy(g()); }", "copy requires a value"),
                ("f :: () { x := #soa [P.{1, 2}]; y := copy(x[0]); }", "copy cannot take a whole #soa row"),
                ("f :: (p: P) { mut q := p; r := &mut q; s := copy(q); r.a = 1; }", "access conflicts with an active borrow"),
                ("f :: (p: P) { q := p; s := copy(p); }", "use of moved value"),
                ("#protected s: [2]u32 = [0; 2]; f :: () { x := copy(s); }", "protected state requires a critical section"),
                ("f :: (copy: *(u32) -> u32) -> u32 { return #unsafe copy(1); }",
                 "to call the function pointer write (copy)(...), as copy(x) copies a value")):
            with self.subTest(code=code):
                self.assertIn(error, self.run_tool("check", "-", text=types + code, code=1))
        # Reading beside a shared borrow is fine, and own functions come first.
        self.run_tool("check", "-", text=types + "f :: (p: P) -> u32 { r := &p; s := copy(p); return r.a + s.a; }")
        self.assertIn("PASS t", self.run_tool("test", "-", text="copy :: (x: i32) -> i32 { return x * 2; } "
                                              "#test t :: () { #assert(copy(2) == 4); }"))

    def test_leading_zeros(self):
        source = """
slow :: (x: u64, width: u64) -> u32 {
    mut n: u64 = 0;
    while (n < width && ((x >> (width - 1 - n)) & 1) == 0) { n += 1; }
    return narrow(u32, n);
}
FIXED :: #run leading_zeros(16);
WIDE: [2]u32 = [#run leading_zeros(wrap(u64, 0)), #run leading_zeros(wrap(u64, 1))];
#test t :: () {
    #assert(FIXED == 27 && WIDE[0] == 64 && WIDE[1] == 63 && leading_zeros(1) == 31);
    mut x: u64 = 0x9E3779B97F4A7C15;
    for (j in 0..64) {
        i := wrap(u64, j);
        y := x >> i;
        #assert(leading_zeros(y) == slow(y, 64));
        low := wrap(u32, y >> 32) >> wrap(u32, i % 32);
        #assert(leading_zeros(low) == slow(widen(u64, low), 32));
    }
    x = 0;
    #assert(leading_zeros(x) == 64 && leading_zeros(wrap(u32, x)) == 32);
    #assert(leading_zeros(wrap(usize, x)) == wrap(u32, size_of(usize)) * 8);
}
#export nlz :: (x: u32) -> u32 { return leading_zeros(x); }
"""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "a.alloy"
            path.write_text(source)
            self.assertIn("PASS t", self.run_tool("test", path))
            for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
                for level in ("-O0", "-O2"):
                    self.run_tool("object", level, "--target=" + target, path, Path(tmp) / "a.o")
        for code, error in (
                ("f :: (x: i32) -> u32 { return leading_zeros(x); }", "leading_zeros requires u32, u64 or usize"),
                ("f :: (x: u8) -> u32 { return leading_zeros(x); }", "leading_zeros requires u32, u64 or usize"),
                ("f :: () -> u32 { return leading_zeros(); }", "leading_zeros takes one argument"),
                ("f :: (leading_zeros: *(u32) -> u32) -> u32 { return #unsafe leading_zeros(1); }",
                 "as leading_zeros(x) counts zero bits")):
            with self.subTest(code=code):
                self.assertIn(error, self.run_tool("check", "-", text=code, code=1))

    def test_compile_time_table(self):
        """A window computed by #run has the integers that C computes."""
        source = """
PI: f64 : 3.14159265358979323846;
cosine :: (angle: f64) -> f64 {
    mut sum := 1.0;
    mut term := 1.0;
    for (i in 1..20) {
        n := widen(f64, i * 2);
        term = -term * angle * angle / (n * (n - 1.0));
        sum += term;
    }
    return sum;
}
hann :: () -> [64]i16 {
    mut out: [64]i16 = [0; 64];
    for (i in 0..64) {
        x := 0.5 * (1.0 - cosine(2.0 * PI * widen(f64, i) / 63.0));
        out[i] = narrow(i16, trunc(x * 32767.0 + 0.5));
    }
    return out;
}
HANN :: #run hann();
#export window :: (i: u32) -> i16 { return HANN[i]; }
"""
        driver = """#include <math.h>
#include <stdint.h>
int16_t window(uint32_t);
int main(void) {
    for (int i = 0; i < 64; ++i)
        if (window(i) != (int16_t)(0.5 * (1.0 - cos(2.0 * 3.14159265358979323846 * i / 63.0)) * 32767.0 + 0.5)) return i + 1;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "a.alloy").write_text(source)
            (root / "main.c").write_text(driver)
            self.run_tool("object", root / "a.alloy", root / "a.o")
            subprocess.run(["clang", root / "main.c", root / "a.o", *math, "-o", root / "a"], check=True, timeout=30)
            self.assertEqual(subprocess.run([root / "a"], timeout=5).returncode, 0)

    def test_narrow_traps(self):
        for value, code in ((255, 0), (256, 1), (0xFFFFFFFF, 1)):
            source = f"#test t :: () {{ x: u32 = {value}; #assert(narrow(u8, x) == 255); }}"
            output = self.run_tool("test", "-", text=source, code=code)
            self.assertEqual("value does not fit in narrower type" in output, code == 1)
        for value, code in ((127, 0), (128, 1), (-128, 0), (-129, 1), (-2147483648, 1)):
            source = f"#test t :: () {{ x: i32 = {value}; #assert(widen(i32, narrow(i8, x)) == x); }}"
            output = self.run_tool("test", "-", text=source, code=code)
            self.assertEqual("value does not fit in narrower type" in output, code == 1)
        # At run time and at compile time, for every pair of types at the edges.
        limits = {f"{s}{b}": (-(1 << b - 1) if s == "i" else 0, (1 << b - (s == "i")) - 1)
                  for s in "iu" for b in (8, 16, 32, 64)}
        good, bad = [], []
        for source, (low, high) in limits.items():
            for to, (least, most) in limits.items():
                if int(to[1:]) > int(source[1:]):
                    continue
                for x in {low, -1, 0, 1, least - 1, least, most, most + 1, high}:
                    if low <= x <= high:
                        (good if least <= x <= most else bad).append((source, to, x))
        functions = "".join(f"{a}_{b} :: (x: {a}) -> {b} {{ return narrow({b}, x); }}\n"
                            for a in limits for b in limits if int(b[1:]) <= int(a[1:]))
        checks = "".join(f"#assert({a}_{b}({x}) == {x}); K{i}: {b} : #run {a}_{b}({x}); #assert(K{i} == {x});\n"
                         for i, (a, b, x) in enumerate(good))
        self.assertIn("1 passed", self.run_tool("test", "-", text=f"{functions}#test t :: () {{ {checks} }}"))
        traps = "".join(f"#test t{i} :: () {{ {a}_{b}({x}); }}\n" for i, (a, b, x) in enumerate(bad))
        output = self.run_tool("test", "-", text=functions + traps, code=1)
        self.assertIn(f"0 passed, {len(bad)} failed", output)
        for a, b, x in bad:
            self.assertIn("does not fit", self.run_tool("check", "-", code=1, text=f"{functions}X :: #run {a}_{b}({x});"))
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
            mixed :: (x: u8) -> i16 { return widen(i16, x); }
            small :: (x: i16) -> f32 { return widen(f32, x); }
            large :: (x: u32) -> f64 { return widen(f64, x); }
            double :: (x: f32) -> f64 { return widen(f64, x); }
            MIXED: i16 : #run mixed(255);
            SMALL: f32 : #run small(-32768);
            LARGE: f64 : #run large(0xFFFFFFFF);
            DOUBLE: f64 : #run double(0.1f);
            #test t :: () {
                #assert(wide(-5) == -5 && wide(127) == 127 && AT_BUILD == -5 && LOW == -5);
                #assert(same(-7) == -7 && size(-7) == -7);
                #assert(mixed(255) == 255 && MIXED == 255);
                #assert(small(-32768) == -32768.0 && SMALL == -32768.0);
                #assert(large(0xFFFFFFFF) == 4294967295.0 && LARGE == 4294967295.0);
                #assert(double(0.1f) == DOUBLE && DOUBLE != 0.1 && double(0.5f) == 0.5);
            }
        """
        self.assertIn("1 passed", self.run_tool("test", "-", text=source))
        self.assertIn("sext i8", self.run_tool("ir", target, "-", text=source))

    def test_low_byte(self):
        """The check of a masked value disappears."""
        source = f'#import "{repo.as_posix()}/std/bits.alloy"; #export f :: (x: u32) -> u8 {{ return low_byte(x); }}'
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
