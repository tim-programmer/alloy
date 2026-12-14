"""break, continue, integer ranges and borrowed iteration."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33 = "--target=thumbv8m.main-none-eabi"

OWNER = """
#shared trace: u32 = 0;
Owner :: struct { id: u32; }
owner_drop :: (o: &mut Owner) { atomic_store(trace, atomic_load(trace) * 10 + o.id); }
#impl Drop for Owner { drop = owner_drop; }
take :: (_o: Owner) { }
note :: (n: u32) { atomic_store(trace, atomic_load(trace) * 10 + n); }
taken :: () -> u32 { return atomic_exchange(trace, 0); }
"""


class Base(unittest.TestCase):
    def run_tool(self, *args, text=None, code=0):
        result = subprocess.run([compiler, *args], input=text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result

    def passes(self, text):
        """Run the tests in `text` with lli, and as an optimized host program."""
        out = self.run_tool("test", "-", text=text).stdout
        self.assertIn("PASS", out)
        for target in (m33, "--target=riscv32-unknown-elf"):
            if target == m33 or not re.search("critical|#executor|atomic_", text):
                self.run_tool("ir", target, "-", text=text)
        return out

    def body(self, text, head=""):
        return self.passes(f"{head}\n#test check :: () {{\n{text}\n}}\n")

    def rejects(self, text, reason, count=1):
        result = self.run_tool("check", "-", text=text, code=1)
        self.assertIn(reason, result.stderr)
        self.assertEqual(result.stderr.count("error:"), count, result.stderr)


class BreakAndContinue(Base):
    def test_innermost(self):
        self.body("""
    mut sum := 0;
    mut i := 0;
    while (i < 10) {
        i += 1;
        if (i == 3) { continue; }
        if (i == 6) { break; }
        mut j := 0;
        while (true) {
            j += 1;
            if (j == 2) { continue; }
            match (j) { 4 => { break; }, _ => {}, }
            sum += 100;
        }
        sum += i;
    }
    #assert(i == 6 && sum == 12 + 800);
""")

    def test_cleanup(self):
        self.body("""
    _outer := Owner.{9};
    mut i: u32 = 0;
    while (i < 5) {
        i += 1;
        _a := Owner.{i};
        defer note(7);
        if (i == 1) { continue; }
        if (true) {
            _b := Owner.{8};
            if (i == 2) { continue; }
            if (i == 3) { break; }
        }
        note(6);
    }
    // Newest first in every scope, and the outer owner is still alive.
    #assert(taken() == 71872 * 1000 + 873);
""", OWNER)

    def test_moved_before_exit(self):
        self.body("""
    mut i: u32 = 0;
    while (i < 3) {
        i += 1;
        a := Owner.{i};
        if (i == 2) { take(a); continue; }
        if (i == 3) { take(a); break; }
        note(5);
    }
    #assert(taken() == 5123);
""", OWNER)

    def test_reinitialized(self):
        self.body("""
    if (true) {
        mut a := Owner.{1};
        mut i := 0;
        while (i < 3) {
            i += 1;
            take(a);
            a = Owner.{2};
            if (i == 2) { continue; }
        }
        #assert(taken() == 122);
    }
    #assert(taken() == 2);
""", OWNER)

    def test_critical_and_propagation(self):
        self.passes(OWNER + """
