import subprocess
import sys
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
        self.check("", "ambiguous", "bad :: (x: &int,y: &int) -> &int { return y; }")
        self.check("", "reference input", "bad :: () -> &int { x := 1; return &x; }")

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
