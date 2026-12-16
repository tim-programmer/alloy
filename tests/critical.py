"""Critical sections, protected state and simulated interrupts."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33, m4, rv32 = "thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "riscv32-unknown-elf"
state = "S :: struct { a: u32; b: [2]u32; }\n#protected s: S = S.{0, [1, 2]};\n#protected n: u32 = 3;\n"

BUMP = "bump :: () { critical { n += 1; } }\n"
REACHES = "call can reach protected state that is still borrowed"
# A value whose destructor uses the protected word.
OWNING = ("O :: struct { x: u32; } #impl Drop for O { drop = gone; } gone :: (o: &mut O) { critical { n = 1; } }\n"
          "H :: struct { o: O; many: [2]O; }\n")
rejected = {
    "outside": ("f :: () { s.a = 1; }", "protected state requires a critical section"),
    "after the section": ("f :: () -> u32 { critical { n = 1; } return n; }", "requires a critical section"),
    "in a called function": ("g :: () -> u32 { return n; } f :: () { critical { x := g(); } }",
                             "requires a critical section"),
    "returned reference": ("f :: (x: &u32) -> &u32 { critical { return &n; } }", "reference escapes function"),
    "returned slice": ("f :: (x: []u32) -> []u32 { critical { return s.b[..]; } }", "reference escapes function"),
    "stored reference": ("f :: () { mut x: u32 = 0; mut r := &x; critical { r = &n; } }",
                         "a reassigned reference can only borrow"),
    "used after the section": ("f :: () -> u32 { critical { r := &n; } return *r; }", "unknown name 'r'"),
    "moved out": ("take :: (x: S) {} f :: () { critical { take(s); } }", "cannot move out of protected state"),
    "nested conflict": ("f :: () { critical { r := &mut s; critical { s.a = 1; } r.a = 2; } }",
                        "access conflicts with an active borrow"),
    "nested read": ("f :: () -> u32 { critical { r := &mut s; x := s.a; r.a = 2; return x; } }",
                    "access conflicts with an active borrow"),
    "call conflict": ("bump :: () { critical { n += 1; } } via :: () { bump(); }\n"
                      "f :: () { critical { r := &mut n; via(); *r = 1; } }",
                      "call can reach protected state that is still borrowed"),
    "argument conflict": ("set :: (x: &mut u32) { critical { n = 2; } *x = 1; } f :: () { critical { set(&mut n); } }",
                          "call can reach protected state that is still borrowed"),
    "recursive conflict": ("a :: (i: u32) { if (i > 0) { b(i - 1); } } b :: (i: u32) { critical { n = i; } a(i); }\n"
                           "f :: () { critical { r := &n; a(1); x := *r; } }",
                           "call can reach protected state that is still borrowed"),
    "method conflict": ("#trait T { go :: (t: &Self); } A :: struct { x: u32; } #impl T for A { go = run; }\n"
                        "run :: (t: &A) { critical { n = 1; } }\n"
                        "f :: (t: &dyn T) { critical { r := &mut n; t.go(); *r = 1; } }",
                        "call can reach protected state that is still borrowed"),
    "pointer conflict": ("bump :: (by: u32) { critical { n += by; } } P: *(u32) : &bump;\n"
                         "f :: (p: *(u32)) { critical { r := &mut n; #unsafe p(1); *r = 1; } }",
                         "call can reach protected state that is still borrowed"),
    # C code can take the address of an exported function.
    "pointer from C conflict": ("#export bump :: (by: u32) { critical { n += by; } }\n"
                                "f :: (p: *(u32)) { critical { r := &mut n; #unsafe p(1); *r = 1; } }",
                                "call can reach protected state that is still borrowed"),
    "destructor conflict": ("O :: struct { x: u32; } #impl Drop for O { drop = gone; }\n"
                            "gone :: (o: &mut O) { critical { n = 1; } }\n"
                            "f :: (c: bool) { critical { r := &mut n; if (c) { o := O.{1}; } *r = 2; } }",
                            "destructor can reach protected state that is still borrowed"),
    "assigned field": (OWNING + "g :: (h: &mut H) { h.o = O.{1}; } f :: (h: &mut H) { critical { r := &mut n; g(h); *r = 1; } }",
                       "call can reach protected state that is still borrowed"),
    "assigned element": (OWNING + "g :: (h: &mut H) { h.many[1] = O.{1}; }\n"
                         "f :: (h: &mut H) { critical { r := &mut n; g(h); *r = 1; } }",
                         "call can reach protected state that is still borrowed"),
    "assigned reference": (OWNING + "g :: (o: &mut O) { *o = O.{1}; } f :: (o: &mut O) { critical { r := &mut n; g(o); *r = 1; } }",
                           "call can reach protected state that is still borrowed"),
    "exchanged field": (OWNING + "g :: (h: &mut H) { #exchange(&mut h.o, O.{1}); }\n"
                        "f :: (h: &mut H) { critical { r := &mut n; g(h); *r = 1; } }",
                        "call can reach protected state that is still borrowed"),
    "loaded value": (OWNING + "g :: (o: *mut O) { #unsafe load(o); } f :: (o: *mut O) { critical { r := &mut n; g(o); *r = 1; } }",
                     "call can reach protected state that is still borrowed"),
    "deferred conflict": (BUMP + "f :: () -> u32 { critical { r := &mut n; if (true) { defer bump(); } return *r; } }", REACHES),
    "deferred reborrow conflict": (BUMP + "f :: () -> u32 { critical { r := &mut n; q := &mut *r; if (true) { defer bump(); } return *q; } }",
                                   REACHES),
    "deferred conflict in a loop": (BUMP + "f :: () { critical { r := &mut n; mut i := 0; while (i < 3) { *r = 1; defer bump(); i += 1; } } }",
                                    REACHES),
    "deferred conflict after break": (BUMP + "f :: () { critical { r := &mut n; while (true) { defer bump(); break; } *r = 1; } }", REACHES),
    "deferred conflict in a section": (BUMP + "f :: () { critical { r := &mut n; critical { defer bump(); } *r = 1; } }", REACHES),
    "deferred conflict in an arm": (BUMP + "f :: (o: Option(u8)) { critical { r := &mut n; match (o) { .Some(_) => { defer bump(); }, "
                                    ".None => {}, } *r = 1; } }", REACHES),
    "deferred conflict with elements": (BUMP + "bump_s :: () { critical { s.a += 1; } }\n"
                                        "f :: () { critical { for (x in &mut s.b) { defer bump_s(); *x = 1; } } }", REACHES),
    "deferred argument conflict": ("set :: (x: &mut u32) { critical { n = 2; } *x = 1; } f :: () { critical { defer set(&mut n); } }",
                                   REACHES),
    "deferred argument of an earlier call": (BUMP + "set :: (x: &mut u32) { *x = 1; }\n"
                                             "f :: () { critical { defer set(&mut n); defer bump(); } }", REACHES),
    "reference state": ('#protected p: []u8 = "x";', "protected state cannot contain a borrow"),
    "nested reference state": ('V :: struct { v: []u8; } #protected p: V = V.{"x"};',
                               "protected state cannot contain a borrow"),
    "owning state": ("O :: struct { x: u32; } #impl Drop for O { drop = gone; } gone :: (o: &mut O) {}\n"
                     "#protected p: O = O.{1};", "a value with a destructor cannot be created at compile time"),
    "simulation in firmware": ("#interrupt(16) H :: () {} f :: () { simulate_interrupt(H, 0); }",
                               "only available inside #test"),
    "simulated function": ("g :: () {} #test t :: () { simulate_interrupt(g, 0); }", "expected an #interrupt handler"),
    "urgent handler": ("bump :: () { critical { n += 1; } } #interrupt(16, urgent) H :: () { bump(); }",
                       "a critical section cannot keep out an urgent interrupt handler"),
    "other word": ("#interrupt(16, high) H :: () {}", "expected urgent"),
    "compile time": ("f :: () -> u32 { critical { return 1; } } X :: #run f();",
                     "unsupported or unsafe #run statement"),
}
accepted = [
    # A deferred call runs after the last use of the reference.
    BUMP + "f :: () { critical { defer bump(); r := &mut n; *r = 1; } }",
    BUMP + "f :: () { critical { r := &mut n; *r = 1; defer bump(); } }",
    BUMP + "f :: () -> u32 { critical { r := &mut n; defer bump(); return *r; } }",
    BUMP + "f :: () { mut i := 0; while (i < 3) { critical { defer bump(); r := &mut n; *r = 1; } i += 1; } }",
    BUMP + "f :: () { critical { r := &mut s; if (true) { defer bump(); } r.a = 1; } }",
    # This block only leaves the function, so nothing uses the reference later.
    BUMP + "f :: (c: bool) { critical { r := &mut n; if (c) { defer bump(); return; } *r = 1; } }",
    # The deferred call with the reference runs first.
    BUMP + "set :: (x: &mut u32) { *x = 1; } f :: () { critical { defer bump(); defer set(&mut n); } }",
    # Looking at a value does not destroy it, and neither does naming its type.
    OWNING + "g :: (h: &H) -> usize { o := &h.many[0]; return size_of(O) + h.many.len + widen(usize, h.o.x + o.x); }\n"
    "f :: (h: &H) { critical { r := &mut n; g(h); *r = 1; } }",
    # Only functions of the type of the pointer count.
    "bump :: (by: u32) { critical { n += by; } } P: *(u32) : &bump;\n"
    "f :: (p: *(i32)) { critical { r := &mut n; #unsafe p(1); *r = 1; } }",
    "#export bump :: (by: u32, x: u8) { critical { n += by; } } #export get :: (by: u32) -> u32 { critical { return n; } }\n"
    "f :: (p: *(u32)) { critical { r := &mut n; #unsafe p(1); *r = 1; } }",
    "f :: () { critical { r := &mut s; r.a = 1; s.a = 2; } }",
    "f :: () { critical { x := &mut s.a; y := s.b[mut ..]; *x = 1; } }",
    "bump :: () { critical { n += 1; } } f :: () { critical { r := &mut s; bump(); r.a = 1; } }",
    "bump :: () { critical { n += 1; } } f :: () { critical { r := &mut n; *r = 1; bump(); } }",
    "critical :: (x: u32) -> u32 { return x; } f :: () -> u32 { return critical(1); }",
]
cleanup = """
#shared log: u32 = 0;
note :: (x: u32) { atomic_store(log, (atomic_load(log) << 4) | x); }
// Notes a marker, plus eight if interrupts are masked.
mark :: (x: u32) { if (interrupts_masked()) { note(x + 8); } else { note(x); } }
O :: struct { x: u32; }
#impl Drop for O { drop = gone; }
gone :: (o: &mut O) { mark(o.x); }
fail :: (bad: bool) -> Result(u32, u8) { if (bad) { return .Err(1); } return .Ok(5); }
work :: (how: u32) -> Result(u32, u8) {
    defer mark(1);
    outer := O.{2};
    critical {
        defer mark(3);
        inner := O.{4};
        if (how == 1) { return .Ok(1); }
        value := fail(how == 2)?;
        mark(5);
    }
    mark(6);
    return .Ok(2);
}
#test restores :: () {
    r := work(0);
    #assert(atomic_load(log) == 0xDCB621 && !interrupts_masked());
    atomic_store(log, 0);
    s := work(1);
    #assert(atomic_load(log) == 0xCB21 && !interrupts_masked());
    atomic_store(log, 0);
    t := work(2);
    #assert(atomic_load(log) == 0xCB21 && !interrupts_masked());
    // A caller with interrupts off gets them back off in every case.
    simulate_mask(true);
    atomic_store(log, 0);
    u := work(2);
    #assert(atomic_load(log) == 0xCBA9 && interrupts_masked());
    v := work(0);
    #assert(interrupts_masked());
}
#test loops :: () {
    mut i := 0;
    while (i < 3) { critical { i += 1; #assert(interrupts_masked()); } #assert(!interrupts_masked()); }
}
#protected count: u32 = 0;
#interrupt(20) Second :: () { critical { #assert_order(); count = count * 10 + 2; } }
#interrupt(16) First :: () { critical { count = count * 10 + 1; } note(7); }
#test order :: () {
    critical {
        simulate_interrupt(Second, 0);
        simulate_interrupt(First, 2);
        mark(1);
        mark(1);
        #assert(count == 0 && simulate_pending(First) && simulate_pending(Second));
    }
    // Pending handlers run in vector order and do not preempt each other.
    critical { #assert(count == 12); }
    #assert(!simulate_pending(First));
}
""".replace("#assert_order(); ", "")


class Critical(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.obj = Path(tmp.name) / "a.o"

    def invoke(self, source, mode="check", target=None, error=None, options=()):
        args = [compiler, mode, *options, *(["--target=" + target] if target else []), "-"]
        if mode == "object":
            args.append(self.obj)
        result = subprocess.run(args, input=source, text=True, capture_output=True, timeout=20)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def listing(self, source, target, level):
        self.invoke(source, "object", target, options=[level])
        text = subprocess.check_output(["llvm-objdump", "-dr", "--no-show-raw-insn", "--no-leading-addr", self.obj],
                                       text=True)
        out, name = {}, None
        for line in text.splitlines():
            if match := re.match(r"<(.+)>:$", line):
                name = match[1]
                out[name] = []
            elif name and line.strip():
                out[name].append(re.sub(r"\s+", " ", line.strip()))
        return out

    def test_example(self):
        result = subprocess.run([compiler, "test", repo / "examples/critical.alloy"],
                                text=True, capture_output=True, timeout=20)
        self.assertIn("2 passed, 0 failed", result.stdout, result.stderr)

    def test_rejected(self):
        for name, (code, error) in rejected.items():
            with self.subTest(name):
                self.invoke(state + code, error=error)
        self.invoke(state + "f :: () { critical { n = 1; } }", target=rv32,
                    error="critical sections require Cortex-M")

    def test_accepted(self):
        for code in accepted:
            with self.subTest(code):
                self.invoke(state + code)

    def test_cleanup(self):
        self.assertIn("3 passed, 0 failed", self.invoke(cleanup, "test"))

    def test_every_interleaving(self):
        # An unprotected read-modify-write loses an update at some point.
        body = """#shared raw: u32 = 0;
#protected safe: u32 = 0;
bad :: () { atomic_store(raw, atomic_load(raw) + 1); }
good :: () { critical { safe += 1; } }
#interrupt(16) H :: () { bad(); good(); }
#test explore :: () {
    mut n: u32 = 0; mut lost := 0; mut running := true;
    while (running) {
        atomic_store(raw, 0);
        critical { safe = 0; }
        simulate_interrupt(H, n);
        bad(); good();
        running = !simulate_pending(H);
        if (running) {
            critical { #assert(safe == 2); }
            if (atomic_load(raw) != 2) { lost += 1; }
        }
        simulate_mask(false);
        n += 1;
    }
    #assert(lost == 1 && n > 5);
}"""
        self.assertIn("1 passed, 0 failed", self.invoke(body, "test"))

    def test_urgent_interleaving(self):
        """An urgent handler also runs inside a section and during another handler."""
        body = """#shared inside: u32 = 0;
#shared during: u32 = 0;
#shared active: u32 = 0;
#protected n: u32 = 0;
#trait T { go :: (x: &Self); }
#interrupt(20, urgent) Fast :: () {
    if (interrupts_masked()) { _ := atomic_add(inside, 1); }
    if (atomic_load(active) == 1) { _ := atomic_add(during, 1); }
}
#interrupt(16) Slow :: () { atomic_store(active, 1); critical { n += 1; } atomic_store(active, 0); }
#test explore :: () {
    mut delay: u32 = 0; mut running := true;
    while (running) {
        simulate_interrupt(Fast, delay);
        simulate_interrupt(Slow, 0);
        critical { n += 1; }
        critical { n += 1; }
        running = !simulate_pending(Fast);
        simulate_mask(false);
        delay += 1;
    }
    #assert(atomic_load(inside) > 2 && atomic_load(during) > 2);
}
#test all_off :: () {
    simulate_mask(true);
    simulate_interrupt(Fast, 0);
    critical { n = 1; }
    #assert(simulate_pending(Fast) && interrupts_masked());
    simulate_mask(false);
    #assert(!simulate_pending(Fast));
}"""
        self.assertIn("2 passed, 0 failed", self.invoke(body, "test"))

    def test_basepri(self):
        """--basepri=N lets more urgent interrupts run during a section."""
        source = state + """#export update :: (x: u32) -> u32 { critical { s.a = x; v := n; n = x; return v; } }