#protected state: u32 = 0;
step :: (n: u32) -> Option(u32) { if (n == 3) { return .None; } return .Some(n); }
run :: (stop: u32) -> Option(u32) {
    mut n: u32 = 0;
    while (true) {
        n += 1;
        _o := Owner.{n};
        critical {
            state += step(n)?;
            if (n == stop) { break; }
            continue;
        }
    }
    return .Some(n);
}
#test leaves_critical :: () {
    match (run(2)) { .Some(n) => { #assert(n == 2); }, .None => { #assert(false); }, }
    #assert(!interrupts_masked() && taken() == 12);
    match (run(9)) { .Some(_) => { #assert(false); }, .None => {}, }
    #assert(!interrupts_masked() && taken() == 123);
}
""")

    def test_suspended(self):
        self.passes("#executor(2);\n" + OWNER + """
#async worker :: () {
    mut n: u32 = 0;
    while (true) {
        n += 1;
        _o := Owner.{n};
        await yield();
        if (n < 3) { continue; }
        _p := Owner.{8};
        await yield();
        break;
    }
    note(9);
}
#test resumes :: () {
    _ := task_spawn(worker());
    while (task_poll()) {}
    #assert(taken() == 12839);
}
#test cancelled :: () {
    match (task_spawn(worker())) {
        .Some(id) => { #assert(task_poll() && task_poll()); #assert(task_cancel(id)); },
        .None => {},
    }
    #assert(taken() == 12);
}
""")

    def test_outside(self):
        self.rejects("f :: () { break; }", "break outside a loop")
        self.rejects("f :: () { if (true) { continue; } while (true) {} }", "continue outside a loop")
        self.rejects("#generic(T: type) f :: (v: &T) { #for x in type_info(T).fields { break; } }",
                     "break cannot leave a #for block")
        self.rejects("#generic(T: type) f :: (v: &T) { while (true) { #for x in type_info(T).fields { continue; } } }",
                     "continue cannot leave a #for block")
        self.rejects("#run { break; }", "break outside a loop")
        # The names stay available.
        self.body("break := 1; continue := 2; #assert(break + continue == 3);")

    def test_moves(self):
        def loop(text, reason):
            self.rejects(OWNER + "f :: (c: bool, d: bool) { mut a := Owner.{1}; " + text + " }", reason)
        used = "use of moved value"
        loop("while (c) { take(a); if (d) { continue; } break; }", used)
        loop("while (c) { if (d) { take(a); break; } } take(a);", used)
        loop("while (c) { take(a); if (d) { break; } a = Owner.{2}; } take(a);", used)
        loop("while (c) { while (d) { take(a); break; } }", used)
        ok = OWNER + "f :: (c: bool, d: bool) { mut a := Owner.{1}; %s }"
        self.run_tool("check", "-", text=ok % "while (c) { take(a); break; }")
        self.run_tool("check", "-", text=ok % "while (c) { take(a); if (d) { a = Owner.{2}; continue; } break; }")
        self.run_tool("check", "-", text=ok % "while (c) { if (d) { take(a); return; } } take(a);")
        self.run_tool("check", "-", text=ok % "while (c) { take(a); a = Owner.{2}; if (d) { break; } } take(a);")

    def test_borrows(self):
        ok = "get :: (p: &u32) -> bool { return *p == 1; } f :: (c: bool) { mut x: u32 = 1; mut y: u32 = 1; %s }"
        # The loan is used again only after leaving the loop, or only if it continues.
        self.rejects(ok % "p := &x; while (c) { if (c) { x = 2; break; } } _ := get(p);", "active borrow")
        self.rejects(ok % "p := &x; while (get(p)) { if (c) { x = 2; continue; } break; }", "active borrow")
        self.run_tool("check", "-", text=ok % "p := &x; while (get(p)) { if (c) { x = 2; break; } }")
        self.run_tool("check", "-", text=ok % "p := &x; while (c) { if (get(p)) { continue; } x = 2; break; }")

    def test_returns(self):
        self.rejects("f :: () -> u32 { while (true) { break; } }", "not all paths return a value")
        self.run_tool("check", "-", text="f :: () -> u32 { while (true) { break; } return 1; }")

    def test_compile_time(self):
        self.passes("""
count :: (limit: u32) -> u32 {
    mut i: u32 = 0;
    mut sum: u32 = 0;
    while (true) {
        i += 1;
        if (i > limit) { break; }
        mut j: u32 = 0;
        while (j < 10) { j += 1; if (j < 5) { continue; } break; }
        if (i % 2 == 0) { continue; }
        sum += i * j;
    }
    return sum;
}
TOTAL: u32 : #run count(5);
#assert(TOTAL == 45);
#test same_at_runtime :: () { #assert(count(5) == 45); }
#run {
    mut found := 0;
    for i in 0..10 { if (i == 2) { continue; } if (i == 5) { break; } found += i; }
    for c in "abc" { if (c == 98) { break; } found += 100; }
    while (true) { found += 1000; for x in [1, 2] { break; } if (found > 3000) { break; } }
    #assert(found == 3108, str(found));
}
""")
        for body in ("while (true) { continue; }", "while (true) { while (true) { break; } }"):
            self.rejects("f :: () -> u32 { %s return 1; } X :: #run f();" % body, "evaluation limit")
            self.rejects("#run { %s }" % body, "evaluation limit")


class Ranges(Base):
    def test_values(self):
        self.body("""
    mut sum := 0;
    for (i in 0..5) { sum = sum * 10 + i; }
    #assert(sum == 1234);
    sum = 0;
    for (i in -3..2) { sum = sum * 10 - i; }
    #assert(sum == 32099);
    for (_ in 4..4) { sum = 0; }
    for (_ in 4..-4) { sum = 0; }
    #assert(sum == 32099);
    low: u32 = 5; high: u32 = 0xFFFFFFFF;
    mut n: u32 = 0;
    for (_ in high..low) { n += 1; }
    for (i in high - 2..high) { n += high - i; }
    #assert(n == 3);
