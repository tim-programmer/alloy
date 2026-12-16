"""Modules imported by name: their names, and what stays in their objects."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

compiler = Path(sys.argv.pop(1)).resolve()
angles = """
FULL_TURN: i32 : 1 << 24;
TABLE: [3]i32 = [1, 2, 3];
Vec :: struct { x: i32; y: i32; }
#opaque Key :: struct { id: i32; }
Mode :: enum u8 { idle, busy }
Reading :: union { Missing, Ready(i32) }
#trait Size { size :: (v: &Self) -> i32; }
vec_size :: (v: &Vec) -> i32 { return v.x + v.y; }
#impl Size for Vec { size = vec_size; }
#generic(T: Size) double_size :: (v: &T) -> i32 { return T.size(v) * 2; }
#generic(T: type, N: usize) Buf :: struct { items: [N]T; }
#generic(T: type, N: usize) first :: (b: &Buf(T, N)) -> &T { return &b.items[0]; }
clamp :: (x: i32) -> i32 { if (x > FULL_TURN) { return FULL_TURN; } return x; }
floor :: (x: i32) -> i32 { return clamp(floor_by(x)); }
floor_by :: (x: i32) -> i32 { return x - 1; }
floored :: (x: i32) -> i32 { return floor(x); }
#export twice :: (x: i32) -> i32 { return clamp(x +% x); }
#export vec_sum :: (v: &Vec) -> i32 { return vec_size(v); }
mut counter: [1]u32 = [0];
#shared hits: u32 = 0;
#export bump :: () -> u32 { #unsafe { counter[0] += 1; return counter[0]; } }
peek :: () -> u32 { return #unsafe counter[0]; }
hit :: () { _ := atomic_add(hits, 1); }
#test twice_doubles :: () { #assert(twice(2) == 4); }
"""


class Modules(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="alloy modules ")
        self.root = Path(self.tmp.name)
        self.write("angles.alloy", angles)

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(exist_ok=True)
        path.write_text(text, newline="\n")
        return path

    def invoke(self, source, mode="check", error=None, name="main.alloy", args=()):
        path = self.write(name, source)
        result = subprocess.run([compiler, mode, *args, path, *([path.with_suffix(".o")] if mode == "object" else [])],
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, int(error is not None), (source, result))
        if error:
            self.assertIn(error, result.stderr)
        return result.stderr if error else result.stdout

    def passes(self, source):
        """Runs the only test in the source, and none of an imported module."""
        self.assertEqual(self.invoke(source, "test"), "PASS t\n1 passed, 0 failed\n")

    def symbols(self, name):
        text = subprocess.check_output(["llvm-nm", self.root / name], text=True)
        return {line.split()[-1]: line.split()[-2] for line in text.splitlines()}

    def test_forms(self):
        self.passes("""
#import angles;
#import angles as other;
#import angles.FULL_TURN;
#import angles.FULL_TURN as TURN;
#import "angles.alloy" as path;
#test t :: () {
    #assert(angles.FULL_TURN == 1 << 24 && other.FULL_TURN == FULL_TURN);
    #assert(TURN == path.FULL_TURN);
}""")

    def test_names(self):
        """A qualified name works wherever a name does, and private names do not clash."""
        self.passes("""
