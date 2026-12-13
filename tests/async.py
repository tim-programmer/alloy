"""Async functions, the static executor, cancellation and wakeups."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33, m4, rv32 = "thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "riscv32-unknown-elf"
head = "#executor(2);\n#event e;\n#shared go: u32 = 0;\n"
owner = "O :: struct { x: u32; } #impl Drop for O { drop = gone; }\n"

rejected = {
    "await in sync": ("#async g :: () {} f :: () { await g(); }", "await requires an #async function"),
    "plain call": ("#async g :: () {} f :: () { g(); }", "must be awaited or passed to task_spawn"),
    "plain call in async": ("#async g :: () {} #async f :: () { g(); }", "must be awaited or passed to task_spawn"),
    "await sync": ("g :: () {} #async f :: () { await g(); }", "await requires an async function"),
    "spawn sync": ("g :: () {} f :: () { x := task_spawn(g()); }", "task_spawn requires a call of an async function"),
    "spawn result": ("#async g :: () -> u32 { return 1; } f :: () { x := task_spawn(g()); }",
                     "a spawned task cannot return a value"),
    "critical": ("#async f :: () { critical { await yield(); } }", "cannot suspend inside a critical section"),
    "critical until": ("#async f :: () { critical { await until(e, true); } }",
                       "cannot suspend inside a critical section"),
    "critical poll": ("f :: () { critical { x := task_poll(); } }", "cannot run tasks inside a critical section"),
    "nested condition": ("#async g :: () -> bool { return true; } #async f :: () { await until(e, await g()); }",
                         "cannot suspend inside the condition"),
    "deferred": ("#async g :: () {} #async f :: () { defer await g(); }", "defer"),
    "recursion": ("#async f :: (n: u32) { if (n > 0) { await f(n - 1); } }", "recursive await"),
    "mutual recursion": ("#async f :: () { await g(); } #async g :: () { await f(); }", "recursive await"),
    "reference result": ("#async g :: (x: &u32) -> &u32 { return x; }", "async function cannot return a borrow"),
    "slice result": ("#async g :: (x: []u8) -> []u8 { return x; }", "async function cannot return a borrow"),
    "generic reference result": ("#generic(T: type) #async g :: (x: T) -> T { return x; }\n"
                                 "#insert g([]u8) as bytes;", "cannot return a borrow"),
    "spawned borrow": ("#async g :: (x: &mut u32) { *x = 1; } f :: () { mut v: u32 = 0; x := task_spawn(g(&mut v)); }",
                       "a spawned task cannot borrow from its caller"),
    "spawned slice": ('#async g :: (x: []u8) {} f :: () { x := task_spawn(g("abc")); }',
                      "a spawned task cannot borrow from its caller"),
    "borrow conflict": ("#async f :: () { mut v: u32 = 0; r := &mut v; await yield(); v = 1; *r = 2; }",
                        "access conflicts with an active borrow"),
    "awaited borrow conflict": ("#async g :: (x: &mut u32, y: u32) {}\n"
                                "#async f :: () { mut v: u32 = 0; r := &v; await g(&mut v, 1); z := *r; }",
                                "conflicts with an active borrow"),
    "use after move": (owner + "gone :: (o: &mut O) {} #async g :: (o: O) {}\n"
                       "#async f :: () { o := O.{1}; await g(o); x := o.x; }", "moved"),
    "moved in condition": (owner + "gone :: (o: &mut O) {} t :: (o: O) -> bool { return true; }\n"
                           "#async f :: () { o := O.{1}; await until(e, t(o)); }", "moved"),
    "poll in task": ("g :: () { x := task_poll(); } #async f :: () { g(); }", "task_poll cannot run inside a task"),
    "spawn in interrupt": ("#async g :: () {} h :: () { x := task_spawn(g()); } #interrupt(16) H :: () { h(); }",
                           "task_spawn cannot run in an interrupt handler"),
    "cancel in interrupt": ("#interrupt(16) H :: () { x := task_cancel(0); }",
                            "task_cancel cannot run in an interrupt handler"),
    "protected across cancel": ("#protected n: u32 = 0; " + owner + "gone :: (o: &mut O) { critical { n = 1; } }\n"
                                "#async g :: () { o := O.{1}; await yield(); }\n"
                                "f :: (i: u32) { x := task_spawn(g()); critical { r := &mut n; y := task_cancel(i); *r = 1; } }",
                                "call can reach protected state that is still borrowed"),
    "unknown event": ("f :: () { event_signal(go); }", "expected an #event"),
    "event as value": ("f :: () { x := e; }", "use event_signal or await until"),
    "async main": ("#async main :: () {}", "main cannot be async"),
    "async interrupt": ("#interrupt(16) #async H :: () {}", "expected"),
    "second executor": ("#executor(3);", "duplicate executor"),
    "compile time": ("f :: () -> u32 { event_signal(e); return 1; } X :: #run f();", "#run"),
}
accepted = [
    "#generic(T: type) #async g :: (x: T) -> T { await yield(); return x; }\n"
    "#insert g(u32) as words; #async f :: () { x := await words(2); } h :: () { y := task_spawn(f()); }",
    "await :: (x: u32) -> u32 { return x; } f :: () -> u32 { return await(1); }",
    "f :: () { await := 1; x := await + 1; }",
    "#async g :: (x: &mut u32) { await yield(); *x += 1; }\n"
    "#async f :: () { mut v: u32 = 0; await g(&mut v); await g(&mut v); v += 1; }",
    "#interrupt(16) H :: () { event_signal(e); x := task_ready(); }",
]

# A shared log of decimal digits, and values that note their own release.
log = """
#shared log: u32 = 0;
note :: (x: u32) { atomic_store(log, atomic_load(log) * 10 + x); }
logged :: () -> u32 { return atomic_exchange(log, 0); }
O :: struct { x: u32; } #impl Drop for O { drop = gone; }
gone :: (o: &mut O) { note(o.x); }
// Overflow traps, since only tests can use #assert.
expect :: (ok: bool) { if (!ok) { zero: u32 = 0; bad := zero - 1; } }
settle :: () { while (task_poll()) {} }
spawned :: (o: Option(u32)) -> u32 { match (o) { .Some(id) => { return id; }, .None => { return 999; }, } }
"""
behaviour = "#executor(3);\n#event e;\n#event other;\n#shared go: u32 = 0;\n" + log + """
open :: () -> bool { return atomic_load(go) > 0; }