""")

    def test_maximum_endpoints(self):
        cases = [("i8", -128, 127), ("u8", 0, 255), ("i16", 32760, 32767), ("u32", 0xFFFFFFF0, 0xFFFFFFFF),
                 ("i32", -2147483648, -2147483640), ("i64", 2**63 - 4, 2**63 - 1), ("u64", 2**64 - 9, 2**64 - 1)]
        for name, low, high in cases:
            with self.subTest(type=name):
                self.body(f"""
    low: {name} = {low}; high: {name} = {high};
    mut count: u32 = 0;
    mut last: {name} = 0;
    for (i in low..high) {{ if (i == low) {{ continue; }} count += 1; last = i; }}
    #assert(count == {high - low - 1} && last == {high - 1});
""")

    def test_usize_and_dots(self):
        self.body("""
    data: [4]u8 = [1, 2, 3, 4];
    span := Span.{1, 3};
    mut sum: u8 = 0;
    for (i in 0..data.len) { sum += data[i]; }
    for (i in span.first..span.end) { sum += data[span.first..span.end][i - 1] * 10; }
    mut last: usize = 0;
    for (i in 0 .. data.len) { last = i; }
    #assert(sum == 60 && last == 3);
""", "Span :: struct { first: usize; end: usize; }")

    def test_bounds_once(self):
        self.body("""
    mut n: u32 = 0;
    for (i in bound(1, 2)..bound(2, 5)) { n += i; if (n > 100) { break; } }
    #assert(n == 9 && atomic_load(order) == 12);
    mut end := 3;
    for (_ in 0..end) { end += 1; }
    #assert(end == 6);
