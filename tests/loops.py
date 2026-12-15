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
        # Only the literal true without a break of its own never ends.
        f = "f :: (c: bool) -> u32 { %s }"
        for body in ("while (c) { return 1; }", "YES :: true; while (YES) { return 1; }",
                     "while (true) { if (c) { break; } }", "while (true) { #unsafe { break; } }",
                     "while (true) { match (c) { true => { break; }, false => {}, } }",
                     "for (i in 0..3) { return 1; }"):
            self.rejects(f % body, "not all paths return a value")
        for body in ("while (true) {}", "while (true) { if (c) { return 1; } }",
                     "while (true) { while (c) { break; } for (i in 0..3) { break; } }",
                     "if (c) { return 1; } else { while (true) { continue; } }"):
            self.run_tool("check", "-", text=f % body)
        # What such a loop moves is not missed behind it.
        self.run_tool("check", "-", text="Owner :: struct { x: u32; } take :: (o: Owner) {} "
                      "f :: (c: bool) { a := Owner.{1}; if (c) { take(a); while (true) {} } take(a); }")

    def test_endless_at_runtime(self):
        self.passes("""
#shared drops: u32 = 0;
Token :: struct { n: u32; }
release :: (t: &mut Token) { atomic_add(drops, t.n); }
#impl Drop for Token { drop = release; }
find :: (limit: u32) -> u32 {
    mut i: u32 = 0;
    while (true) {
        token := Token.{1};
        i += 1;
        for (j in 0..10) { if (j == 2) { break; } }
        if (i == limit) { return i * 10; }
    }
}
search :: (limit: u32) -> u32 {
    mut i: u32 = 0;
    while (true) { i += 1; if (i == limit) { return i; } }
}
FOUND: u32 : #run search(7);
#test endless :: () {
    #assert(find(3) == 30);
    #assert(atomic_load(drops) == 3 && FOUND == 7 && search(7) == 7);
}
""")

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
        # Reached again only through continue, and not at all after break.
        again = get % "for (i in 0..3) { if (i == 1) { _ := get(p); } x = 2; continue; }"
        self.rejects(again, "active borrow")
        self.run_tool("check", "-", text=again.replace("continue", "break"))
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


BUFFER = """
Packet :: struct { id: u32; data: [100]u32; }
mask :: (data: []mut u8, key: u8) -> u32 {
    mut sum: u32 = 0;
    for (b in &mut data) { *b ^= key; sum += widen(u32, *b); }
    return sum;
}
total :: (packets: &[4]Packet) -> u32 {
    mut sum: u32 = 0;
    for (p in &packets) { sum += p.id + p.data[3]; }
    return sum;
}
find :: (packets: []mut Packet, id: u32) -> &mut Packet {
    for (p in &mut packets) { if (p.id == id) { return p; } }
    return &mut packets[0];
}
"""


