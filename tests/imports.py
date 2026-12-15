from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
example = Path(__file__).resolve().parents[1] / "examples/interop"


class Imports(unittest.TestCase):
    def invoke(self, *args, status=0):
        result = subprocess.run([compiler, *args], text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, status, result)
        return result.stdout if not status else result.stderr

    def test_c(self):
        main = example / "main.alloy"
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "test"
            self.invoke("build", main, out, example / "sensor.c")
            subprocess.run([out], timeout=5, check=True)
            for target in ("thumbv6m-none-eabi", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                self.invoke("object", "--target=" + target, main, out)
                self.assertIn(b"calibrate", out.read_bytes())
            self.assertIn("i16 signext", self.invoke("ir", main))
            self.assertIn("PASS computed", self.invoke("test", main))

    def test_pointer_arguments(self):
        """Alloy functions pass raw pointers on, and unsafe ones take references as pointers."""
        program = """
Window :: struct { start: *u8; length: usize; }
first :: (p: *u8) -> u8 { return #unsafe *p; }
view :: (p: *mut u8) -> *u8 { return p; }
#unsafe fill :: (p: *mut u8, n: usize, value: u8) {
    data := #unsafe p[mut 0..n];
    for (x in &mut data) { *x = value; }
}
#unsafe total :: (p: *u8, n: usize) -> u32 {
    data := #unsafe p[0..n];
    mut s: u32 = 0;
    for (x in &data) { s = s + widen(u32, *x); }
    return s;
}
#unsafe start :: (p: *mut u8) -> u8 {
    read: *u8 = p;
    w := Window.{p, 1};
    return first(read) + first(w.start) + first(view(p)) + first(p);
}
#test pointers :: () {
    mut buf: [4]u8 = [1, 2, 3, 4];
    #unsafe fill(&mut buf[1], 2, 9);
    #assert(buf[0] == 1 && buf[1] == 9 && buf[2] == 9 && buf[3] == 4);
    #assert(#unsafe total(&buf[0], 4) == 23);
    #assert(#unsafe total(&mut buf[0], 2) == 10);
    #assert(#unsafe start(&mut buf[3]) == 16);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.alloy"
            main.write_text(program)
            self.assertIn("PASS pointers", self.invoke("test", main))
            for target in ("thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                self.invoke("object", "--target=" + target, main, Path(tmp) / "main.o")
            for code, message in [
                    ("plain :: (p: *mut u8) {}\nf :: () { mut b: u8 = 0; plain(&mut b); }",
                     "a reference becomes a raw pointer only in a call to an unsafe function"),
                    ("#unsafe g :: (p: *mut u8) {}\nf :: () { b: u8 = 0; #unsafe g(&b); }",
                     "expected *mut u8, found &u8"),
                    ("#unsafe g :: (p: *mut u8) {}\nf :: (q: *u8) { #unsafe g(q); }",
                     "expected *mut u8, found *u8"),
                    ("f :: (q: *u8) { w: *mut u8 = q; }", "expected *mut u8, found *u8"),
                    ("f :: (q: *mut u16) { w: *u8 = q; }", "expected *u8, found *mut u16")]:
                with self.subTest(code=code):
                    main.write_text(code)
                    self.assertIn(message, self.invoke("check", main, status=1))

    def test_pointer_slices(self):
        """`#unsafe data[lo..hi]` views memory from C, checked against the length it is given."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text(
                "#include <stdint.h>\nconst uint16_t *values(void);\nint32_t *space(void);\n"
                "const uint8_t *nothing(void);\nvoid *opaque(void);\nint32_t sum(void);\n")
            (root / "api.c").write_text(
                '#include "api.h"\nstatic const uint16_t v[] = {10, 20, 30, 40};\nstatic int32_t s[3];\n'
                "const uint16_t *values(void) { return v; }\nint32_t *space(void) { return s; }\n"
                "const uint8_t *nothing(void) { return 0; }\nvoid *opaque(void) { return 0; }\n"
                "int32_t sum(void) { return s[0] + s[1] + s[2]; }\n")
            main = root / "main.alloy"
            header = '#c_import "api.h";\nunknown :: (v: i32) -> i32 { x := v; return #unsafe volatile_load(&x); }\n'
            def program(body):
                main.write_text(header + "main :: () -> i32 {\n" + body + "\n}\n")
                return main
            program("""
                all := #unsafe values()[0..4];
                if (all.len != 4 || all[3] != 40) { return 1; }
                middle := #unsafe values()[1..unknown(3)];
                if (middle.len != 2 || middle[0] != 20) { return 2; }
                room := #unsafe space()[mut 0..3];
                for (i in 0..room.len) { room[i] = narrow(i32, i) * 7; }
                if ((#unsafe sum()) != 21) { return 3; }
                if ((#unsafe nothing()[0..0]).len != 0) { return 4; }
                return 0;""")
            out = root / "program"
            self.invoke("build", main, out, root / "api.c")
            self.assertEqual(subprocess.run([out], timeout=5).returncode, 0)
            # The checks that remain at run time stop the program.
            for bounds in ("0..unknown(-1)", "unknown(3)..2"):
                self.invoke("build", program(f"return narrow(i32, (#unsafe values()[{bounds}]).len);"), out, root / "api.c")
                self.assertLess(subprocess.run([out], timeout=5).returncode, 0, bounds)
            self.invoke("build", program("return narrow(i32, (#unsafe nothing()[0..unknown(1)]).len);"), out, root / "api.c")
            self.assertLess(subprocess.run([out], timeout=5).returncode, 0)
            for body, error in [("_ := values()[0..4];", "slicing a raw pointer requires #unsafe"),
                                ("_ := #unsafe values()[0..];", "slicing a raw pointer requires an end"),
                                ("_ := #unsafe values()[mut 0..4];", "mutable slice requires a writable pointer"),
                                ("_ := #unsafe opaque()[0..4];", "cannot slice a pointer to void"),
                                ("_ := #unsafe values()[3..1];", "slice range ends before it starts"),
                                ("_ := #unsafe values()[-1..1];", "negative slice bound")]:
                self.assertIn(error, self.invoke("check", program(body + " return 0;"), status=1))
            # A function without reference inputs can return such a slice, and only that.
            main.write_text(header + "all :: () -> []u16 { return #unsafe values()[0..4]; }\n"
                            "main :: () -> i32 { a := all(); b := all(); return widen(i32, a[0] + b[1]); }\n")
            self.invoke("check", main)
            main.write_text("local :: () -> []u8 { a: [2]u8 = [1, 2]; return a[0..1]; }\n")
            self.assertIn("reference return needs a reference input, or memory from a raw pointer",
                          self.invoke("check", main, status=1))

    def test_host_object(self):
        """Host objects are position-independent, so a shared library can hold them."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "lib.alloy").write_text(
                "#shared calls: u32 = 0;\nLIMITS: [3]u32 = [10, 100, 1000];\n"
                "clamp :: (value: u32, limit: u32) -> u32 { if (value > limit) { return limit; } return value; }\n"
                "twice :: (value: u32, limit: u32) -> u32 { return clamp(value * 2, limit); }\n"
                "STEPS: [2]*(u32, u32) -> u32 = [&clamp, &twice];\n"
                "#export add_reading :: (value: u32, level: u32) -> u32 { atomic_add(calls, 1); return clamp(value, LIMITS[level]); }\n"
                "#export call_count :: () -> u32 { return atomic_load(calls); }\n"
                "#export step :: (index: u32) -> *(u32, u32) -> u32 { return STEPS[index]; }\n")
            (root / "use.c").write_text(
                "#include <stdint.h>\nuint32_t add_reading(uint32_t, uint32_t);\nuint32_t call_count(void);\n"
                "typedef uint32_t (*step_t)(uint32_t, uint32_t);\nstep_t step(uint32_t);\n"
                "int main(void) {\n  if (add_reading(5, 0) != 5 || add_reading(500, 1) != 100) return 1;\n"
                "  if (call_count() != 2) return 2;\n  return step(1)(30, 50) == 50 && step(0)(30, 50) == 30 ? 0 : 3;\n}\n")
            for options in ([], ["-O2"], ["-g"], [f"--cache-dir={root / 'cache'}"]):
                with self.subTest(options=options):
                    obj = root / "lib.o"
                    self.invoke("object", *options, root / "lib.alloy", obj)
                    self.assertEqual(obj.read_bytes()[16:18], b"\x01\x00")  # ET_REL
                    library = root / "libreading.so"
                    subprocess.run(["clang", "-shared", obj, "-o", library], check=True, timeout=30)
                    program = root / "use"
                    subprocess.run(["clang", root / "use.c", library, "-Wl,-rpath," + tmp, "-o", program],
                                   check=True, timeout=30)
                    self.assertEqual(subprocess.run([program], timeout=5).returncode, 0)
            # Also a program of its own, whose main C calls.
            (root / "main.alloy").write_text("main :: () -> i32 { return 3; }\n")
            self.invoke("object", root / "main.alloy", root / "main.o")
            subprocess.run(["clang", root / "main.o", "-o", root / "main"], check=True, timeout=30)
            self.assertEqual(subprocess.run([root / "main"], timeout=5).returncode, 3)

    def test_imports(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            main = root / "main.alloy"
            lib = root / "module.alloy"
            main.write_text('#import "module.alloy"; #import "./module.alloy";')
            lib.write_text('#test once :: () { #assert(true); }')
            self.assertEqual(self.invoke("test", main).count("PASS once"), 1)
            lib.write_text('#import "main.alloy";')
            self.assertIn("cyclic import", self.invoke("check", main, status=1))
            lib.write_text("bad :: () { missing; }")
            self.assertIn("module.alloy:1:", self.invoke("check", main, status=1))
            main.write_text('#c_import "api.h"; f :: () { bump(1); }')
            header = root / "api.h"
            header.write_text("int bump(int);")
            self.assertIn("requires #unsafe", self.invoke("check", main, status=1))
            header.write_text("int bump(int, ...);")
            self.assertIn("unsupported C prototype", self.invoke("check", main, status=1))
            header.write_text("void bump(int *p);")
            main.write_text('#c_import "api.h"; f :: () { x:=1; #unsafe bump(&x); }')
            self.assertIn("expected *mut", self.invoke("check", main, status=1))
            # Headers that come with Clang, for every target.
            header.write_text("#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n"
                              "bool known(uint8_t id, size_t size);")
            main.write_text('#c_import "api.h"; f :: () -> bool { return #unsafe known(1, 2); }')
            for target in ([], ["--target=thumbv8m.main-none-eabi"], ["--target=riscv32-unknown-elf"]):
                subprocess.run([compiler, "check", *target, main], check=True, timeout=10)
            # Pointers to functions, as C declares callbacks.
            header.write_text("#include <stdint.h>\ntypedef void (*task_t)(void *);\n"
                              "int start(task_t run, int32_t (*const *table)(const int32_t *));\n")
            main.write_text('#c_import "api.h";\nrun :: (_a: *mut void) {}\nget :: (p: *i32) -> i32 { return #unsafe *p; }\n'
                            'TABLE: [1]*(*i32) -> i32 = [&get];\n'
                            'f :: () -> i32 { return #unsafe start(&run, &TABLE[0]); }')
            ir = self.invoke("ir", main)
            self.assertIn("[1 x ptr] [ptr @get]", ir)
            self.assertIn("@start(ptr @run, ptr @alloy.data.TABLE)", ir)
            main.write_text('#c_import "api.h";\nrun :: (_a: *void) {}\nf :: () { _ := #unsafe start(&run, null); }')
            self.assertIn("expected *(*mut void), found *(*void)", self.invoke("check", main, status=1))
            header.write_text("void log(int (*print)(const char *, ...));")
            self.assertIn("unsupported C parameter for log", self.invoke("check", main, status=1))

    def test_standard_library(self):
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.alloy"
            main.write_text('#import "@std/vector.alloy";\n#insert vector_new(u32, 2) as new_pair;\n'
                            '#test pushes :: () { mut v := new_pair(); _ := vector_push(&mut v, 1); '
                            '#assert(vector_len(&v) == 1); }\n')
            self.assertIn("1 passed", self.invoke("test", main))
            for path, message in (("../build.alloy", "leaves the standard library"),
                                  ("missing.alloy", "cannot read import @std/missing.alloy")):
                main.write_text(f'#import "@std/{path}";\n')
                self.assertIn(message, self.invoke("check", main, status=1))
            # An installed compiler reads the library installed beside it.
            installed = Path(tmp) / "prefix"
            (installed / "bin").mkdir(parents=True)
            (installed / "share/alloy/std").mkdir(parents=True)
            copy = installed / "bin/alloyc"
            copy.write_bytes(Path(compiler).read_bytes())
            copy.chmod(0o755)
            (installed / "share/alloy/std/only.alloy").write_text("ONLY :: 1;\n")
            main.write_text('#import "@std/only.alloy";\n#assert(ONLY == 1);\n')
            subprocess.run([copy, "check", main], check=True, timeout=15)
            self.assertIn("cannot read import", self.invoke("check", main, status=1))

    def test_opaque(self):
        library = """
