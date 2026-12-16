"""Structs, unions and collections computed by #run and stored statically."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
targets = ("thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi")
RING = f'#import "{repo.as_posix()}/std/ring.alloy";\n'
OWNER = "O :: struct { n: u32; } gone :: (_o: &mut O) {} #impl Drop for O { drop = gone; }\n"
no_owner = "a value with a destructor cannot be created at compile time"
rejected = {
    "call without #run": (RING + "#insert ring_new(u8, 4) as q; #protected r: Ring(u8, 4) = q();",
                          "module storage requires constant or #run initializers"),
    "call inside a struct": ("S :: struct { a: u32; } f :: () -> u32 { return 1; } #protected s: S = S.{f()};",
                             "module storage requires constant or #run initializers"),
    "operator overflow": ("#protected n: u8 = 200 + 100;", "compile-time integer overflow"),
    "variable overflow": ("mut n: u8 = 200 + 100;", "compile-time integer overflow"),
    "call in a variable": ("f :: () -> u32 { return 1; } mut n: u32 = f();", "module storage requires constant or #run initializers"),
    "call in an array": ("f :: () -> u32 { return 1; } N: [2]u32 = [1, f()];", "module storage requires constant or #run initializers"),
    "binding in a constant": ("A := 1; B :: A;", "expected constant initializer"),
    "later binding": ("B := A; A := 1;", "unknown name 'A'"),
    "other variable": ("mut a := 1; B: i32 = #unsafe a;", "module storage requires constant or #run initializers"),
    "variable during #run": ("mut n: u32 = 2; f :: () -> u32 { return #unsafe n; } X :: #run f();", "unsupported or unsafe #run expression"),
    "variable in an unsafe function": ("mut n: u32 = 2; #unsafe f :: () -> u32 { return #unsafe n; } X :: #run #unsafe f();",
                                       "unsupported or unsafe #run expression"),
    "unsafe function without a mark": ("#unsafe f :: () -> u32 { return 2; } X :: #run f();", "call requires #unsafe"),
    "unsafe C function": ('#foreign "C" { f :: () -> u32; } X :: #run #unsafe f();', "unsupported or unsafe #run expression"),
    "safe write": ("mut n: u32 = 0; f :: () { n = 1; }", "mutable global access requires #unsafe"),
    "write to a binding": ("N: u32 = 0; f :: () { N = 1; }", "immutable"),
    "owner in a variant": (OWNER + "#protected o: Option(O) = .Some(O.{1});", no_owner),
    "owner in an array": (OWNER + "#protected o: [1]O = [O.{1}];", no_owner),
    "owner from #run": (OWNER + "f :: () -> Option(O) { return .Some(O.{1}); } #protected o: Option(O) = #run f();",
                        no_owner),
    "owner for a moment": (OWNER + "f :: () -> u32 { _ := O.{1}; return 1; } X :: #run f();", no_owner),
    "owning constant": (OWNER + "f :: () -> Option(O) { return .None; } X :: #run f();",
                        "module storage cannot own values requiring Drop"),
    "owning global": (OWNER + "mut x: Option(O) = .None;", "module storage cannot own values requiring Drop"),
    "moved out": (RING + "#insert ring_new(u8, 4) as q; #protected r: Ring(u8, 4) = #run q();\n"
                  "f :: () { critical { x := r; } }", "cannot move out of protected state"),
    "opaque": (RING + "#protected r: Ring(u8, 1) = #run Ring(u8, 1).{[.None; 1], 0, 0};", "opaque outside its module"),
    "reference in a struct": ('S :: struct { t: []u8; } f :: () -> u32 { _ := S.{"x"}; return 1; } X :: #run f();',
                              "#run supports numbers, booleans, enums and null"),
    "nested bounds": ("S :: struct { a: [2]u8; } f :: (i: u32) -> u8 { s := [S.{[1, 2]}]; return s[0].a[i]; } X :: #run f(2);",
                      "compile-time array index out of bounds"),
    "nested bounds in a write": ("S :: struct { a: [2]u8; } f :: (i: u32) -> S { mut s := S.{[1, 2]}; s.a[i] = 1; return s; } X :: #run f(2);",
                                 "compile-time array index out of bounds"),
    "overflow in a field": ("S :: struct { a: u8; } f :: () -> S { mut s := S.{255}; s.a += 1; return s; } X :: #run f();",
                            "compile-time integer overflow"),
    "evaluation limit": ("S :: struct { a: [50000]u8; } f :: () -> S { a := S.{[0; 50000]}; b := S.{[0; 50000]}; return a; } X :: #run f();",
                         "#run evaluation limit exceeded"),
    "copies count": ("S :: struct { a: [9000]u8; } f :: () -> u32 { s := S.{[0; 9000]}; for (_ in 0..20) { t := g(); } return 1; }\n"
                     "g :: () -> S { return S.{[0; 9000]}; } X :: #run f();", "#run evaluation limit exceeded"),
}


class Statics(unittest.TestCase):
    def run_tool(self, *args, text=None, code=0):
        result = subprocess.run([compiler, *args], input=text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result.stdout if code == 0 else result.stderr

    def test_values(self):
        for path in (repo / "tests/statics.alloy", repo / "examples/shared_queue.alloy"):
            self.assertIn("2 passed, 0 failed", self.run_tool("test", path))

    def test_variables(self):
        """Scalars have one place in RAM, and constants none."""
        source = ("mut count: u32 = 7; mut ready := false; LIMIT: u32 = 2 + 3;\n"
                  "#export next :: () -> u32 { #unsafe { ready = true; count += LIMIT; return count; } }\n"
                  "#export armed :: () -> bool { return #unsafe ready; }\n")
        with tempfile.TemporaryDirectory() as tmp:
            for target in targets:
                out = Path(tmp) / "v.o"
                self.run_tool("object", "--target=" + target, "-", out, text=source)
                names = subprocess.check_output(["llvm-nm", out], text=True)
                self.assertRegex(names, r" d \S*count")
                self.assertRegex(names, r" b \S*ready")
                self.assertNotIn("LIMIT", names)
            driver = Path(tmp) / "main.c"
            driver.write_text("#include <stdbool.h>\nunsigned next(void); bool armed(void);\n"
                              "int main(void) { return armed() || next() != 12 || next() != 17 || !armed(); }\n")
            for level in ("-O0", "-O2"):
                self.run_tool("object", level, "-", out, text=source)
                exe = Path(tmp) / "v.exe"
                subprocess.run(["clang", driver, out, "-o", exe], check=True, timeout=30)
                subprocess.run([exe], check=True, timeout=10)

    def test_rejected(self):
        for name, (source, error) in rejected.items():
            with self.subTest(name):
                errors = self.run_tool("check", "-", text=source, code=1)
                self.assertIn(error, errors)
                self.assertEqual(errors.count("error: "), 1, errors)

    def test_layout(self):
        """Constants have the bytes that running the same code produces."""
        types = ["u8", "bool", "i16", "u32", "f32", "u64", "f64"]
        values = ["200", "true", "-2", "0x12345678", "-1.5f", "0x1122334455667788", "0.1"]
        for target in ((), ("--target=" + targets[0],)):
            fields = " ".join(f"f{i}: {t};" for i, t in enumerate(types))
            source = f"""
