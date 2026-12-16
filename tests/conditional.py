"""#if in functions: which branch a build keeps, and what the rest of the compiler sees of it."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
targets = (None, "thumbv6m-none-eabi", "thumbv8m.main-none-eabi")

HEADER = """
#include <stdint.h>
#ifdef FAST
#define LEVEL 2
typedef struct { int32_t sum; int32_t offset; } motor_t;
#else
typedef struct { int32_t sum; } motor_t;
#endif
"""
HELPER = """#c_import "motor.h";
#meta has_field :: (type, name) {
    for f in fields(type) { if (f.name == name) { return true; } }
    return false;
}
"""


class Conditional(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.write("motor.h", HEADER)

    def write(self, name, text):
        (self.root / name).write_text(text)
        return self.root / name

    def invoke(self, *args, status=0):
        result = subprocess.run([compiler, *map(str, args)], text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, status, result)
        return result.stderr if status else result.stdout

    def lint(self, source, *options):
        path = self.write("lint.alloy", source)
        result = subprocess.run([compiler, "lint", *options, str(path)], text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result)
        return re.findall(r":(\d+):\d+: warning: .*\[(.*)\]", result.stderr)

    def same(self, source, expected, *options):
        """Both give the same code."""
        a, b = self.write("main.alloy", source), self.write("plain/main.alloy", expected)
        for target in targets:
            chosen = [f"--target={target}"] if target else []
            irs = [re.sub(r"(?m)^(; ModuleID|source_filename).*\n", "", self.invoke("ir", *chosen, *options, p)) for p in (a, b)]
            self.assertEqual(*irs)
            self.invoke("object", *chosen, *options, a, self.root / "out.o")

    def test_branches(self):
        """The branches are as if only the kept statements were written, with names that stay known."""
        (self.root / "plain").mkdir()
        self.write("plain/motor.h", HEADER)
        source = HELPER + """
#export update :: (p: &mut motor_t, x: i32) -> i32 {
    #if (has_field(motor_t, "offset")) { y := x - p.offset; } else { y := x; }
    #if (c_defined("LEVEL") && c_macro("LEVEL") == 2) { p.sum += y; }
    return y;
}
"""
        begin, end = "#export update :: (p: &mut motor_t, x: i32) -> i32 {\n", "return y; }\n"
        self.same(source, '#c_import "motor.h";\n' + begin + "y := x;" + end)
        self.same(source, '#c_import "motor.h";\n' + begin + "y := x - p.offset; p.sum += y;" + end, "-DFAST")
        # Chains, blocks inside blocks, and conditions that a dropped branch hides.
        source = """#c_import "motor.h";
#export f :: (n: i32) -> i32 {
    mut sum := 0;
    for (i in 0..n) {
        #if (!c_defined("FAST")) {
            #if (c_defined("SLOW")) { sum += nowhere; } else #if (pointer_bits() >= 32) { if (i == 3) { break; } } else { gone(); }
        } else #if (c_macro("LEVEL") == 2) {
            if (i == 4) { continue; }
        }
        sum += i;
    }
    #if (c_defined("FAST")) { return sum; } else { return -sum; }
}
"""
        plain = '#c_import "motor.h";\n#export f :: (n: i32) -> i32 {{ mut sum := 0; for (i in 0..n) {{ {} sum += i; }} return {}; }}\n'
        self.same(source, plain.format("if (i == 3) { break; }", "-sum"))
        self.same(source, plain.format("if (i == 4) { continue; }", "sum"), "-DFAST")
        self.assertIn("unknown name 'nowhere'", self.invoke("check", "-DSLOW", self.root / "main.alloy", status=1))

    def test_places(self):
        """Unsafe and critical blocks, match arms, deferred calls, tests, generics and inserted code."""
        source = HELPER + """