""", """
#shared order: u32 = 0;
bound :: (n: u32, value: u32) -> u32 { atomic_store(order, atomic_load(order) * 10 + n); return value; }
""")

    def test_nested(self):
        self.body("""
    mut n := 0;
    for (i in 0..5) {
        for (j in 0..5) {
            if (j == i) { break; }
            if (j == 1) { continue; }
            n += 1;
        }
        if (i == 3) { break; }
    }
    #assert(n == 4);
    for (n in 0..n) { for (n in n..n + 1) { #assert(n < 4); } }
    for := 1; in := for; #assert(in == 1);
""")
        self.passes("f :: () -> u32 { for (i in 0..9) { if (i == 4) { return 7; } } return 1; }"
                    "#test t :: () { #assert(f() == 7); }")

    def test_cleanup(self):
        self.body("""
    first: u32 = 1;
    for (i in first..9) {
        o := Owner.{i};
        defer note(0);
        if (i == 2) { take(o); continue; }
        if (i == 3) { break; }
    }
    #assert(taken() == 12003);
""", OWNER)

    def test_suspended(self):
        self.passes("""
#executor(1);
#shared sum: u32 = 0;
#async next :: (n: u32) -> u32 { await yield(); return n; }
#async worker :: () {
    for (i in await next(1)..await next(6)) {
        if (i == 2) { continue; }
        await yield();
        if (i == 5) { break; }
        _ := atomic_add(sum, i);
    }
}
#test resumes :: () {
    _ := task_spawn(worker());
    while (task_poll()) {}
    #assert(atomic_load(sum) == 8);
}
""")

    def test_checks(self):
        owner = OWNER + "f :: () { a := Owner.{1}; for (_ in 0..3) { take(a); } }"
        self.rejects(owner, "use of moved value")
        self.run_tool("check", "-", text=owner.replace("take(a);", "take(a); break;"))
        get = "get :: (p: &u32) -> u32 { return *p; } f :: () { mut x: u32 = 1; p := &x; %s }"
        # The bounds are not evaluated again, so their borrow ends before the body.
        self.run_tool("check", "-", text=get % "for (_ in 0..get(p)) { x = 2; }")
        self.rejects(get % "for (_ in 0..get(p)) { x = 2; _ := get(p); }", "active borrow")
        for text, reason in [
            ("for (i in 0..3) { i = 2; }", "cannot modify an immutable location"),
            ("for (i in 0..3) { i := 2; }", "duplicate declaration of 'i'"),
            ("for (i in 0..i) { }", "unknown name 'i'"),
            ("for (i in 0..3) { } x := i;", "unknown name 'i'"),
            ("for (mut i in 0..3) { }", "a loop variable is immutable"),
            ("a: u8 = 1; b: u16 = 2; for (_ in a..b) { }", "expected u8, found u16"),
            ("for (_ in 0.5..2.5) { }", "range bounds must be integers, found f64"),
            ("for (_ in false..true) { }", "range bounds must be integers, found bool"),
            ("a: u8 = 1; for (_ in a..256) { }", "out of range"),
        ]:
            self.rejects("f :: () { " + text + " }", reason)
        self.rejects("f :: () -> u32 { for (_ in 0..3) { return 1; } }", "not all paths return a value")

    def test_compile_time(self):
        self.passes("""
squares :: (skip: u32) -> [8]u32 {
    mut out: [8]u32 = [0; 8];
    for (i in 0..8) {
        if (i == 6) { break; }
        n: u32 = out[i] + skip;
        if (n == 9) { continue; }
        out[i] = n * n;
    }
    return out;
}
TABLE :: #run squares(3);
edges :: () -> i32 {
    mut n := 0;
    low: i8 = -128; high: i8 = 127;
    for (i in low..high) { if (i == 126) { n += 1000; } n += 1; }
    for (_ in high..low) { n = 0; }
    return n;
}
EDGES: i32 : #run edges();
find :: () -> u64 {
    top: u64 = 18446744073709551615;
    for (i in top - 3..top) { for (j in 0..i) { if (j == 2) { return i; } } }
    return 0;
}
FOUND: u64 : #run find();
#assert(EDGES == 1255 && FOUND == 18446744073709551612);
#test same :: () { #assert(TABLE[5] == 9 && TABLE[6] == 0 && edges() == EDGES && find() == FOUND); }
""")
        self.rejects("f :: () -> u32 { for (_ in 0..200000) { } return 1; } X :: #run f();", "evaluation limit")


if __name__ == "__main__":
    unittest.main()