class Elements(Base):
    def test_sources(self):
        self.body("""
    mut data: [4]u8 = [1, 2, 3, 4];
    for (b in &mut data) { *b *= 2; }
    for (b in &mut data[1..2]) { *b += 1; }
    for (b in &mut data[mut 2..3]) { *b += 1; }
    #assert(data[0] == 2 && data[1] == 5 && data[2] == 7 && data[3] == 8);
    #assert(sum(data[..]) == 22 && sum(data[4..]) == 0 && sum("ab") == 195);
    #assert(mask(data[mut 2..], 0xFF) == 248 + 247);
    for (_ in &mut data[2..2]) { #assert(false); }
    mut text: u8 = 0;
    for (b in &"az") { text = *b; }
    for (b in &TABLE) { text += *b; }
    #assert(text == 122 + 9);
    mut grid: [2][3]u8 = [[1, 2, 3], [4, 5, 6]];
    for (row in &mut grid) { for (cell in &mut row) { if (*cell == 5) { break; } *cell = 0; } }
    #assert(grid[0][2] == 0 && grid[1][0] == 0 && grid[1][1] == 5 && grid[1][2] == 6);
    mut box := Box.{[1, 2], 5};
    for (v in &mut box.values) { if (box.limit == 5) { continue; } *v = 9; }
    for (v in &mut box.values) { *v += 1; }
    #assert(box.values[0] == 2 && box.values[1] == 3);
""", """
TABLE: [2]u8 = [4, 5];
Box :: struct { values: [2]u8; limit: u8; }
sum :: (data: []u8) -> u32 { mut n: u32 = 0; for (b in &data) { n += widen(u32, *b); } return n; }
""" + BUFFER)

    def test_large_elements(self):
        self.body("""
    mut packets := [Packet.{1, [1; 100]}, Packet.{2, [2; 100]}, Packet.{3, [3; 100]}, Packet.{4, [4; 100]}];
    #assert(total(&packets) == 20);
    found := find(packets[mut ..], 3);
    found.id = 30;
    for (p in &mut packets) { if (p.id == 30) { p.data[3] = 0; } }
    #assert(total(&packets) == 44);
""", BUFFER)

    def test_source_once(self):
        self.body("""
    mut data: [8]u8 = [1; 8];
    mut n: u32 = 0;
    for (b in &mut data[start()..6]) { *b = 2; n += 1; }
    #assert(n == 5 && atomic_load(calls) == 1 && data[0] == 1 && data[5] == 2 && data[6] == 1);
""", """
#shared calls: u32 = 0;
start :: () -> usize { _ := atomic_add(calls, 1); return 1; }
""")

    def test_owners(self):
        self.body("""
    if (true) {
        mut owners := [Owner.{1}, Owner.{2}, Owner.{3}];
        for (o in &mut owners) {
            defer note(0);
            if (o.id == 2) { *o = Owner.{7}; continue; }
            if (o.id == 1) { o.id = 4; }
        }
    }
    #assert(taken() == 200374);
""", OWNER)

    def test_protected_and_tasks(self):
        self.passes("""
#executor(1);
#shared sum: u32 = 0;
State :: struct { queue: [3]u32; }
#protected state: State = State.{[0; 3]};
fill :: () { critical { mut n: u32 = 0; for (slot in &mut state.queue) { n += 1; *slot = n; } } }
#async worker :: () {
    mut own: [3]u32 = [1, 2, 4];
    for (v in &mut own) { await yield(); *v *= 2; if (*v == 8) { break; } await yield(); }
    for (v in &own) { _ := atomic_add(sum, *v); }
}
#test resumes :: () {
    fill();
    _ := task_spawn(worker());
    while (task_poll()) {}
    #assert(atomic_load(sum) == 14);
    critical { for (slot in &state.queue) { _ := atomic_add(sum, *slot); } }
    #assert(atomic_load(sum) == 20);
}
""")
        self.rejects("""
#protected state: [2]u32 = [0; 2];
poke :: () { critical { state[0] = 1; } }
f :: () { critical { for (_ in &state) { poke(); } } }
""", "call can reach protected state that is still borrowed")

    def test_generic(self):
        self.passes("""
#generic(T: type, N: usize)
fill :: (items: &mut [N]T, value: T) { for (item in &mut items) { *item = value; } }
#test t :: () { mut a: [3]u8 = [0; 3]; v: u8 = 7; fill(&mut a, v); for (x in &a) { #assert(*x == 7); } }
""")
        self.rejects("#generic(item: type) f :: (v: []item) { for (item in &v) { } } #insert f(u8) as g;",
                     "local shadows generic parameter")

    def test_checks(self):
        active = "access conflicts with an active borrow"
        for body, reason in [
            ("for (x in &a) { a[0] = 1; }", active),
            ("for (x in &a) { a[0] = 1; _ := *x; }", active),
            ("for (x in &mut a) { _ := a[0]; *x = 1; }", active),
            ("for (x in &mut a) { for (y in &a) { *x = *y; } }", active),
            ("for (x in &mut a) { use(a[mut ..]); }", active),
            ("p := &a[0]; for (x in &mut a) { *x = *p; }", active),
            ("p := &a[0]; for (x in &mut a) { *x = 1; } _ := *p;", active),
            ("for (x in &a) { *x = 1; }", "cannot modify an immutable location"),
            ("for (x in &mut a) { x = &mut a[0]; }", "cannot modify an immutable location"),
            ("for (x in &mut a) { set(x); set(x); }", "use of moved value"),
            ("for (x in a) { }", "a loop needs a range such as 0..n or borrowed elements"),
            ("for (x in a[..]) { }", "a loop needs a range such as 0..n or borrowed elements"),
            ("n := 3; for (x in &n) { }", "expected array or slice"),
            ("for (x in &[1, 2]) { }", "cannot borrow a temporary"),
            ("for (x in &made()) { }", "cannot borrow a temporary"),
            ("for (x in &mut a[..][..]) { }", "mutable slice requires writable storage"),
            ("b := [1, 2]; for (x in &mut b) { }", "exclusive iteration requires writable storage"),
            ("for (x in &a) { x := 1; }", "duplicate declaration of 'x'"),
            ("for (x in &x) { }", "unknown name 'x'"),
        ]:
            self.rejects("use :: (_: []mut u8) { } set :: (x: &mut u8) { *x = 1; } made :: () -> [2]u8 { return [1, 2]; }"
                         "f :: () { mut a: [3]u8 = [1, 2, 3]; " + body + " }", reason)
        pair = "Pair :: struct { x: u32; y: u32; } "
        self.rejects(pair + "f :: () { rows := #soa [Pair.{1, 2}]; for (r in &rows) { } }",
                     "cannot borrow #soa rows, which have no address, use an index range")
        self.passes(pair + "#test t :: () { rows := #soa [Pair.{1, 2}, Pair.{3, 4}]; mut n: u32 = 0;"
                    "for (i in 0..rows.len) { n += rows[i].y; } #assert(n == 6); }")
        self.rejects(pair + "take :: (_p: Pair) { } f :: () { a := [Pair.{1, 2}]; for (p in &a) { take(*p); } }",
                     "cannot move out of a field, index or dereference")
        self.rejects(OWNER + "f :: () { mut a := [Owner.{1}]; for (o in &mut a) { take(*o); } }",
                     "cannot move out of a field, index or dereference")
        self.rejects(OWNER + "eat :: (_a: [1]Owner) { } f :: () { a := [Owner.{1}]; for (o in &a) { eat(a); break; } }", active)
        # Nothing outlives the array.
        self.rejects("f :: () -> &u8 { a: [2]u8 = [1, 2]; for (x in &a) { return x; } return &a[0]; }",
                     "reference return needs a reference input, immutable module data or memory from a raw pointer", count=2)
        self.rejects("f :: (p: &u8) -> &u8 { a: [2]u8 = [1, 2]; for (x in &a) { return x; } return p; }",
                     "reference escapes function")
        self.rejects("f :: (v: []& u8) { for (x in &v) { } }", "nested reference")
        self.rejects("f :: () -> u32 { a: [1]u32 = [1]; for (_ in &a) { } return 1; } X :: #run f();",
                     "#run supports loops over ranges only")

    def test_accepts(self):
        for body in ["for (x in &a) { _ := a[0] + *x; for (y in &a) { _ := *y; } }",
                     "for (_ in &a) { } a[0] = 1;",
                     "for (x in &mut a) { if (*x == 1) { break; } } a[0] = 1;",
                     "for (x in &mut a[..1]) { a[2] = 1; *x = 1; }",
                     "for (x in &mut a) { set(&mut *x); set(x); }",
                     "p := &a[0]; _ := *p; for (x in &mut a) { *x = 1; }"]:
            self.run_tool("check", "-", text="set :: (x: &mut u8) { *x = 1; } f :: () { mut a: [3]u8 = [1, 2, 3]; " + body + " }")

    def test_ir(self):
        """Elements are reached through their address, whatever their size."""
        for target in ([], [m33]):
            ir = self.run_tool("ir", *target, "-", text=BUFFER).stdout
            self.assertNotRegex(ir, r"(load|store) (%Packet|\[)")
            self.assertNotRegex(ir, r"alloca (%Packet|\[)")
            self.assertNotRegex(ir, r"@(memcpy|memset|memmove|malloc|llvm\.mem)")
            loop = ir[ir.index("@mask("):].split("\n}")[0]
            # The element pointer is the only address computed, with no bounds check.
            self.assertEqual(loop.count("getelementptr"), 1)
            self.assertNotIn("icmp ugt", loop)

    def test_embedded(self):
        with tempfile.TemporaryDirectory() as tmp:
            for level in ("-O0", "-Os"):
                self.run_tool("object", m33, level, "-", Path(tmp) / "loop.o", text=BUFFER)
                self.assertGreater((Path(tmp) / "loop.o").stat().st_size, 0)


if __name__ == "__main__":
    unittest.main()
