from pathlib import Path
import subprocess
import sys
import unittest

compiler = sys.argv.pop(1)
sample = (Path(__file__).resolve().parents[1] / "examples/generics.alloy").read_text()


class Generics(unittest.TestCase):
    def invoke(self, src, mode="check", error=None):
        result = subprocess.run([compiler, mode, "-"], input=src, text=True,
                                capture_output=True, timeout=10)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def test_specialize(self):
        self.assertIn("PASS generated", self.invoke(sample, "test"))
        expanded = self.invoke(sample, "expand")
        self.assertNotIn("(generic", expanded)
        self.assertIn("(struct Bytes", expanded)
        self.assertIn("(function max_byte", expanded)
        self.assertIn("define float @max_float", self.invoke(sample, "ir"))
        self.invoke("""
            #insert fact(i32) as factorial;
            #generic(T: type)
            fact :: (x:T) -> T {
                if (x == 0) { return 1; }
                return x * fact(x - 1);
            }
            #assert(factorial(5) == 120);
        """)

    def test_generated_safety(self):
        for src, error in [
            ("#insert unknown(i32) as bad;", "unknown generic"),
            ("#insert larger(i32, f32) as bad;", "number of generic"),
            ("#insert Buffer(u8, f32) as bad;", "matching type"),
            ("#insert larger(bool) as bad;", "invalid operands"),
            ("#insert larger(u32) as max_byte;", "duplicate declaration"),
            ("#generic(T:type) f :: (x:T) { x = x; } #insert f(i32) as g;", "immutable"),
            ("#generic(N:usize) f :: (o:Option(u32)) { match (o) { .Some(N) => {}, .None => {} } }"
             " #insert f(7) as g;", "shadows generic parameter"),
            ("#generic(T:type) f :: (x:T) { p:= &x; y:=x; p.data[0]; } #insert f(Bytes) as g;", "active borrow"),
            ("#generic(T:type) f :: (x:T) { *x; } #insert f(*i32) as g;", "requires #unsafe"),
        ]:
            with self.subTest(src=src):
                self.invoke(sample + src, error=error)


# A struct whose fields are private to this text, and functions over it.
PAIR = """
#generic(T: type, N: usize)
Pair :: struct { items: [N]T; extra: T; }
#generic(T: type, N: usize)
make :: (items: [N]T, v: T) -> Pair(T, N) { return Pair(T, N).{items, v}; }
#generic(T: type, N: usize)
swap_extra :: (p: &mut Pair(T, N), v: T) -> T { return #exchange(&mut p.extra, v); }
#generic(T: type, N: usize)
size :: (p: &Pair(T, N)) -> usize { return N; }
#generic(T: type)
same :: (a: T, b: T) -> bool { return a == b; }
"""


class AppliedTypes(Generics):
    test_specialize = test_generated_safety = None

    def test_inference(self):
        self.assertIn("PASS t", self.invoke(PAIR + """
            Wide :: struct { p: Pair(u8, 4); q: [2]Pair(u16, 1); }
            #test t :: () {
                mut w := Wide.{Pair(u8, 4).{[1, 2, 3, 4], 5}, [Pair(u16, 1).{[1], 2}, Pair(u16, 0x1).{[3], 4}]};
                // The literal takes its type from the struct.
                #assert(swap_extra(&mut w.p, 9) == 5 && w.p.extra == 9);
                #assert(size(&w.p) == 4 && size(&w.q[1]) == 1);
                // A call that has no type yet does not hold up the first argument.
                swap_extra(&mut w.p, size_byte(&w.q[0]));
                #assert(w.p.extra == 1);
                #assert(same(swap_extra(&mut w.p, 1), 1));
            }
            #generic(T: type, N: usize)
            size_byte :: (p: &Pair(T, N)) -> u8 { return N; }
        """, "test"))

    def test_names(self):
        # An inserted name and the applied form are one type, in any order.
        self.invoke(PAIR + """
            f :: (p: Bytes) -> Pair(u8, 4) { return p; }
            g :: (n: Nest) -> Pair(Pair(u8, 4), 2) { return n; }
            h :: (a: [2]Pair(uint, 4)) -> [2]Pair(u32, 4) { return a; }
            #insert Pair(Pair(u8, 4), 2) as Nest;
            #insert Pair(u8, 4) as Bytes;
            #insert make(i32, 2) as make_pair;
            k :: () -> i32 { mut p := make_pair([1, 2], 3); swap_extra(&mut p, 4); return p.extra; }
        """)
        self.invoke(PAIR + "#insert Pair(u8, 4) as A; #insert Pair(u8, 4) as B; f :: (a: A, b: &B) { size(b); }",
                    error="several #insert declarations name this type")
        self.invoke(PAIR + "#insert Pair(u8, 4) as A; #insert Pair(u8, 4) as B; f :: (a: A) -> A { return a; }")

    def test_compound_arguments(self):
        self.assertIn("PASS t", self.invoke(PAIR + """
            #generic(T: type)
            Cell :: struct { item: Option(T); }
            #generic(T: type)
            take :: (c: &mut Cell(T)) -> Option(T) { return #exchange(&mut c.item, .None); }
            #test t :: () {
                mut a := Cell([2]u8).{.Some([1, 2])};
                mut b := Cell(Cell(u16)).{.Some(Cell(u16).{.Some(7)})};
                match (take(&mut a)) { .Some([x, y]) => { #assert(x == 1 && y == 2); }, .None => { #assert(false); }, }
                match (take(&mut b)) { .Some(c) => { mut inner := c; match (take(&mut inner)) {
                    .Some(n) => { #assert(n == 7); }, .None => { #assert(false); }, } }, .None => { #assert(false); }, }
                match (take(&mut a)) { .Some(_) => { #assert(false); }, .None => {}, }
            }
        """, "test"))

    def test_errors(self):
        for src, error in [
            ("f :: (p: Missing(u8)) { }", "unknown generic struct"),
            ("f :: (p: make(u8, 4)) { }", "unknown generic struct"),
            ("f :: (p: Pair(u8)) { }", "wrong number of generic arguments"),
            ("f :: (p: Pair(4, u8)) { }", "expected matching type or integer generic argument"),
            ("f :: (p: &Pair(u8, 4)) -> &Pair(u8, 5) { return p; }", "expected &Pair(u8, 5), found &Pair(u8, 4)"),
            ("f :: (p: &mut Pair(u8, 4)) { swap_extra(p, 256); }", "out of range"),
            ("f :: (p: &mut Pair(u8, 4), v: u16) { swap_extra(p, v); }", "expected u8, found u16"),
            ("f :: (p: &u8) { size(p); }", "cannot infer generic arguments"),
            ("#generic(N: usize) none :: () -> Pair(u8, N) { return none(); } f :: () { none(); }", "cannot infer generic arguments"),
            ("#generic(T: type) Grow :: struct { next: *Grow([1]T); } f :: (g: Grow(u8)) { }", "limit exceeded"),
            ("#generic(T: type) Self_ :: struct { next: Self_(T); } f :: (g: Self_(u8)) { }", "infinite size"),
            ("#trait Mark { } #generic(T: Mark) M :: struct { v: T; } f :: (m: M(u8)) { }", "does not implement 'Mark'"),
        ]:
            with self.subTest(src=src):
                self.invoke(PAIR + src, error=error)
        self.invoke("f :: (p: Missing(u8)) { }", error="unknown generic struct")


if __name__ == "__main__":
    unittest.main()