#opaque Token :: struct { id: u32; }
#opaque #reflect Both :: struct { id: u32; }
Plain :: struct { id: u32; }
make :: () -> Token { return Token.{7}; }
both :: () -> Both { return Both.{8}; }
read :: (t: &Token) -> u32 { return t.id; }
set :: (t: &mut Token, v: u32) { t.id = v; }
take :: (t: Token) -> u32 { return t.id; }
#generic(T: type) peek :: (t: &T) -> u32 { return t.id; }
#generic(T: type) zero :: () -> T { return T.{0}; }
#generic(T: type) #opaque Cell :: struct { item: T; }
#insert Cell(u32) as Word;
word :: () -> Word { return Word.{3}; }
#run { #insert "extra :: () -> Token { return Token.{9}; }"; }
#meta build :: () { return syntax("g :: () -> Token { return Token.{1}; }"); }
#test inside :: () { t := Token.{4}; #assert(t.id == 4); }
"""
        error = "is opaque outside its module"
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.alloy"
            (Path(tmp) / "lib.alloy").write_text(library)
            def run(source, mode="check", status=0):
                main.write_text('#import "lib.alloy";\n' + source)
                return self.invoke(mode, main, status=status)
            out = run("""
#insert peek(Token) as peek_token;
#insert zero(Token) as zero_token;
Holder :: struct { token: Token; n: u32; }
#reflect Open :: struct { id: u32; }
#assert(size_of(Token) == 4);
#test outside :: () {
    mut t := make();
    set(&mut t, 5);
    #assert(read(&t) == 5 && peek_token(&t) == 5);
    h := Holder.{t, 2};
    #assert(h.n == 2 && read(&h.token) == 5);
    t = extra();
    #assert(take(t) == 9 && take(zero_token()) == 0);
    p := Plain.{1};
    #assert(p.id == 1);
    many := [make(), make()];
    #assert(read(&many[1]) == 7);
}""", "test")
            self.assertIn("2 passed, 0 failed", out)
            for source in [
                "f :: () { t := Token.{1}; }",
                "f :: () { #unsafe { t := Token.{1}; } }",
                "f :: (t: Token) -> u32 { return t.id; }",
                "f :: (t: &Token) -> u32 { return t.id; }",
                "f :: (t: *Token) -> u32 { return #unsafe (*t).id; }",
                "f :: (t: &mut Token) { t.id = 1; }",
                "f :: (t: Token) { p := &t.id; }",
                "f :: (t: []Token) -> u32 { return t[0].id; }",
                "f :: (t: #soa [2]Token) -> u32 { return t[0].id; }",
                "H :: struct { t: Token; } f :: (h: H) -> u32 { return h.t.id; }",
                "H :: struct { t: Token; } f :: () { h := H.{Token.{1}}; }",
                "f :: () -> Option(Token) { return .Some(Token.{1}); }",
                "f :: (t: Token) -> u32 { return t.missing; }",
                "f :: (b: Both) -> u32 { return b.id; }",
                "f :: (b: &Both) { mut n: u32 = 0; #for x in type_info(Both).fields { n += b.[x]; } }",
                "#generic(T: type) mine :: () -> T { return T.{0}; } #insert mine(Token) as forge;",
                "#insert Cell(u16) as Half; f :: () { h := Half.{1}; }",
                "f :: (w: Word) -> u32 { return w.item; }",
                '#run { #insert "f :: () { t := Token.{1}; }"; }',
                "#run { #insert build(); }",
                "#test f :: () { t := Token.{1}; }",
            ]:
                with self.subTest(source=source):
                    self.assertIn(error, run(source, status=1))
            # Importing in the other direction gives the library no access.
            (Path(tmp) / "low.alloy").write_text("#opaque Low :: struct { id: u32; } low :: () -> Low { return Low.{1}; }")
            (Path(tmp) / "lib.alloy").write_text('#import "low.alloy"; bad :: () { x := Low.{1}; }')
            self.assertIn(error, run("", status=1))
            (Path(tmp) / "lib.alloy").write_text("")
            for source, message in [
                ("#opaque f :: () {}", "#opaque requires a struct"),
                ("#opaque E :: enum { a }", "#opaque requires a struct"),
                ("#opaque #opaque S :: struct { a: u32; }", "duplicate #opaque"),
                ("#reflect x := 1;", "#reflect requires a struct"),
            ]:
                with self.subTest(source=source):
                    self.assertIn(message, run(source, status=1))

    def test_opaque_example(self):
        main = example.parent / "opaque/main.alloy"
        self.assertIn("PASS receive", self.invoke("test", main))


if __name__ == "__main__":
    unittest.main()