#protected seen: i32 = 0;
bump :: () { critical { #if (c_defined("FAST")) { seen += 10; } else { seen += 1; } } }
#generic(T: type)
pick :: (a: T, b: T) -> T { #if (c_defined("FAST")) { return a; } else { return b; } }
#generic(T: type)
idle :: (a: T) -> T { #if (c_defined("FAST")) { return a; } else { return a.nothing(1, 2); } }
#run { #insert syntax("made :: () -> i32 { #if (c_defined(\\"FAST\\")) { return 100; } else { return 200; } }"); }
late :: () -> i32 { #if (c_defined("FAST")) { defer bump(); } return 1; }
main :: () -> i32 {
    mut n := 7;
    p := &mut n;
    #unsafe { #if (true) { *p += 1; } }
    match (n) { 8 => { #if (true) { n = pick(1, 2); } }, _ => {} }
    bump();
    n += late() - 1;
    return n + made() / 10 + widen(i32, state());
}
state :: () -> i16 { critical { return narrow(i16, seen); } }
#test both :: () { #if (c_defined("FAST")) { #assert(made() == 100); } else { #assert(made() == 200); } }
"""
        main = self.write("main.alloy", source)
        program = self.root / "program"
        # 2 + 200 / 10 + 1, and 1 + 100 / 10 + 10 + 10 as the deferred call runs at the end of the function.
        for options, expected in (([], 23), (["-DFAST"], 31)):
            self.invoke("build", *options, main, program)
            self.assertEqual(subprocess.run([program], timeout=30).returncode, expected)
            self.assertIn("PASS both", self.invoke("test", *options, main))
            for target in targets[1:]:
                self.invoke("object", f"--target={target}", *options, main, self.root / "out.o")

    def test_checks(self):
        """Moves, borrows and returns count for the kept branch only."""
        take = "Big :: struct { v: [4]i32; }\ntake :: (b: Big) {}\n"
        for body, error in (
                ("f :: (b: Big) { #if (false) { take(b); } take(b); }", None),
                ("f :: (b: Big) { #if (true) { take(b); } take(b); }", "use of moved value"),
                ("f :: () -> i32 { #if (true) { return 1; } }", None),
                ("f :: () -> i32 { #if (false) { return 1; } }", "not all paths return a value"),
                ("f :: () { #if (true) { x := 1; } x := 2; }", "duplicate declaration of 'x'"),
                ("f :: () { #if (false) { x := 1; } x := 2; }", None),
                ("f :: () -> i32 { #if (false) { x := 1; } return x; }", "unknown name 'x'"),
                ("f :: () { #if (true) { x: Nope = 1; } }", "unknown type 'Nope'"),
                ("f :: () { #if (false) { x: Nope = nope(1).a[2]; } }", None)):
            main = self.write("main.alloy", take + body + "\n")
            with self.subTest(body=body):
                if error:
                    message = self.invoke("check", main, status=1)
                    self.assertIn(error, message)
                    self.assertIn("main.alloy:3:", message)
                else:
                    self.invoke("check", main)

    def test_errors(self):
        unknown = ("' is not known in #if, which is decided before constants and variables have values. "
                   "Use a C macro or a #meta function")
        for source, error in (
                ("HAS :: false;\nf :: () { #if (HAS) {} }", ":2:16: error: 'HAS" + unknown),
                ('#run { #insert "HAS :: true;"; }\nf :: () { #if (HAS) {} }', ":2:16: error: 'HAS" + unknown),
                ("f :: (b: bool) { #if (!b) {} }", ":1:24: error: 'b" + unknown),
                ("#generic(N: usize)\nf :: () { #if (N == 4) {} }", ":2:16: error: 'N" + unknown),
                ('#run { #insert "S :: struct { x: u8; }"; }\nf :: () { #if (type_info(S).size == 1) {} }', "expected a declared type"),
                ('#run { #insert "S :: struct { x: u8; }"; }\nf :: () { #if (fields(S).len == 1) {} }',
                 ":2:23: error: 'S' is generated, and #if only knows declarations that are written in a file"),
                ("f :: () { #if (1) {} }", "expected a condition that is true or false"),
                ("f :: () { #if (nope()) {} }", "unknown generator builtin or #meta function 'nope'"),
                ('#c_import "motor.h";\nf :: () { #if (c_macro("LEVEL") == 2) {} }', "C macro LEVEL is not defined here"),
                ('f :: () { #if (c_defined("X")) {} }', "c_defined needs a #c_import in this module"),
                ("f :: (b: bool) { #if (true) {} else if (b) {} }", "after #if write 'else #if (...)' or 'else { if (...) ... }'"),
                ("#if (true) { f :: () {} }", "#if works inside functions. For declarations, use #run { if (...) { #insert ...; } }"),
                ("#run { #if (true) {} }", "a generator decides while compiling, so use if without #"),
                ("#meta m :: () { #if (true) {} return 1; }", "a generator decides while compiling, so use if without #"),
                ("f :: () { #if (false) { x := ; } }", "expected expression"),
                ("f :: () { #if (false) { break; } }", "break outside a loop"),
                ("f :: () { #if true { } }", "expected '('"),
                ('#meta loop :: () { while (true) {} return true; }\nf :: () { #if (loop()) {} }', "generator evaluation limit exceeded")):
            main = self.write("main.alloy", source + "\n")
            with self.subTest(source=source):
                self.assertIn(error, self.invoke("check", main, status=1))
        # Asking for the same macro again costs next to nothing.
        line = '    #if (c_defined("X%d")) { n += 1; } else #if (c_defined("FAST")) { n += 2; } else { n += 3; }\n'
        main = self.write("main.alloy", '#c_import "motor.h";\nf :: () -> i32 {\n    mut n := 0;\n' +
                          "".join(line % (i % 7) for i in range(6000)) + "    return n;\n}\n")
        self.invoke("check", main)
        # Deep nesting is an error, not a crash.
        main = self.write("main.alloy", "f :: () { " + "#if (true) { " * 300 + "}" * 300 + " }\n")
        self.assertIn("nesting limit exceeded", self.invoke("check", main, status=1))
        main = self.write("main.alloy", "f :: () { #if (true) {}" + " else #if (true) {}" * 300 + " }\n")
        self.assertIn("nesting limit exceeded", self.invoke("check", main, status=1))

    def test_modules(self):
        """A module imported by name decides with its own headers and keeps its own names."""
        module = self.write("part.alloy", '#c_import "motor.h";\nlimit :: 3;\n#generic(T: type)\n'
                            'top :: (x: T) -> i32 { #if (c_defined("FAST")) { y := limit; } else { y := limit + 1; } return y; }\n')
        main = self.write("main.alloy", "#import part;\nlimit :: 50;\ny :: 60;\nmain :: () -> i32 { return part.top(1) + limit; }\n")
        program = self.root / "program"
        for options, expected in (([], 54), (["-DFAST"], 53)):
            self.invoke("build", *options, main, program)
            self.assertEqual(subprocess.run([program], timeout=30).returncode, expected)
        # Here the name would mean one thing or the other, depending on the build.
        module.write_text('#c_import "motor.h";\nlimit :: 3;\n#generic(T: type)\n'
                          'top :: (x: T) -> i32 { #if (c_defined("FAST")) { limit := 9; } return limit; }\n')
        for options in ([], ["-DFAST"]):
            error = self.invoke("check", *options, main, status=1)
            self.assertIn("'limit' is a local here only if the build keeps the #if branch that declares it, "
                          "and the module has another 'limit'. Rename one of them", error)
            self.assertIn("part.alloy:4:", error)
        # Not if every branch declares it, or the use is in the branch.
        for body in ('#if (c_defined("FAST")) { limit := 9; } else #if (true) { limit := 8; } else { limit := 7; } return limit;',
                     '#if (c_defined("FAST")) { limit := 9; return limit; } else { return limit; }',
                     'limit := 1; if (true) { #if (c_defined("FAST")) { limit := 9; } return limit; } return limit;'):
            module.write_text('#c_import "motor.h";\nlimit :: 3;\n#generic(T: type)\ntop :: (x: T) -> i32 { ' + body + " }\n")
            self.invoke("check", main)
            self.invoke("check", "-DFAST", main)

    def test_tools(self):
        """lint does not judge one build by another, and fmt knows the statement."""
        source = """#c_import "motor.h";
f :: (b: bool) -> i32 {
    only := 1;
    mut changed := 2;
    unused := 3;
    #if (c_defined("FAST")) { changed += only; return changed; }
    #if (c_defined("FAST")) { return 5; } else #if (c_defined("SLOW")) { return 6; }
    if (b) { return 4; }
    return changed;
}
g :: () -> i32 {
    critical { #if (c_defined("FAST")) { return 1; } }
    return 2;
}
h :: () -> i32 {
    #if (c_defined("FAST")) {
        return 1;
        g();
    } else { return 2; }
    return 3;
    g();
}
"""
        self.assertEqual(self.lint(source), [("5", "unused-local"), ("21", "unreachable-code")])
        # The first one in a block is enough.
        self.assertEqual(self.lint(source, "-DFAST"), [("5", "unused-local"), ("18", "unreachable-code")])
        messy = 'f::(){#if(c_defined("A")){g();}else   #if  (true){h();}else{\nreturn;}}\n'
        path = self.write("messy.alloy", messy)
        self.invoke("fmt", path)
        once = path.read_text()
        self.assertIn('#if (c_defined("A")) {', once)
        self.assertIn("} else #if (true) {", once)
        self.invoke("fmt", "--check", path)

    def test_cache(self):
        """A changed macro decides again."""
        main = self.write("main.alloy", '#c_import "mode.h";\n#export f :: () -> i32 { #if (c_macro("MODE") == 1) { return 11; } else { return 22; } }\n')
        header = self.write("mode.h", "#define MODE 1\n")
        build = ["object", f"--cache-dir={self.root / 'cache'}", main, self.root / "f.o"]
        self.invoke(*build)
        first = (self.root / "f.o").read_bytes()
        self.invoke(*build)
        self.assertEqual((self.root / "f.o").read_bytes(), first)
        header.write_text("#define MODE 2\n")
        self.invoke(*build)
        self.assertNotEqual((self.root / "f.o").read_bytes(), first)


if __name__ == "__main__":
    unittest.main()