#import angles;
#import angles.Size;
clamp :: (x: i32) -> i32 { return x + 1; }
Vec :: struct { z: i32; }
vec_size :: (v: &Vec) -> i32 { return v.z; }
#impl angles.Size for Vec { size = vec_size; }
#generic(T: angles.Size) sized :: (v: &T) -> i32 { return T.size(v); }
#insert angles.double_size(Vec) as doubled;
#insert angles.Buf(u8, 3) as Three;
WIDE: i32 : #run angles.twice(21);
SPACE: [angles.FULL_TURN >> 22]u8 = [0; 4];
shown :: (r: angles.Reading) -> i32 {
    match (r) { .Ready(n) => { return n; }, .Missing => { return 0; } }
}
through :: (v: &dyn angles.Size) -> i32 { return v.size(); }
#test t :: () {
    mine := Vec.{4};
    v := angles.Vec.{1, 2};
    b := angles.Buf(u8, 2).{[9, 8]};
    three := Three.{[1, 2, 3]};
    mode := angles.Mode.busy;
    #assert(clamp(1) == 2 && angles.clamp(1) == 1 && WIDE == 42 && SPACE.len == 4);
    #assert(sized(&mine) == 4 && sized(&v) == 3 && doubled(&mine) == 8 && angles.double_size(&v) == 6);
    #assert(*angles.first(&b) == 9 && three.items[2] == 3 && angles.TABLE[1] == 2);
    #assert(shown(angles.Reading.Ready(5)) + shown(.Missing) == 5 && mode == angles.Mode.busy);
    #assert(through(dyn(Size, &v)) + through(dyn(angles.Size, &mine)) == 7);
    #assert(size_of(angles.Vec) == 8 && offset_of(angles.Vec, y) == 4);
    // The module has its own floor, which the builtin does not replace there.
    #assert(angles.floored(3) == 2 && floor(3.5) == 3.0);
    match (v) { angles.Vec.{x, y} => { #assert(x == 1 && y == 2); } }
}""")
        # A local can hide a name that was imported on its own.
        self.passes("#import angles.FULL_TURN; #test t :: () { FULL_TURN := 3; #assert(FULL_TURN == 3); }")

    def test_objects(self):
        """Both objects link, as only one has the exported functions."""
        for level in ("-O0", "-O2"):
            self.invoke(angles, "object", name="angles.alloy", args=[level])
            self.invoke("""
#import angles;
#export work :: () -> i32 {
    v := angles.Vec.{3, 4};
    _ := angles.bump();
    return angles.twice(v.x) + angles.vec_sum(&v) + angles.clamp(1) + narrow(i32, angles.bump());
}""", "object", args=[level])
            found = self.symbols("main.o")
            self.assertEqual({name for name, kind in found.items() if kind == "U"}, {"twice", "vec_sum", "bump"})
            self.assertEqual({name for name, kind in found.items() if kind == "T"}, {"work"})
            # Only the private helper in use comes along, and without its tests or state.
            self.assertFalse([name for name in found if "counter" in name or "peek" in name or "doubles" in name])
            driver = self.write("driver.c", "int work(void);\nint main(void) { return work() != 6 + 7 + 1 + 2; }\n")
            exe = self.root / "linked.exe"
            subprocess.run(["clang", driver, self.root / "main.o", self.root / "angles.o", "-o", exe], check=True, timeout=30)
            subprocess.run([exe], check=True, timeout=10)
        for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
            self.invoke("#import angles; #export f :: () -> i32 { return angles.twice(1); }", "object",
                        args=["--target=" + target])
            self.assertEqual(self.symbols("main.o")["twice"], "U")

    def test_state(self):
        owner = "belongs to another object, so only functions that its module exports can use it"
        for body in ("#unsafe angles.counter[0]", "angles.peek()", "atomic_load(angles.hits)"):
            with self.subTest(body=body):
                self.invoke("#import angles; f :: () -> u32 { return " + body + "; }", error=owner)
        self.invoke("#import angles; g :: () { angles.hit(); } #interrupt(16) H :: () { g(); }", error=owner,
                    args=["--target=thumbv6m-none-eabi"])
        self.invoke("#import angles; f :: () -> u32 { return angles.bump(); }")
        # A test has a single image, and so one copy.
        self.passes("#import angles; #test t :: () { #assert(angles.bump() == 1 && angles.peek() == 1); }")

    def test_executor(self):
        """A program has one executor, and only the module that declares it can use tasks."""
        sched = """
