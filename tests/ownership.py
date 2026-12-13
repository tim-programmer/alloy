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