// Immediate readiness finishes in the first poll.
#async ready :: () { await until(e, true); note(1); }
#test immediate :: () {
    id := spawned(task_spawn(ready()));
    #assert(task_ready() && task_active(id) && logged() == 0);
    #assert(task_poll() && logged() == 1 && !task_active(id));
    #assert(!task_poll() && !task_ready());
}

// The condition runs once per wakeup, and not without one.
check :: () -> bool { note(2); return open(); }
#async waits :: () { await until(e, check()); note(3); }
#test repeated :: () {
    id := spawned(task_spawn(waits()));
    settle();
    #assert(logged() == 2);
    mut i := 0;
    while (i < 3) { #assert(!task_poll()); i += 1; }
    #assert(logged() == 0);
    event_signal(other);
    settle();
    #assert(logged() == 0);
    event_signal(e);
    event_signal(e);
    settle();
    #assert(logged() == 2 && task_active(id));
    atomic_store(go, 1);
    event_signal(e);
    settle();
    #assert(logged() == 23 && !task_active(id));
}

// A signal raised while its own task is being polled causes another poll.
kick :: () -> bool { note(4); if (atomic_add(go, 1) < 2) { event_signal(e); return false; } return true; }
#async selfwake :: () { await until(e, kick()); note(5); }
#test wake_during_poll :: () {
    id := spawned(task_spawn(selfwake()));
    #assert(task_poll() && task_ready() && task_active(id));
    settle();
    #assert(logged() == 4445);
}

