"""Static field projections and opt-in target metadata."""
from pathlib import Path
import subprocess
import sys
import unittest

compiler = sys.argv.pop(1)
example = Path(__file__).resolve().parents[1] / "examples/type_info.alloy"


class Reflection(unittest.TestCase):
    def compile(self, source, mode="check", error=None, target=None):
        args = [compiler, mode]
        if target:
            args.append("--target=" + target)
        result = subprocess.run([*args, "-"], input=source, text=True,
                                capture_output=True, timeout=10)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def test_descriptors(self):
        source = """
State :: enum u16 { Off = 7, On }
Point :: struct { x: u32; y: u32; }
Box :: struct {
    #units("bytes") #range(1, 12) tag: u8;
    addr: *mut u32;
    data: #soa [2]Point;
}
#meta width :: (t) { return t.size; }
#run {
    t := type_info(Box);
    #assert(t.kind == "struct");
    #assert(t.alignment * 8 == pointer_bits());
    #assert(width(t) == 16 + 2 * type_info(usize).size);
    tag := t.fields[0];
    #assert(tag.line > 0 && tag.column > 0);
    #assert(tag.attributes[1].name == "range");
    #assert(tag.attributes[1].args[1] == "12");
    p := t.fields[1];
    #assert(p.offset * 8 == pointer_bits());
    #assert(p.type.mutable && p.type.kind == "pointer");
    #assert(p.type.element == type_info("u32"));
    a := t.fields[2].type;
    #assert(a.length == 2 && a.layout == "soa");
    #assert(a.element.fields[1].offset == 4);
    #assert(type_info(State).variants[1].value == 8);
    #assert(type_info(int) == type_info(i32));
}
"""
        for t in [None, "thumbv8m.main-none-eabi", "riscv32-unknown-elf"]:
            self.compile(source, target=t)

    def test_expansion(self):
        subprocess.run([compiler, "test", example], check=True, timeout=12)
        output = subprocess.check_output([compiler, "expand", example], text=True)
        self.assertNotIn("field-loop", output)
        self.assertNotIn("project-field", output)
        self.assertIn("(member voltage", output)
        ir = subprocess.check_output([compiler, "ir", "--target=thumbv8m.main-none-eabi",
                                      example], text=True)
        self.assertIn("@alloy.reflect.Sample = internal constant", ir)
        self.assertNotIn("alloy.reflect", self.compile("""
#reflect P :: struct { x:int; y:int; }
clear :: (p:&mut P) { #for f in type_info(P).fields { p.[f] = 0; } }
""", "ir"))

    def test_errors(self):
        start = "P :: struct { x:int; } Q :: struct { x:int; } "
        for body, error in [
            ("f :: () { field_name(P, 0); }", "#reflect"),
            ("f :: (p:P) { p.[key]; }", "active #for"),
            ("f :: (p:P) { #for k in type_info(P).fields { p.[k]=1; } }", "immutable"),
            ("f :: (p:Q) { #for k in type_info(P).fields { p.[k]; } }", "different struct"),
            ("f :: (mut p:P) { r:=&p.x; #for k in type_info(P).fields {p.[k]=1;} *r; }",
             "active borrow"),
            ("#run { x:=type_info(Missing); }", "declared type"),
            ("#run { x:=type_info(u8).fields; }", "unavailable"),
            ("f :: () { #for k in type_info(u32).fields {} }", "named struct"),
        ]:
            self.compile(start + body, error=error)
        self.compile("#reflect " + start + "#test bad :: () { field_offset(P, 1); }",
                     "test", error="field index out of bounds")


if __name__ == "__main__":
    unittest.main()
