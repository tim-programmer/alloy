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


if __name__ == "__main__":
    unittest.main()
