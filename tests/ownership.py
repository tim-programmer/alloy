import subprocess
import sys
from pathlib import Path
import unittest

compiler = sys.argv.pop(1)
prelude = """
Token :: struct { number: int; }
take :: (token: Token) {}
inspect :: (token: &Token) -> int { return token.number; }
"""


class Ownership(unittest.TestCase):
    def check(self, body, error=None, extra=""):
        source = prelude + extra + "f :: (flag: bool) {" + body + "}"
        result = subprocess.run([compiler, "check", "-"], input=source,
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)

    def test_borrows(self):
        start = "mut x := 0;"
        for body in [
            "p := &x; x += 1; *p;",
            "p := &mut x; q := &mut x; *p = 1;",
            "p := &mut x; x; *p;",
            "p := &x; q := p; x = 0; *q;",
            "p := &mut x; q := &*p; *p = 1; *q;",
            "p := &x; while (flag) { *p; x = 1; }",
            "p := &x; #unsafe { x += 1; } *p;",
        ]:
            with self.subTest(body=body):
                self.check(start + body, "active borrow")
        self.check(start + "p := &x; *p; x += 1; q := &mut x; *q = 2; x;")
        self.check(start + "p := &x; q := &x; *p; *q;")
        self.check(start + "pair(&mut x, &x);", "active borrow",
                   "pair :: (a: &mut int, b: &int) {}")
        self.check("mut t := Token.{1}; p := &t; take(t); inspect(p);", "active borrow")
        self.check(start + "p := &mut x; put(p); x;",
                   extra="put :: (v: &mut int) { *v = 1; }")

    def test_return_origin(self):
        identity = "id :: (x: &int) -> &int { return x; }"
        self.check("mut x := 1; r := id(&x); x += 1; *r;", "active borrow", identity)
        self.check("mut x := 1; r := id(&x); *r; x += 1;", extra=identity)
        self.check("", "escapes", "bad :: (x: &int) -> &int { y := 2; return &y; }")
        self.check("", extra="second :: (x: &int,y: &int) -> &int { return y; }")
        self.check("", "ambiguous", '#foreign "C" { pick :: (x:&int,y:&int) -> &int; }')
        self.check("", "reference input", "bad :: () -> &int { x := 1; return &x; }")

    def test_inferred_origins(self):
        forward = """
        pick :: (x:&int,y:&int) -> &int { v:=second(y,x); return &*v; }
        second :: (x:&int,y:&int) -> &int { return y; }
        """
        start = "mut a:=1; mut b:=2; r:=pick(&a,&b);"
        self.check(start + "b+=1; *r;", extra=forward)
        self.check(start + "a+=1; *r;", "active borrow", forward)
        for source in [
            "pick :: (x:&int,y:&int) -> &int { if (*x==0) { return y; } return x; }",
            "pick :: (x:&int,y:&int) -> &int { if (*x==0) { return x; } return flip(x,y); }"
            "flip :: (x:&int,y:&int) -> &int { return pick(y,x); }"
        ]:
            for name in ("a","b"):
                self.check(start + name + "+=1; *r;", "active borrow", source)
        self.check("", "escapes", forward +
                   "bad :: (p:&int,q:&int) -> &int { n:=0; return pick(&n,q); }")
        self.check("", "cannot infer", "rec :: (p:&int,q:&int) -> &int { return rec(q,p); }")
        self.check("mut a:=[1]; mut b:=[2]; r:=part(a[..],b[..]); b[0]=1; r[0];",
                   extra="part :: (x:[]int,y:[]int) -> []int { return x[..]; }")

    def test_branch_liveness(self):
        start = "mut x:=0; p:=&x;"
        self.check(start + "if(flag) { x=1; } else { *p; }")
        self.check(start + "if(flag) { x=1; return; } *p;")
        self.check(start + "if(flag) { x=1; } *p;", "active borrow")
        self.check(start + "while(flag) { if(flag) { x=1; return; } *p; }")
        self.check(start + "while(flag) { if(flag) { x=1; } else { *p; } }", "active borrow")
        self.check(start + "defer read(p); if(flag) { x=1; return; }", "active borrow",
                   "read :: (x:&int) {}")
        self.check(start + "q:=&*p; if(flag) { *q; } else { x=1; }")
        self.check(start + "q:=&*p; if(flag) { x=1; *q; }", "active borrow")
        self.check(start + "match (State.A) { .A => { x=1; }, .B => { *p; } }",
                   extra="State :: enum { A, B }")

    def test_nested_projections(self):
        start = "mut a:=[[1,2],[3,4]]; p:=&mut a[0][0];"
        self.check(start + "a[0][1]=9; *p;")
        self.check(start + "a[0]=[1,2]; *p;", "active borrow")
        self.check(start + "i:=0; a[i][0]=9; *p;", "active borrow")
        pair = "Pair :: struct { x:int; y:int; }"
        self.check("mut a:=[Pair.{1,2}]; p:=&mut a[0].x; a[0].y=3; *p;", extra=pair)

    def test_return_projection(self):
        pair = "Pair :: struct { x: int; y: int; }"
        for source in [
            pair + "get :: (p: &Pair) -> &int { return &p.x; }",
            pair + "get :: (p: &Pair) -> &int { r := &p.y; return r; }",
            pair + "get :: (p: &Pair, q: &Pair) -> &int from(p, q) { return &q.x; }",
            "get :: (s: []mut int) -> &mut int { return &mut s[0]; }",
            "get :: (s: []int) -> []int { t := s[1..4]; return t[1..2]; }",
        ]:
            with self.subTest(source=source):
                self.check("", extra=source)
        self.check("", "escapes", pair +
                   "bad :: (p: &Pair, q: &Pair) -> &int from(p) { r := &q.x; return r; }")
        self.check("", "escapes", pair +
                   "bad :: (p: &Pair) -> &int { v := Pair.{1, 2}; return &v.x; }")

    def test_declared_origins(self):
        start = "mut a := 1; mut b := 2; r := pick(&a,&b);"
        both = "pick :: (x:&int,y:&int) -> &int from(x,y) { return x; }"
        for name in ["a","b"]:
            self.check(start + name + " += 1; *r;", "active borrow", both)
        self.check(start + "b += 1; *r;", extra=both.replace("from(x,y)", "from(x)"))
        self.check("", "escapes", both.replace("from(x,y)", "from(y)"))
        self.check("", "duplicate lifetime", both.replace("from(x,y)", "from(x,x)"))
        self.check("", "parameter", both.replace("from(x,y)", "from(nope)"))
        self.check("", "escapes", "fwd :: (x:&int) -> &int { y:=1; return pick(x,&y); }" + both)

    def test_disjoint_places(self):
        example = Path(__file__).resolve().parents[1] / "examples/borrows.alloy"
        subprocess.run([compiler, "test", example], check=True, timeout=10)
        start = "mut a := [1,2,3,4]; p := a[mut ..2];"
        self.check(start + "a[2] = 0; p[0];")
        for access in ["a[1] = 0;", "a[mut 1..3];", "i := 3; a[i];",
                       "a = [0;4];", "a[..];"]:
            self.check(start + access + "p[1];", "active borrow")
        pair = "Pair :: struct { x: int; y: int; }"
        self.check("mut p := Pair.{0,1}; a := &mut p.x; p.x; *a;", "active borrow", pair)
        self.check("mut p := Pair.{0,1}; a := &mut p.x; q := p; *a;", "active borrow", pair)

    def test_struct_reference_lifetime(self):
        view = "View :: struct { r: &int; other: int; }"
        start = "mut x := 1; v := View.{&x, 0};"
        self.check(start + "w := v; r := w.r; x = 2; *r;", "active borrow", view)
        self.check(start + "r := v.r; *r; x = 2;", extra=view)
        self.check("", "escapes", view +
                   "bad :: (x:&int) -> &int { v := View.{x, 0}; return &v.other; }")
        self.check("", "local only", view + "leak :: (v:View) -> View { return v; }")
        self.check("", "cannot return", view +
                   "bad :: () -> View { x := 0; return View.{&x,0}; }")
        self.check("mut x := 0; v := Box.{&mut x};", "only shared",
                   "Box :: struct { r: &mut int; }")

    def test_moves(self):
        start = "mut t := Token.{1};"
        for body in ["take(t); take(t);", "other := t; t.number;",
                     "if (flag) { take(t); } inspect(&t);",
                     "while (flag) { take(t); }",
                     "take(t); t.number = 4;"]:
            with self.subTest(body=body):
                self.check(start + body, "moved value")
        self.check(start + "if (flag) { take(t); return; } take(t);")
        self.check(start + "while (flag) { take(t); t = Token.{2}; } take(t);")
        self.check(start + "inspect(&t); inspect(&t); take(t);")
        self.check("x := 1; y := x; z := x;")
        self.check("a := [1,2]; b := a; a[0];", "moved value")
        self.check("mut x := 0; p := &mut x; q := p; *p;", "moved value")


if __name__ == "__main__":
    unittest.main()