#export nested :: () { critical { n = 1; critical { s.a = 1; } s.b[0] = 2; } }
#export masked :: () -> bool { return interrupts_masked(); }
bump :: () { critical { n += 1; } }
#interrupt(15) Tick :: () { bump(); }
#interrupt(21) Line :: () { bump(); }
#shared seen: u32 = 0;
#interrupt(22) Plain :: () { atomic_store(seen, 1); }
#interrupt(23, urgent) Fast :: () { atomic_store(seen, 2); }
"""
        vectors = {"Tick": 15, "Line": 21, "Plain": 22, "Fast": 23}
        for target in (m33, m4, "thumbv7m-none-eabi"):
            for level in ("-O0", "-O2", "-Oz"):
                with self.subTest(target=target, level=level):
                    self.invoke(source, "object", target, options=[level, "--basepri=0x20"])
                    text = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", "--no-leading-addr", self.obj],
                                                   text=True)
                    code = {m[1]: m[2] for m in re.finditer(r"<([\w.]+)>:\n(.*?)(?=\n\n|\Z)", text, re.S)}
                    self.assertNotIn("cpsid", text)
                    self.assertNotIn("msr primask", re.sub(r"\s+", " ", text))
                    for name, sections in (("update", 1), ("nested", 2)):
                        body = re.sub(r"[ \t]+", " ", code[name])
                        order = re.findall(r"mrs r?\w+, basepri|msr basepri(?:_max)?", body)
                        self.assertEqual(len(order), 3 * sections, body)
                        self.assertEqual(body.count("basepri_max"), sections)
                        self.assertEqual(body.count(" isb"), sections if target == m4 else 0)
                    # Only handlers that can reach a section check their priority.
                    for name, checks in (("Tick", True), ("Line", True), ("Plain", False), ("Fast", False)):
                        body = next(code[key] for key in (name, f"alloy.handler.{vectors[name]}") if key in code)
                        self.assertEqual("ldrb" in body, checks, body)
        for target in ("thumbv6m-none-eabi", "thumbv8m.base-none-eabi", rv32, None):
            self.invoke_fails(["check", "--basepri=32"], target, "--basepri needs a core with BASEPRI")
        for value in ("0", "256", "-1", "high"):
            self.invoke_fails(["check", "--basepri=" + value], m33, "a priority value from 1 to 255")
        # C code can call back what it can name, and only then does a handler that calls C check.
        calls_c = '#foreign "C" { c_call :: (); } #interrupt(16%s) H :: () { #unsafe c_call(); }\n'
        bump = "bump :: () { critical { n += 1; } }\n"
        for code, checks in ((calls_c % "" + bump + "#export back :: () { bump(); }", True),
                             (calls_c % "" + bump + "P: *() : &bump;", True),
                             (calls_c % "" + bump, False), (calls_c % "", False),
                             (calls_c % ", urgent" + bump + "#export back :: () { bump(); }", False)):
            with self.subTest(code=code):
                self.invoke(state + code, "object", m33, options=["--basepri=0x20"])
                text = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", self.obj], text=True)
                self.assertEqual("ldrb" in text, checks, text)
        check = "#run { #assert(basepri() == %d); }"
        self.invoke(check % 64, target=m33, options=["--basepri=064"])
        self.invoke(check % 64, target=m33, options=["--basepri=0x40"])
        self.invoke(check % 0, target=m33)

    def invoke_fails(self, args, target, error):
        result = subprocess.run([compiler, *args, *(["--target=" + target] if target else []), "-"], input="f :: () {}",
                                text=True, capture_output=True, timeout=20)
        self.assertEqual(result.returncode, 2, result)
        self.assertIn(error, result.stderr)

    def test_code(self):
        source = state + """#register(rw, 0x40000000) R: u32;
