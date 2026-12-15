"""References as void pointers, sizes from signed integers and the long of C."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

compiler = Path(sys.argv.pop(1)).resolve()
embedded = ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi")
header = """#include <stddef.h>
struct pair { long a; unsigned long b; };
long scale(long x);
unsigned long wide(void);
void fill(void *p, int c, int n);
int sum(const void *p, int n);
typedef int (*reader)(const void *p, int n);
"""
driver = """#include "api.h"
#include <string.h>
long scale(long x) { return x + (1L << 18); }
unsigned long wide(void) { return ~0UL; }
void fill(void *p, int c, int n) { memset(p, c, n); }
int sum(const void *p, int n) { int s = 0; while (n--) s += ((const unsigned char *)p)[n]; return s; }
int voids(void);
int longs(void);
long twice(long x);
int main(void) { return voids() + 10 * longs() + 100 * (twice(1L << 20) != 1L << 21); }
"""
program = """#c_import "api.h";
Thing :: struct { a: u32; b: u32; }
#trait Named { id :: (x: &Self) -> i32; }
long_id :: (_x: &c_long) -> i32 { return 7; }
#impl Named for c_long { id = long_id; }
#generic(T: type) Box :: struct { v: T; }
#generic(T: Named) name :: (x: &T) -> i32 { return T.id(x); }
#run { #insert "REFLECTED: usize : " + str(type_info(c_long).size) + ";"; }
SHIFT: c_long : 1 << 18;
mut total: c_ulong = 3;
#unsafe each :: (p: *void, n: i32) -> i32 { return #unsafe sum(p, n); }
#export voids :: () -> i32 {
    mut t := Thing.{1, 2};
    #unsafe fill(&mut t, 1, 8);
    if (t.a != 0x01010101 || t.b != t.a) { return 1; }
    if (#unsafe sum(&t, 8) != 8 || #unsafe sum(&mut t, 4) != 4) { return 2; }
    if (#unsafe each(&t.b, 4) != 4) { return 3; }
    mut w: [3]u16 = [1, 1, 1];
    #unsafe fill(&mut w[1], 0, 2);
    if (#unsafe sum(&w, 6) != 2) { return 4; }
    read: *(*void, i32) -> i32 = #unsafe &sum;
    if (#unsafe read(&w, 2) != 1) { return 5; }
    return 0;
}
#export twice :: (x: c_long) -> c_long { return x * 2; }
#export longs :: () -> i32 {
    x: c_long = 12;
    if (#unsafe scale(x) != x +% SHIFT || REFLECTED != size_of(c_long)) { return 1; }
    p := pair.{x, narrow(c_ulong, x)};
    if (size_of(pair) != 2 * size_of(c_long) || p.b != 12) { return 2; }
    b := Box(c_long).{4};
    if (b.v != 4 || name(&x) != 7) { return 3; }
    i: i32 = 5; u: u32 = 6; big: i64 = 7;
    sum := narrow(c_long, i) + narrow(c_long, u) + narrow(c_long, big) + widen(c_long, i);
    if (sum != 23 || narrow(i32, sum) != 23 || widen(i64, sum) != 23) { return 4; }
    if (#unsafe wide() != ~narrow(c_ulong, 0) || #unsafe total != 3) { return 5; }
    return 0;
}
"""
sizes = """
to_size :: (i: i32) -> usize { return narrow(usize, i); }
FIVE: usize : narrow(usize, 5);
NINE :: #run to_size(9);
#test keeps :: () {
    i: i16 = 300; u: u8 = 200; z: usize = 70; s: isize = -70;
    #assert(to_size(7) == 7 && FIVE == 5 && NINE == 9);
    #assert(narrow(usize, i) == 300 && narrow(isize, -i) == -300 && narrow(isize, u) == 200);
    #assert(narrow(u64, z) == 70 && narrow(i64, z) == 70 && narrow(i64, s) == -70 && narrow(usize, 2147483647) == 2147483647);
}
"""


class CValues(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="alloy c ")
        self.root = Path(self.tmp.name)
        (self.root / "api.h").write_text(header)
        (self.root / "main.c").write_text(driver)

    def tearDown(self):
        self.tmp.cleanup()

    def invoke(self, mode, source, *args, error=None, output=()):
        path = self.root / "main.alloy"
        path.write_text(source)
        result = subprocess.run([compiler, mode, *args, path, *output], text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, int(error is not None), (source, result))
        if error:
            self.assertIn(error, result.stdout + result.stderr)

    def test_c(self):
        obj, exe = self.root / "main.o", self.root / "main.exe"
        for level in ("-O0", "-O2"):
            self.invoke("object", program, level, output=[obj])
            subprocess.run(["clang", self.root / "main.c", obj, "-o", exe], check=True, timeout=30)
            self.assertEqual(subprocess.run([exe], timeout=10).returncode, 0)
        for target in embedded:
            self.invoke("object", program, "--target=" + target, output=[obj])

    def test_sizes(self):
        self.invoke("test", sizes)
        for target in embedded:
            self.invoke("check", sizes, "--target=" + target)
        lost = "value does not fit in narrower type"
        for type, value in (("usize", "i32 = -1"), ("usize", "i8 = -128"), ("usize", "i64 = -1"), ("isize", "u64 = 1 << 63")):
            source = f"#test t :: () {{ x: {value}; y := narrow({type}, x); #assert(y == y); }}"
            with self.subTest(source=source):
                self.invoke("test", source, error=lost)
            source = f"f :: () -> {type} {{ x: {value}; return narrow({type}, x); }} X :: #run f();"
            for target in ((), ("--target=" + embedded[0],)):
                self.invoke("check", source, *target, error=lost)

    def test_errors(self):
        declare = '#foreign "C" { put :: (p: *mut void); get :: (p: *void); two :: (p: *mut void, q: *void); text :: (p: *u8); } T :: struct { a: u32; }\n'
        for source, error in [
            ("f :: (t: &T) { #unsafe put(t); }", "expected *mut void, found &T"),
            ("f :: (t: &T) { get(t); }", "call requires #unsafe"),
            ("safe :: (_p: *void) {} f :: (t: &T) { safe(t); }", "a reference becomes a raw pointer only in a call to an unsafe function"),
            ("f :: (t: &T) { #unsafe text(t); }", "expected *u8, found &T"),
            ("f :: (t: &T) { p: *void = t; }", "expected *void, found &T"),
            ("f :: (t: &mut T) { #unsafe two(&mut t.a, &t.a); }", "borrow"),
            ("f :: (s: []u8) { #unsafe get(s); }", "expected *void, found []u8"),
            ("f :: (x: u32) -> u64 { return narrow(u64, x); }", "narrow requires a type without widening"),
            ("c_long :: struct { a: u32; }", "c_long"),
        ]:
            with self.subTest(source=source):
                self.invoke("check", declare + source, error=error)


unittest.main()
