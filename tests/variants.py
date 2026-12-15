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
            for target in ["thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi", "riscv32-unknown-elf"]:
                obj = Path(tmp) / target
                subprocess.run([compiler, "object", "--target=" + target, file, obj],
                               check=True, timeout=15)
                self.assertTrue(obj.read_bytes().startswith(b"\x7fELF"))

    def test_patterns(self):
        self.exercise("patterns.alloy")
        self.compile("""
#shared count: u32 = 0;
Ticket :: struct { id:u32; }
#impl Drop for Ticket { drop = release; }
release :: (t:&mut Ticket) { atomic_add(count,t.id); }
Pair :: struct { left: Ticket; right: Ticket; }
#test drops :: () {
    x:Option(Ticket) = .Some(Ticket.{1});
    match(x) { .None => {}, _ => {} }
    #assert(atomic_load(count)==1);
    pair := Pair.{Ticket.{2},Ticket.{3}};
    match(pair) { Pair.{a,_} => { #assert(a.id==2); } }
    #assert(atomic_load(count)==6);
    y:Option(Ticket) = .Some(Ticket.{4});
    match(y) { .Some(_) => {}, .None => {} }
    #assert(atomic_load(count)==10);
}
""", "test")
        for pattern, reason in [
            ("match(true){ true=>{} }", "missing false"),
            ("match(x){ 1=>{} }", "non-exhaustive"),
            ("match(x){ 1=>{},0x1=>{},_=>{} }", "duplicate"),
            ("match(x){ -129=>{},_=>{} }", "out of range"),
            ("match(x){ _=>{},1=>{} }", "unreachable"),
            ("match(p){ P.{a,a}=>{} }", "duplicate"),
            ("match(p){ P.{a}=>{} }", "field count"),
            ("match(p){ P.{a,b}=>{} } p;", "moved value"),
            ("match(p){ P.{a,b}=>{} } a;", "unknown name"),
            ("match([1,2]){ [x]=>{} }", "length")
        ]:
            self.compile("P :: struct { a:int; b:int; } f :: (x:i8,p:P) {" +
                         pattern + "}", error=reason)
        self.compile("D :: struct { n:int; } #impl Drop for D { drop=done; }"
                     "done :: (d:&mut D) {} f :: (d:D) { match(d){ D.{n}=>{} } }",
                     error="implementing Drop")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "lib.alloy").write_text("#opaque T :: struct { x:int; }")
            (root / "app.alloy").write_text('#import "lib.alloy"; f :: (t:T) { match(t) { T.{x}=>{} } }')
            p = subprocess.run([compiler, "check", root / "app.alloy"], capture_output=True)
            self.assertEqual(p.returncode, 1)
            self.assertIn(b"opaque", p.stderr)

    def test_events(self):
        self.exercise("events.alloy")
        ir = self.compile((examples / "events.alloy").read_text(), "ir")
        self.assertIn("switch i8", ir)

    def test_propagation(self):
        self.exercise("results.alloy")
        self.compile("""
Counter :: struct { n: int; }
attempt :: (c: &mut Counter, fail: bool) -> Result(bool,u64) {
    c.n += 1;
    if (fail) { return .Err(0xFFFFEEEE11112222); }
    return .Ok(true);
}
both :: (c: &mut Counter, fail: bool) -> Result([8]int,u64) {
    if (attempt(&mut *c, fail)? && attempt(&mut *c, false)?) {
        return .Ok([42; 8]);
    }
    return .Ok([0; 8]);
}
#test once :: () {
    mut c := Counter.{0};
    match (both(&mut c, true)) {
        .Ok(a) => { #assert(false); },
        .Err(e) => { #assert(e == 0xFFFFEEEE11112222); },
    }
    #assert(c.n == 1);
    match (both(&mut c, false)) {
        .Ok(a) => { #assert(a[7] == 42); },
        .Err(e) => { #assert(false); },
    }
    #assert(c.n == 3);
}
""", "test")

    def test_nested_and_generic(self):
        self.compile("""
#generic(T:type)
wrap :: (x:T) -> Option(T) { return .Some(x); }
#insert wrap(u8) as byte;
flatten :: (x:Option(Option(u8))) -> Option(u8) { return .Some(x??); }
#test nested :: () {
    a:Option(Option(u8)) = .Some(byte(42));
    match(flatten(a)){
        .Some(x) => { #assert(x == 42); },
        .None => { #assert(false); },
    }
}
""", "test")

    def test_invalid_propagation(self):
        for source, message in [
            ("f :: () { x := 1?; }", "operand"),
            ("f :: (a:Option(int)) { a?; }", "Option return"),
            ("f :: (a:Option(int)) -> Result(int,int) { return .Ok(a?); }", "Option return"),
            ("f :: (a:Result(int,int)) -> Option(int) { return .Some(a?); }", "Result return"),
            ("f :: (a:Result(int,u8)) -> Result(int,u32) { return .Ok(a?); }", "matching error"),
            ("f :: (a:Option(int)) -> Option(int) { a?; return a; }", "moved value"),
            ("f :: () -> Option(int) { return .Some(false); }", "expected i32"),
            ("f :: () { x:Option(&int) = .None; }", "borrow"),
            ("f :: () { x:Result(bool,[]u8) = .Ok(true); }", "borrow"),
            ("S :: struct { a: Option(S); }", "infinite size"),
            ("S :: struct { a:int; } g :: (p:&mut int)->Option(S) {return .None;} "
             "f :: () -> Option(int) { mut i:=0; q:=&i; n:=g(&mut i)?.a; return .Some(*q); }",
             "active borrow"),
        ]:
            with self.subTest(source=source):
                self.compile(source, error=message)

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
