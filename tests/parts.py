"""Parts of unsigned integers, as in x.u8[2], x.bit[5] and x.bits[4..12]."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
targets = ["thumbv8m.main-none-eabi", "thumbv6m-none-eabi", "riscv32-unknown-elf"]
address = "cannot borrow part of an integer"
small = "value does not fit in the selected bits"
# Bodies of a function with `mut x: u64`, `mut y: u32`, `s: i32` and `n: usize`.
rejected = {
    "index": ("_ := x.u8[8];", "integer part index out of bounds"),
    "bit index": ("_ := y.bit[32];", "integer part index out of bounds"),
    "negative index": ("_ := x.u8[-1];", "negative index"),
    "bool index": ("_ := x.u8[true];", "expected integer index"),
    "same width": ("_ := y.u32[0];", "'u32' is not narrower than u32"),
    "signed": ("_ := s.u8[0];", "only unsigned integers have parts, found i32"),
    "no index": ("_ := x.u8;", "'u8' requires an index, as in x.u8[0]"),
    "no range": ("_ := x.bits;", "'bits' requires a range"),
    "single": ("_ := x.bits[3];", "use bit[n] for a single bit"),
    "bytes": ("_ := x.u8[0..2];", "only bits takes a range"),
    "range": ("_ := x.bits[60..65];", "bit range out of bounds"),
    "empty": ("_ := x.bits[4..4];", "bit range is empty or reversed"),
    "reversed": ("_ := x.bits[5..4];", "bit range is empty or reversed"),
    "variable": ("_ := x.bits[0..n];", "bit ranges require constant bounds"),
    "nibble": ("_ := x.nibble[0];", "unknown field 'nibble'"),
    "float": ("f := 1.0; _ := f.u8[0];", "unknown field 'u8'"),
    "too large": ("x.bits[4..8] = 16;", "value does not fit in 4 bits"),
    "type": ("x.u8[0] = y;", "expected u8, found u32"),
    "range type": ("_: u8 = x.bits[0..8];", "expected u8, found u64"),
    "number as bit": ("x.bit[0] = 1;", "expected bool, found i32"),
    "immutable": ("z := x; z.u8[0] = 1;", "cannot modify an immutable location"),
    "shared": ("p := &x; p.u8[0] = 1;", "cannot modify an immutable location"),
    "temporary": ("(x + 1).u8[0] = 1;", "expected an assignable location"),
    "nested": ("x.u32[0].u8[0] = 1;", "expected an assignable location"),
    "borrow": ("_ := &x.u8[0];", address),
    "exclusive borrow": ("_ := &mut x.u8[0];", address),
    "range borrow": ("_ := &x.bits[0..4];", address),
    "mutable range": ("_ := x.bits[mut 0..4];", address),
    "unsafe borrow": ("_ := &#unsafe x.u8[0];", address),
    "loop": ("for (b in &x.u8) {}", "cannot iterate over parts of an integer"),
    "loop over bits": ("for (b in &x.bits[0..4]) {}", "expected array or slice"),
    "while lent": ("p := &x; x.u8[0] = 1; _ := *p;", "active borrow"),
    "read while lent": ("p := &mut x; _ := x.u8[0]; *p = 1;", "active borrow"),
    "range while lent": ("p := &mut x; _ := x.bits[0..4]; *p = 1;", "active borrow"),
    "operand while lent": ("p := &mut x; _ := (1 + x).u8[0]; *p = 1;", "active borrow"),
}


class Parts(unittest.TestCase):
    def run_tool(self, *args, text=None, code=0):
        result = subprocess.run([compiler, *args], input=text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result.stdout + result.stderr

    def test_values(self):
        self.assertIn("3 passed, 0 failed", self.run_tool("test", repo / "tests/parts.alloy"))
        for target in targets:
            self.run_tool("ir", f"--target={target}", repo / "tests/parts.alloy")

    def test_rejected(self):
        for name, (body, error) in rejected.items():
            with self.subTest(name):
                source = f"f :: (a: u64, b: u32, s: i32, n: usize) {{ mut x := a; mut y := b; {body} }}"
                output = self.run_tool("check", "-", text=source, code=1)
                self.assertIn(error, output)
                self.assertEqual(output.count("error:"), 1, output)

    def test_traps(self):
        for body, error in [
            ("i := 8; _ := x.u8[i];", "integer part index out of bounds"),
            ("mut i := 0; i -= 1; _ := x.bit[i];", "integer part index out of bounds"),
            ("i := 2; x.u32[i] = 1;", "integer part index out of bounds"),
            ("v: u64 = 16; x.bits[4..8] = v;", small),
            ("x.bits[4..8] += 15;", small),
            ("x.u8[0] += 255;", "overflow"),
        ]:
            with self.subTest(body):
                source = f"#test t :: () {{ mut x: u64 = 0x11; {body} }}"
                self.assertIn(error, self.run_tool("test", "-", text=source, code=1))

    def test_compile_time_failures(self):
        for body, error in [("x.u8[i] = 1;", "index out of bounds"), ("x.bits[0..2] = x;", small)]:
            source = f"f :: (i: i32) -> u32 {{ mut x: u32 = 9; {body} return x; }} X :: #run f(4);"
            self.assertIn(error, self.run_tool("check", "-", text=source, code=1))

    def test_target_width(self):
        source = "f :: (x: usize) -> u32 { return x.u32[0]; }"
        self.run_tool("check", "-", text=source)
        self.assertIn("not narrower", self.run_tool("check", f"--target={targets[0]}", "-", text=source, code=1))

    def test_fields_keep_their_names(self):
        self.run_tool("test", "-", text="""
            S :: struct { u8: [2]u8; bits: [3]u8; bit: u32; }
            #test t :: () { s := S.{[1, 2], [3, 4, 5], 6};
                #assert(s.u8[1] == 2 && s.bits[1..].len == 2 && s.bit.bit[1]); }""")

    def test_registers_and_generics(self):
        self.run_tool("test", "-", text="""
            #register(rw, 0x40001000) CONTROL: u32;
            #generic(N: usize) first :: (x: &[N]u64) -> u8 { return x[0].u8[0]; }
            #test t :: () {
                #unsafe { reg_store(CONTROL, 8); #assert(reg_load(CONTROL).bit[3]); }
                words: [2]u64 = [0x1FE, 0];
                #assert(first(&words) == 0xFE);
            }""")

    def test_discards_without_a_check(self):
        """Taking the low half needs neither a trap nor a mask."""
        source = "#export low :: (x: u64) -> u32 { return x.u32[0]; }"
        body = re.search(r"define .*@low\(.*?^}", self.run_tool("ir", "-", text=source), re.S | re.M).group()
        self.assertNotIn("trap", body)

    def test_format_and_lint(self):
        source = "f :: (a: u64) -> u64 {\n    mut x := a;\n    x.u8[2] = x.u8[0];\n    return x.bits[4..12];\n}\n"
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "a.alloy"
            path.write_text(source, newline="\n")
            self.run_tool("fmt", "--check", path)
            self.run_tool("lint", "--warnings-as-errors", path)


if __name__ == "__main__":
    unittest.main()