// Locals, arrays, references, temporaries and nested calls survive.
P :: struct { a: u32; b: [5]u32; c: u8; }
#async twice :: (x: u32) -> u32 { await yield(); return x * 2; }
#async big :: (p: P) -> P { mut q := p; await yield(); q.b[4] += await twice(q.a); return q; }
#async bump :: (xs: []mut u32, by: &u32) {
    mut i: usize = 0;
    while (i < xs.len) { xs[i] += *by; await yield(); i += 1; }
}
#async locals :: () {
    mut p := P.{1, [1, 2, 3, 4, 5], 9};
    by: u32 = 10;
    r := &mut p.b[0];
    await yield();
    *r += await twice(3) + await twice(await twice(4)) * 2;
    await bump(p.b[mut 1..4], &by);
    expect(p.b[4] == 5);
    q := await big(p);
    expect(q.a == 1 && q.c == 9 && q.b[0] == 39 && q.b[1] == 12 && q.b[3] == 14 && q.b[4] == 7);
    expect(by > 5 && await twice(by) == 20);
    note(6);
}
#test preserves :: () { id := spawned(task_spawn(locals())); settle(); #assert(logged() == 6 && !task_active(id)); }

// Early exits run pending cleanup once, after the suspension.
#async step :: (bad: bool) -> Result(O, u8) {
    o := O.{1};
    await yield();
    if (bad) { return .Err(7); }
    return .Ok(O.{2});
}
#async chain :: (bad: bool) -> Result(u32, u8) {
    defer note(3);
    outer := O.{4};
    inner := await step(false)?;
    note(8);
    other := await step(bad)?;
    note(9);
    return .Ok(inner.x);
}
#async run :: (bad: bool) { match (await chain(bad)) { .Ok(x) => { note(x); }, .Err(x) => { note(5); }, } }
#test early_exit :: () {
    a := task_spawn(run(false));
    settle();
    #assert(logged() == 181922432);
    b := task_spawn(run(true));
    settle();
    #assert(logged() == 1812435);
}
"""
cancel = "#executor(2);\n#event e;\n#shared go: u32 = 0;\n" + log + """
#async child :: (o: O) { mine := O.{5}; await until(e, false); }
#async work :: (a: O, b: O) {
    defer note(6);
    await yield();
    c := O.{3};
    await child(a);
}
#test before_first_poll :: () {
    id := spawned(task_spawn(work(O.{1}, O.{2})));
    #assert(logged() == 0 && task_cancel(id));
    #assert(logged() == 21 && !task_active(id) && !task_cancel(id));
    settle();
    #assert(logged() == 0);
}
#test at_first_await :: () {
    id := spawned(task_spawn(work(O.{1}, O.{2})));
    #assert(task_poll() && task_cancel(id) && logged() == 621);
    settle();
    #assert(logged() == 0);
}
#test in_child :: () {
    id := spawned(task_spawn(work(O.{1}, O.{2})));
    settle();
    #assert(task_cancel(id));
    #assert(logged() == 51362);
    event_signal(e);
    settle();
    #assert(logged() == 0);
}

// An argument that is ready while a later one still waits.
#async later :: () -> u32 { await yield(); return 1; }
#async both :: (o: O, x: u32) {}
#async pending_argument :: () { await both(O.{7}, await later()); }
#test argument :: () {
    id := spawned(task_spawn(pending_argument()));
    #assert(task_poll() && logged() == 0 && task_cancel(id) && logged() == 7);
    id2 := task_spawn(pending_argument());
    settle();
    #assert(logged() == 7);
}

// A full executor releases the arguments and keeps other tasks intact.
#test exhausted :: () {
    a := spawned(task_spawn(child(O.{1})));
    b := spawned(task_spawn(child(O.{2})));
    #assert(a != 999 && b != 999 && a != b);
    #assert(spawned(task_spawn(child(O.{3}))) == 999 && logged() == 3);
    settle();
    #assert(task_active(a) && task_active(b) && task_cancel(a) && logged() == 51);
    // The slot is used again, under a new identifier.
    c := spawned(task_spawn(child(O.{4})));
    #assert(c != 999 && c != a && !task_active(a) && !task_cancel(a) && task_active(c));
    #assert(!task_cancel(31) && !task_cancel(0xFFFFFFFF) && logged() == 0);
}

// A signal for a cancelled task can wake its successor, which checks again.
#async gated :: () { await until(e, atomic_load(go) > 0); note(1); }
#test stale_signal :: () {
    a := spawned(task_spawn(gated()));
    settle();
    #assert(task_cancel(a));
    b := spawned(task_spawn(gated()));
    event_signal(e);
    settle();
    #assert(logged() == 0 && task_active(b));
    atomic_store(go, 1);
    event_signal(e);
    settle();
    #assert(logged() == 1 && !task_active(b));
}