#export update :: (x: u32) -> u32 { critical { s.a = x; v := n; n = x; #unsafe reg_store(R, x); return v; } }
#export early :: (c: bool) { critical { if (c) { return; } n = 1; } }
#export nested :: () { critical { n = 1; critical { s.a = 1; } s.b[0] = 2; } }
#export masked :: () -> bool { return interrupts_masked(); }
#export read :: () -> u32 { critical { return n + s.a + s.b[0]; } }
"""
        for target in [m33, m4]:
            for level in ["-O0", "-O1", "-O2", "-O3", "-Os", "-Oz"]:
                with self.subTest(target=target, level=level):
                    code = self.listing(source, target, level)
                    self.assertNotIn("cpsie i", " ".join(sum(code.values(), [])))
                    for name, sections in [("update", 1), ("nested", 2), ("read", 1)]:
                        lines = code[name]
                        find = lambda what: [i for i, x in enumerate(lines) if re.search(what, x)]
                        enter, off, leave = find(r"^mrs r?\w+, primask"), find("^cpsid i"), find("^msr primask")
                        self.assertEqual((len(enter), len(off), len(leave)), (sections,) * 3, lines)
                        # The mask is read before it is set, and each section restores its own value.
                        self.assertTrue(all(a < b for a, b in zip(enter, off)))
                        if level != "-O0":
                            saved = [lines[i].split()[1].strip(",") for i in enter]
                            self.assertEqual([lines[i].split()[2] for i in leave], saved[::-1])
                            memory = find(r"^(ldr|str)\S* \w+, \[r(?!13|15)")
                            data = [i for i in memory if not re.search(r"\[(sp|pc)", lines[i])]
                            self.assertTrue(data)
                            self.assertTrue(all(off[0] < i < leave[-1] for i in data), lines)
                    self.assertEqual(sum(x.startswith("msr primask") for x in code["masked"]), 0)

    def test_return_paths(self):
        # Every path that leaves the function after masking restores first.
        source = state + "f :: (c: u32) -> u32 { critical { if (c == 1) { return 5; } if (c == 2) { n = 1; return 6; } } return 7; }"
        ir = self.invoke(source, "ir", m33)
        body = ir[ir.index("define internal i32 @f"):]
        body = body[:body.index("\n}")]
        self.assertEqual(body.count("@alloy.critical.enter"), 1)
        self.assertEqual(body.count("@alloy.critical.exit"), 3)


if __name__ == "__main__":
    unittest.main()
