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
        self.assertIn("define internal float @max_float", self.invoke(sample, "ir"))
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

    def test_constant_arguments(self):
        source = (Path(__file__).resolve().parent / "arguments.alloy").read_text()
        self.assertIn("1 passed, 0 failed", self.invoke(source, "test"))
        shared = """
            #generic(T: type) One :: struct { a: T; }
            #generic(T: type, C: usize) Many :: struct { items: [C]T; }
        """
        constant = "generic argument requires a constant integer expression"
        for src, error in [
            # A parameter must not fall back to the constant it hides.
            ("N :: 2; f :: (N: usize) -> usize { return size_of(One([N]u8)); }", constant),
            ("A :: 1 - 2; f :: () -> usize { return size_of(One([A]u8)); }", constant),
            ("A: f32 : 1.5; f :: () -> usize { return size_of(Many(u8, A)); }", constant),
            ("f :: () -> usize { n := 2; return size_of(Many(u8, n)); }", "matching type or integer"),
            ("#generic(C: usize) g :: () -> usize { return size_of(One([C - 4]u8)); } #insert g(1) as h;",
             "array length requires"),
        ]:
            with self.subTest(src=src):
                self.invoke(shared + src, error=error)

    def test_unused(self):
        # Code without an instance is checked as far as no argument can fix it.
        shared = """
            Point :: struct { x: i32; y: i32; }
            Color :: enum { Red, Green }
            #trait Port { read :: (p: &Self) -> u32; write :: (p: &mut Self, v: u32); }
            add :: (a: i32, b: i32) -> i32 { return a + b; }
            #generic(T: type, N: usize) Box :: struct { items: [N]T; used: usize; }
            #generic(T: type) #opaque Cell :: struct { value: T; }
        """
        def generic(body, params="T: Port", args="p: &mut T"):
            return f"{shared}#generic({params}) f :: ({args}) {{ {body} }}"
        for body, error in [
            ("a := missing;", "unknown name 'missing'"),
            ("if (true) { a := 1; } b := a;", "unknown name 'a'"),
            ("a := a;", "unknown name 'a'"),
            ("a: Missing = p;", "unknown type 'Missing'"),
            ("a := Missing.{1};", "unknown struct type"),
            ("a := Missing(u8).{1};", "unknown generic struct"),
            ("a := Point.{1, 2}; b := a.z;", "unknown field 'z'"),
            ("a := Point.{1};", "wrong number of struct fields"),
            ("a := Cell(T).{1, 2};", "wrong number of struct fields"),
            ("a := Color.Blue;", "unknown enum member"),
            ("T.close(p);", "method not in trait bounds"),
            ("T.write(p);", "expected 2 arguments, found 1"),
            ("a := add(1);", "expected 2 arguments, found 1"),
        ]:
            with self.subTest(body=body):
                self.invoke(generic(body), error=error)
        self.invoke(generic("b.size += 1;", "T: type, N: usize", "b: &mut Box(T, N)"), error="unknown field 'size'")
        self.invoke(shared + "#generic(T: type) S :: struct { x: Missing; }", error="unknown type 'Missing'")
        self.invoke("#trait A { f :: () -> u32 { return missing; } }", error="unknown name 'missing'")
        self.invoke("#trait A { f :: () -> u32 { return Self.g(); } }", error="unknown trait method")
        # An error that depends on the argument waits for an instance.
        self.invoke(generic("b := a + 1; c := a.x;", "T: type", "a: T"))
        self.invoke(generic("""
            for (i in 0..b.items.len) { b.used += i; }
            #for field in type_info(T).fields { n := field.name; o := field.offset; v := b.items[0].[field]; }
            match (c) { .Some(x) => { y := x; }, .None => { } }
            z := offset_of(Box(T, N), used) + N;
        """, "T: type, N: usize", "b: &mut Box(T, N), c: Option(T)"))
        self.invoke(generic("o.write(T.read(&*p));", "T: Port", "p: &T, o: &mut dyn Port"))
        # The parameter of Box has nothing to do with a type of that name.
        self.invoke("""
            T :: struct { a: u8; }
            #generic(T: type) Box :: struct { item: T; }
            #generic(U: type) f :: (b: &Box(U)) { v := b.item.other; }
        """)
        # All of them are reported, together with other errors.
        result = subprocess.run([compiler, "check", "-"], input=generic("a := one; b := two;") + " g :: () { three(); }",
                                text=True, capture_output=True)
        for name in ("one", "two", "three"):
            self.assertIn(f"'{name}'", result.stderr)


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
