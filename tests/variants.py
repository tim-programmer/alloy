"""Tagged unions, control flow, payload ownership and target layout."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
examples = Path(__file__).resolve().parents[1] / "examples"
prelude = "Choice :: union { Empty, Value(int) } "


class Variants(unittest.TestCase):
    def compile(self, source, mode="check", *args, error=None):
        result = subprocess.run([compiler, mode, "-", *args], input=source,
                                text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def exercise(self, name):
        file = examples / name
        subprocess.run([compiler, "test", file], check=True, timeout=15)
        with tempfile.TemporaryDirectory() as tmp:
            for target in ["thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "riscv32-unknown-elf"]:
                obj = Path(tmp) / target
                subprocess.run([compiler, "object", "--target=" + target, file, obj],
                               check=True, timeout=15)
                self.assertTrue(obj.read_bytes().startswith(b"\x7fELF"))

    def test_events(self):
        self.exercise("events.alloy")
        ir = self.compile((examples / "events.alloy").read_text(), "ir")
        self.assertIn("switch i8", ir)

    def test_payload_storage(self):
        self.compile("""
U :: union { Small(u8), Large(u64), Other(u64) }
#assert(size_of(U) == 16);
#assert(align_of(U) == align_of(u64));
read :: (x:U) -> u64 {
    match(x) {
        .Large(n) => { return n; },
        .Small(n) => { return 0; },
        .Other(n) => { return n; },
    }
}
#test wide :: () { #assert(read(.Large(0xFFFFFFFFFFFFFFFF)) == 0xFFFFFFFFFFFFFFFF); }
""", "test")

    def test_rejections(self):
        for body, message in [
            ("match(x) { .Empty => {} }", "missing .Value"),
            ("match(x) { .Empty => {}, .Empty => {} }", "duplicate"),
            ("match(x) { .Missing => {} }", "unknown"),
            ("match(x) { .Empty(e) => {}, .Value(v) => {} }", "payload count"),
            ("match(x) { .Empty => {}, .Value => {} }", "payload count"),
            ("match(x) { .Empty => {}, .Value(v) => {} } v;", "unknown name"),
            ("match(x) { .Empty => {}, .Value(v) => {} } x;", "moved value"),
            ("match(x) { .Empty => { a := y; }, .Value(v) => {} } y;", "moved value"),
            ("z := Choice.Value;", "payload count"),
            ("z := Choice.Empty(1);", "payload count"),
            ("z := Choice.Value(false);", "expected i32"),
            ("z := Choice.No;", "unknown union"),
            ("z := .Empty;", "context"),
            ("match(1) {}", "match requires"),
        ]:
            with self.subTest(body=body):
                self.compile(prelude + "f :: (x:Choice,y:Choice) {" + body + "}", error=message)
        for source, message in [
            ("U :: union { A, A }", "duplicate union"),
            ("U :: union { A(U) }", "infinite size"),
            ("U :: union { A(S) } S :: struct { v: U; }", "infinite size"),
            ("U :: union { A(&int) }", "borrow"),
            ("S :: struct { r: []u8; } U :: union { A(S) }", "borrow"),
            ("S :: struct { x:int; } U :: union { A(S) } f :: (s:S) { u:=U.A(s); s; }", "moved value"),
            ("E :: enum { A, B } f :: (x:E) -> int { match(x){ .A=>{return 0;}, .B=>{} } }", "paths return"),
        ]:
            with self.subTest(source=source):
                self.compile(source, error=message)


if __name__ == "__main__":
    unittest.main()
