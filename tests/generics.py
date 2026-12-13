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


if __name__ == "__main__":
    unittest.main()
