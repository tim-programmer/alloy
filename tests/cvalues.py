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

    def test_size_t(self):
        """size_t of C is usize, also through typedefs and inside other types."""
        (self.root / "sizes.h").write_text("""
#include <stddef.h>
#include <stdint.h>
typedef size_t length_t;
typedef const length_t fixed_t;
typedef length_t pair_t[2];
typedef size_t (*measure_t)(const size_t *, length_t);
struct block { size_t used; pair_t ends; length_t *next; measure_t measure; uint32_t word; unsigned long plain; };
void *memset(void *to, int value, size_t count);
size_t total(fixed_t first, const length_t *all, size_t **out, size_t *grid);
measure_t pick(size_t (*callback)(size_t), const pair_t *both);
uint32_t word(uint32_t x);
ptrdiff_t gap(uintptr_t x);
""")
        good = """
#c_import "sizes.h";
State :: struct { a: u64; b: u8; }
half :: (p: *usize, n: usize) -> usize { return #unsafe *p / n; }
twice :: (n: usize) -> usize { return n * 2; }
#export f :: (items: []u8) -> usize {
    mut state := State.{1, 2};
    #unsafe memset(&mut state, 0, size_of(State));
    mut count: usize = items.len;
    mut place: *mut usize = null;
    mut grid: [2]usize = [1, 2];
    mut b := block.{count, [1, 2], place, &half, 7, 8};
    b.used = size_of(block);
    chosen: *(*usize, usize) -> usize = #unsafe pick(&twice, &grid);
    _ := chosen;
    return #unsafe total(b.used, &count, &mut place, &mut grid[0]) + b.ends[1];
}
"""
        for target in ((), *(("--target=" + name,) for name in embedded)):
            self.invoke("check", good, *target)
            for body, error in [
                    ("n: u32 = 8; #unsafe total(n, null, null, null);", "expected usize, found u32"),
                    ("n: usize = 8; _ := #unsafe word(n);", "expected u32, found usize"),
                    ("n: u64 = #unsafe total(1, null, null, null);", "expected u64, found usize")]:
                self.invoke("check", '#c_import "sizes.h"; f :: () { ' + body + " }", *target, error=error)
        # An Alloy definition of such a function has to take usize as well.
        (self.root / "own.h").write_text("#include <stddef.h>\nsize_t own(size_t n);\n")
        self.invoke("check", '#c_import "own.h"; #export own :: (n: usize) -> usize { return n; }')
        self.invoke("check", '#c_import "own.h"; #export own :: (n: u64) -> usize { return n; }', error="own")
        # Another type of that name is what it is. Clang for Windows has a size_t before any header.
        (self.root / "own.h").write_text("typedef unsigned short size_t;\nsize_t own(size_t n);\n")
        self.invoke("check", '#c_import "own.h"; f :: (n: u16) -> u16 { return #unsafe own(n); }',
                    "--target=" + embedded[0])
        # Parameters of a function pointer are what C adjusts them to.
        (self.root / "own.h").write_text("""
#include <stddef.h>
typedef size_t pair_t[2];
typedef void call_t(volatile size_t v, size_t *const p);
void a(void (*cb)(volatile int v, int *volatile p, const int c));
void b(void (*cb)(size_t x[2], const size_t y[], const pair_t z, size_t w[][2]));
void c(void (*cb)(size_t inner(size_t)));
void d(call_t *cb);
""")
        for name, type in (("a", "i32, *mut i32, i32"), ("b", "*mut usize, *usize, *usize, *mut [2]usize"),
                           ("c", "*(usize) -> usize"), ("d", "usize, *mut usize")):
            self.invoke("check", f'#c_import "own.h"; f :: (cb: *({type})) {{ #unsafe {name}(cb); }}')
        # Volatile elements stay an error behind a typedef.
        (self.root / "own.h").write_text("typedef int pair[2];\nstruct regs { volatile pair p; };\n")
        self.invoke("check", '#c_import "own.h"; f :: (r: &regs) {}', error="is a volatile value")

    def test_array_parameters(self):
        """An array parameter is a pointer in C, and the same goes for a function."""
        (self.root / "arrays.h").write_text("""
#include <stddef.h>
typedef int pair_t[2];
struct item { int a, b; };
int sum(int p[4]);
void scale(int p[], int by);
int both(const pair_t p, size_t n, const size_t sizes[n]);
int corner(int grid[][2], struct item items[static 2]);
int apply(int call(int), volatile int x);
int fill(int p[3], const unsigned char text[]);
int run(void);
""")
        (self.root / "arrays.c").write_text("""
#include "arrays.h"
int sum(int p[4]) { p[0]++; return p[0] + p[1] + p[2] + p[3]; }
void scale(int p[], int by) { p[0] *= by; p[1] *= by; }
int both(const pair_t p, size_t n, const size_t sizes[n]) { return p[0] + p[1] + (int)sizes[n - 1]; }
int corner(int grid[][2], struct item items[static 2]) { items[1].b = 5; return grid[1][1]; }
int apply(int call(int), volatile int x) { return call(x); }
int main(void) {
    int p[3] = {0};
    if (fill(p, (const unsigned char *)"ab") != 'b' || p[0] != 7 || p[2] != 9) return 20;
    return run();
}
""")
        source = """
#c_import "arrays.h";
next :: (x: i32) -> i32 { return x + 1; }
#export fill :: (p: *mut i32, text: *u8) -> i32 {
    #unsafe {
        items := p[mut 0..3];
        items[0] = 7; items[2] = 9;
        return widen(i32, text[0..2][1]);
    }
}
#export run :: () -> i32 {
    mut four: [4]i32 = [1, 2, 3, 4];
    if (#unsafe sum(&mut four[0]) != 11 || four[0] != 2) { return 1; }
    #unsafe scale(&mut four[2], 10);
    if (four[2] != 30 || four[3] != 40 || four[1] != 2) { return 2; }
    sizes: [3]usize = [1, 2, 3];
    if (#unsafe both(&four[0], sizes.len, &sizes[0]) != 7) { return 3; }
    mut grid: [2][2]i32 = [[1, 2], [3, 4]];
    mut items: [2]item = [item.{1, 2}, item.{3, 4}];
    if (#unsafe corner(&mut grid[0], &mut items[0]) != 4 || items[1].b != 5) { return 4; }
    if (#unsafe apply(&next, 4) != 5) { return 5; }
    return 0;
}
"""
        obj, exe = self.root / "main.o", self.root / "main.exe"
        for level in ("-O0", "-O2"):
            self.invoke("object", source, level, output=[obj])
            subprocess.run(["clang", self.root / "arrays.c", obj, "-o", exe], check=True, timeout=30)
            self.assertEqual(subprocess.run([exe], timeout=10).returncode, 0)
        for target in embedded:
            self.invoke("object", source, "--target=" + target, output=[obj])
        self.invoke("check", '#c_import "arrays.h"; f :: () { _ := #unsafe sum([1, 2, 3, 4]); }', error="expected *mut i32")
        self.invoke("check", '#c_import "arrays.h"; #export sum :: (p: [4]i32) -> i32 { return p[0]; }',
                    error="parameter 1 of sum is [4]i32, but in its C prototype *mut i32")
        (self.root / "arrays.h").write_text("void f(volatile int p[2]);\nvoid g(int n, int p[n][n]);\n")
        self.invoke("check", '#c_import "arrays.h"; t :: () { #unsafe f(null); }', error="points to a volatile value")
        self.invoke("check", '#c_import "arrays.h"; t :: () { #unsafe g(1, null); }',
                    error="C function g cannot be imported: parameter 2 points to a value of the C type int[n]")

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