#executor(3);
#event e;
#async wait :: () { await until(e, true); }
#export start :: () -> u32 { match (task_spawn(wait())) { .Some(i) => { return i; }, .None => { return 99; } } }
#export poll :: () { while (task_poll()) {} }
ready :: () -> bool { return task_ready(); }
"""
        self.write("sched.alloy", sched)
        self.write("uart.alloy", "#import sched;\n#export send :: () { _ := sched.start(); }\n")
        self.write("more.alloy", "#executor(1);\n")
        self.write("gen.alloy", '#run { #insert "#executor(" + str(4) + ");"; }\n')
        for source in ("#import sched; #executor(2);", "#executor(2); #import uart;", "#import uart; #import more;",
                       "#import gen; #executor(2);", "#import gen; #import sched;"):
            for mode in ("check", "test"):
                with self.subTest(source=source, mode=mode):
                    printed = self.invoke(source, mode, error="duplicate executor")
                    self.assertIn("previous declaration is here", printed)
        owner = "the executor belongs to another object, so only functions that its module exports can use tasks"
        for body in ("task_poll()", "task_ready()", "task_active(0)", "task_cancel(0)", "sched.ready()"):
            with self.subTest(body=body):
                printed = self.invoke("#import sched; f :: () -> bool { return " + body + "; }", error=owner)
                self.assertIn("declared here", printed)
        self.invoke("#import sched; #async g :: () {} f :: () { _ := task_spawn(g()); }", error=owner)
        # The tasks and their storage are in the object of the module.
        use = "#import sched;\n#export work :: () -> i32 { a := sched.start(); sched.poll(); return narrow(i32, a + sched.start()); }"
        self.invoke(sched, "object", name="sched.alloy")
        self.invoke(use, "object")
        found = self.symbols("main.o")
        self.assertEqual({name for name, kind in found.items() if kind == "U"}, {"start", "poll"})
        self.assertFalse([name for name in found if name.startswith("alloy.")])
        driver = self.write("driver.c", "int work(void);\nint main(void) { return work() != 32; }\n")
        exe = self.root / "linked.exe"
        subprocess.run(["clang", driver, self.root / "main.o", self.root / "sched.o", "-o", exe], check=True, timeout=30)
        subprocess.run([exe], check=True, timeout=10)
        for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
            self.invoke(use, "object", args=["--target=" + target])
            self.invoke(sched, "object", name="sched.alloy", args=["--target=" + target])
        # A test has a single image, and so the executor of the module.
        self.passes("#import sched; #async g :: () {} #test t :: () { #assert(sched.start() == 0); _ := task_spawn(g()); "
                    "sched.poll(); #assert(!sched.ready() && !task_active(0)); }")

    def test_errors(self):
        self.write("clash.h", "long long twice(long long low, long long high);\n")
        self.write("other/angles.alloy", "Vec :: struct { z: u8; } one :: (v: &Vec) -> i32 { return 1; }")
        module = "'angles' is an imported module, write 'angles.name'"
        for source, error in [
            ("#import angles.nothing;", "module 'angles' does not declare 'nothing'"),
            ("#import angles.twice_doubles;", "module 'angles' does not declare 'twice_doubles'"),
            ("#import nowhere;", "cannot read import nowhere.alloy"),
            ("#import angles; f :: () -> i32 { return angles.nothing; }", "unknown name 'angles.nothing'"),
            ("#import angles; f :: () { angles.nothing(); }", "unknown function 'angles.nothing'"),
            ("#import angles; f :: (x: angles.Nothing) {}", "unknown type 'angles.Nothing'"),
            ("#import angles; f :: () -> i32 { return FULL_TURN; }", "unknown name 'FULL_TURN'"),
            ("#import angles; f :: (angles: i32) {}", module),
            ("#import angles; f :: () -> i32 { return angles . FULL_TURN; }", module),
            ("#import angles; angles.more :: 3;", "cannot declare a name in an imported module"),
            ("#import angles; f :: () { angles.more := 3; }", "cannot declare a name in an imported module"),
            ("#import angles.Vec; Vec :: struct { z: i32; }", "duplicate declaration of 'Vec'"),
            ("#import angles.Vec; #import angles.Mode as Vec;", "duplicate declaration of 'Vec'"),
            ("#import angles as x; #import angles.twice as x;", "duplicate declaration of 'x'"),
            ("#import angles; #import angles.twice as angles;", "duplicate declaration of 'angles'"),
            ('#import angles as x; #import "other/angles.alloy" as x;', "duplicate declaration of 'x'"),
            ('#import angles; #import "other/angles.alloy" as far; f :: () -> i32 { return far.one(1); }',
             "expected &far.Vec, found i32"),
            ('#c_import "clash.h"; #import angles; f :: () -> i32 { return angles.twice(1); }', "twice"),
            ("#import angles; #export twice :: () {}", "duplicate declaration of 'twice', which another module exports"),
            ("#import angles; f :: () { k := angles.Key.{1}; }", "'angles.Key' is opaque outside its module"),
            ("#import angles; Vec :: struct { x: i32; y: i32; } f :: (v: &Vec) { angles.vec_sum(v); }",
             "expected &angles.Vec, found &Vec"),
            ("#import main;", "cyclic import"),
        ]:
            with self.subTest(source=source):
                self.invoke(source, error=error)

    def test_program_files(self):
        """A file that the program imports by path is part of it, whoever else names it."""
        self.write("shared.alloy", "Unit :: struct { v: i32; } #export unit :: () -> i32 { return 1; }")
        self.write("user.alloy", '#import "shared.alloy"; #export use_unit :: (u: &Unit) -> i32 { return u.v + unit(); }')
        self.invoke("""