// Tasks can cancel and start each other, but not cancel themselves.
#async killer :: () {
    id := atomic_load(go);
    expect(task_cancel(id) && !task_cancel(id));
    next := spawned(task_spawn(child(O.{8})));
    expect(next != 999 && next != id);
    atomic_store(go, next);
    await yield();
    expect(task_active(next));
}
#async suicide :: () { expect(!task_cancel(atomic_load(go))); note(4); await yield(); note(2); }
#test from_tasks :: () {
    victim := spawned(task_spawn(child(O.{1})));
    atomic_store(go, victim);
    k := task_spawn(killer());
    settle();
    #assert(logged() == 51 && task_active(atomic_load(go)) && task_cancel(atomic_load(go)) && logged() == 58);
    atomic_store(go, spawned(task_spawn(suicide())));
    settle();
    #assert(logged() == 42);
}
"""


class Async(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.obj = Path(tmp.name) / "a.o"

    def invoke(self, source, mode="check", target=None, error=None, options=()):
        args = [compiler, mode, *options, *(["--target=" + target] if target else []), "-"]
        if mode == "object":
            args.append(self.obj)
        result = subprocess.run(args, input=source, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, int(error is not None), result.stdout + result.stderr)
        if error:
            self.assertIn(error, result.stderr, source)
            self.assertNotIn("LLVM ERROR", result.stderr)
        return result.stdout

    def test_rejected(self):
        for name, (source, error) in rejected.items():
            with self.subTest(name):
                self.invoke(head + source, error=error)
        self.invoke("#async f :: () {} g :: () { x := task_spawn(f()); }", error="tasks need an #executor")
        for count in (0, 33):
            self.invoke(f"#executor({count});", error="executor capacity must be 1 through 32")
        self.invoke("#async f :: () {}", target=rv32, error="async functions require atomic")

    def test_accepted(self):
        for source in accepted:
            with self.subTest(source):
                self.invoke(head + source)
                self.invoke(head + source, "object", m33)

    def test_behaviour(self):
        self.assertIn("5 passed, 0 failed", self.invoke(behaviour, "test"))

    def test_cancellation(self):
        self.assertIn("7 passed, 0 failed", self.invoke(cancel, "test"))

    def test_optimized(self):
        """Tests run unoptimized, so repeat them as programs that clang optimizes."""
        exe = self.obj.with_suffix("")
        for source in (behaviour, cancel):
            plain = re.sub(r"#test (\w+)", r"\1", source).replace("#assert(", "expect(")
            for name in re.findall(r"#test (\w+)", source):
                for level in ("-O0", "-O2"):
                    with self.subTest(name, level=level):
                        ir = self.invoke(plain + f"main :: () -> i32 {{ {name}(); return 0; }}\n", "ir")
                        subprocess.run(["clang", level, "-Wno-override-module", "-x",
                                        "ir", "-", "-o", exe], input=ir, text=True, check=True)
                        subprocess.run([exe], check=True, timeout=20)

    def test_example(self):
        out = subprocess.check_output([compiler, "test", repo / "examples/async.alloy"], text=True)
        self.assertIn("2 passed, 0 failed", out)

    def test_code(self):
        source = (repo / "examples/async.alloy").read_text().replace("../std/", str(repo / "std") + "/")
        for target in (m33, m4):
            for level in ("-O0", "-O2", "-Oz"):
                with self.subTest(target=target, level=level):
                    self.invoke(source, "object", target, options=[level])
                    names = subprocess.check_output(["llvm-nm", "-u", self.obj], text=True).split()
                    names = [n for n in names if n != "U"]
                    self.assertFalse(set(names) - {"memcpy", "memset", "memmove", "__aeabi_memcpy",
                                                   "__aeabi_memcpy4", "__aeabi_memcpy8", "__aeabi_memclr"}, names)
                    self.assertFalse([n for n in names if re.search("alloc|free", n)])


if __name__ == "__main__":
    unittest.main()