Inner :: struct {{ {fields} }}
Sum :: union {{ Empty, One(Inner), Two([3]Inner), Byte(u8), Deep(Option(Inner)) }}
make :: () -> Inner {{ return Inner.{{{", ".join(values)}}}; }}
ALL :: #run all();
all :: () -> [5]Sum {{ return [.Empty, .One(make()), .Two([make(), make(), make()]), .Byte(7), .Deep(.Some(make()))]; }}
good :: (i: &Inner) -> bool {{ return {" && ".join(f"i.f{n} == {v}" for n, v in enumerate(values))}; }}
score :: (s: &Sum) -> u32 {{
    match (s) {{
        .Empty => {{ return 1; }},
        .One(i) => {{ if (good(i)) {{ return 2; }} }},
        .Two(a) => {{ if (good(&a[0]) && good(&a[2])) {{ return 4; }} }},
        .Byte(b) => {{ if (*b == 7) {{ return 8; }} }},
        .Deep(o) => {{ match (o) {{ .Some(i) => {{ if (good(i)) {{ return 16; }} }}, .None => {{}}, }} }},
    }}
    return 0;
}}
#test same :: () {{
    mut total: u32 = 0;
    for (s in &ALL) {{ total += score(s); }}
    #assert(total == 31);
}}
"""
            if not target:
                self.assertIn("1 passed, 0 failed", self.run_tool("test", "-", text=source))
            else:
                self.run_tool("ir", *target, "-", text=source)

    def test_sections(self):
        """An empty queue is zeroed memory and needs no code to set up."""
        source = RING + """
#insert ring_new(u8, 200) as bytes;
#protected queue: Ring(u8, 200) = #run bytes();
#protected preset: [2]Option(u32) = [.None, .Some(9)];
#export put :: (byte: u8) { critical { ring_enqueue(&mut queue, byte); } }
#export peek :: () -> u32 { critical { match (&preset[1]) { .Some(n) => { return *n; }, .None => { return 0; }, } } }
"""
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "a.o"
            for target in targets:
                for level in ("-O0", "-O2", "-Oz"):
                    self.run_tool("object", level, "--target=" + target, "-", obj, text=source)
                    symbols = subprocess.check_output(["llvm-nm", "-S", obj], text=True)
                    self.assertRegex(symbols, r"00000198 b alloy\.protected\.queue")
                    self.assertNotIn(" U ", symbols)
                    if level == "-O0":
                        self.assertRegex(symbols, r"00000010 d alloy\.protected\.preset")

    def test_docs(self):
        """The claims about size in docs/collections.md."""
        self.run_tool("check", "--target=" + targets[0], "-",
                      text=RING + "#assert(size_of(Ring(u8, 64)) == 136);")


if __name__ == "__main__":
    unittest.main()