#import "shared.alloy";
#import shared;
#import user;
#export f :: () -> i32 { u := Unit.{2}; s := shared.Unit.{3}; return user.use_unit(&u) + user.use_unit(&s) + unit(); }
""", "object")
        found = self.symbols("main.o")
        self.assertEqual((found["unit"], found["use_unit"]), ("T", "U"))
        # Otherwise it belongs to the module that imports it.
        self.invoke("#import user; #export f :: () -> i32 { u := user.Unit.{2}; return user.use_unit(&u) + user.unit(); }",
                    "object")
        found = self.symbols("main.o")
        self.assertEqual((found["unit"], found["use_unit"]), ("U", "U"))
        # Files of the same name in two folders.
        self.write("a/port.alloy", "ID: i32 : 1; next :: () -> i32 { return ID + 1; }")
        self.write("b/port.alloy", "ID: i32 : 5; next :: () -> i32 { return ID + 1; }")
        self.passes('#import "a/port.alloy" as a; #import "b/port.alloy" as b; '
                    "#test t :: () { #assert(a.next() == 2 && b.next() == 6 && a.ID + b.ID == 6); }")

        # The name that reflection gives does not depend on which file was found first.
        self.write("a/port.alloy", "T :: struct { x: u8; }")
        self.write("b/port.alloy", "T :: struct { x: u64; }")
        self.passes('#import "b/port.alloy" as port; #import "a/port.alloy" as far; '
                    '#run { #insert "A: usize : size_of(" + type_info(far.T).name + ");"; '
                    '#insert "B: usize : size_of(" + type_info(port.T).name + ");"; } '
                    "#test t :: () { #assert(A == 1 && B == 8); }")

    def test_generated(self):
        self.write("reg.h", "#define LIMIT 9\nstruct dev { int id; };\nvoid reg_set(int x);\nvoid poke(void);\n")
        self.write("gen.alloy", """
#import "@std/vector.alloy";
#c_import "reg.h";
Config :: struct { a: u32; b: u16; }
#run {
    #insert "SHIFT: i32 : 5; shifted :: (x: i32) -> i32 { return x << SHIFT; }";
    #insert "FIELD_" + type_info(Config).fields[0].name + ": i32 : 7;";
    #insert "limit: i32 : " + str(c_macro("LIMIT")) + ";";
    #insert "#export bytes :: () -> usize { return size_of(Config); }";
}
uses :: () -> i32 { return shifted(1) + SHIFT; }
#insert vector_new(u32, 4) as new_list;
#export poke :: () { #unsafe reg_set(1); }
low :: () -> i32 { #unsafe reg_set(2); return limit; }
""")
        self.passes("""
#import gen;
#import gen.SHIFT as S;
#import "@std/vector.alloy";
#run {
    #insert "K: i32 : gen.SHIFT;";
    #insert "SIZE: usize : size_of(" + type_info(gen.Config).name + ");";
}
#test t :: () {
    #assert(gen.shifted(1) == 32 && S == 5 && gen.uses() == 37 && gen.FIELD_a == 7 && gen.limit == 9);
    #assert(K == 5 && SIZE == 8 && gen.bytes() == 8);
    mut list := gen.new_list();
    vector_push(&mut list, 3);
    #assert(vector_len(&list) == 1);
}""")
        # The C names of both files are the same, also for a function that the module defines.
        self.invoke('#import gen; #c_import "reg.h"; #export f :: () -> i32 { gen.poke(); d := dev.{1}; '
                    "#unsafe { poke(); reg_set(d.id); } return gen.low(); }", "object")
        self.assertEqual({k for k, v in self.symbols("main.o").items() if v == "U"}, {"poke", "reg_set"})

    def test_tools(self):
        source = "#import angles;\n#import angles.Vec as V;\n\n#export f :: () -> i32 { return angles.vec_sum(&P); }\nP: V = V.{1, 2};\n"
        path = self.write("main.alloy", source)
        for args in (["fmt", "--check"], ["lint", "--warnings-as-errors"], ["doc", f"--output={self.root}/out"]):
            result = subprocess.run([compiler, *args, path], text=True, capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result)
        # A change to the module checks its importer again.
        build = [compiler, "object", f"--cache-dir={self.root}/cache", "--explain-cache", path, self.root / "main.o"]
        for changed in ("miss", "hit", "part"):
            result = subprocess.run(build, text=True, capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result)
            self.assertIn("cache " + changed, result.stdout + result.stderr)
            if changed == "hit":
                self.write("angles.alloy", angles.replace("x: i32; y: i32; }", "x: i32; y: i32; }\n// changed\nMORE: i32 : 1;", 1)
                           .replace("TABLE: [3]i32 = [1, 2, 3]", "TABLE: [3]i32 = [1, 2, 4]"))


unittest.main()
