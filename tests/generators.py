"""Compile-time generators, generated safety checks and cross-target output."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
examples = Path(__file__).resolve().parents[1] / "examples/metaprogramming"
m33 = "thumbv8m.main-none-eabi"


class Generators(unittest.TestCase):
    def invoke(self, src, mode="check", error=None, target=None):
        args = [compiler, mode]
        if target:
            args.append("--target=" + target)
        args.append(src if isinstance(src, Path) else "-")
        result = subprocess.run(args, input=None if isinstance(src, Path) else src,
                                capture_output=True, text=True, timeout=12)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result

    def test_examples(self):
        device = examples / "device.alloy"
        layout = examples / "layout.alloy"
        self.assertIn("PASS generated_registers", self.invoke(device, "test").stdout)
        self.assertIn("PASS generated_layout", self.invoke(layout, "test").stdout)
        tree = self.invoke(device, "expand").stdout
        self.assertIn("(register TIMER0_COUNT (access ro)", tree)
        self.assertNotIn("generator", tree)
        self.assertNotIn("generate_register", tree)
        ir = self.invoke(device, "ir", target=m33).stdout
        self.assertIn("load volatile i16, ptr inttoptr (i32 1073745924", ir)
        self.assertIn("store volatile i32 1, ptr inttoptr (i32 1073745920", ir)
        self.assertNotIn("xml", ir)
        with tempfile.TemporaryDirectory() as tmp:
            for src in [layout, device]:
                for target in [m33, "thumbv7em-none-eabi", "riscv32-unknown-elf"]:
                    obj = Path(tmp) / "generated.o"
                    subprocess.run([compiler, "object", "--target=" + target, src, obj],
                                   check=True, timeout=15)
                    self.assertEqual(subprocess.check_output(["llvm-nm", "-u", obj]), b"")

    def test_reflection(self):
        self.invoke("""
#run {
    #assert(fields(Header)[0].type == "u8");
    #assert(fields("Header")[1].type == "[3]u16");
    #assert(decl("read").type == "u16");
    #assert(params(read)[0].name == "h");
    #assert(variants(Mode)[1].name == "On");
    #assert(variants(Event)[0].type == "u32");
    mut names := "";
    for d in declarations() {
        if (d.kind == "struct") { names += d.name; }
    }
    #assert(names == "Header");
    #assert(contains(Header.source, "tag"));
}
Header :: struct { tag: u8; bytes: [3]u16; }
Mode :: enum { Off, On }
Event :: union { Value(u32), Empty }
read :: (h: &Header) -> u16 { return h.bytes[0]; }
""")

    def test_helpers(self):
        source = """
#generic(T:type) twice :: (x:T) -> T { return x + x; }
#run {
    for width in split("8, 16, 32", ",") {
        #insert specialize(trim(width));
    }
    #insert "#test generated :: () { #assert(twice16(21) == 42); }";
}
#meta specialize :: (width) {
    return syntax("#insert twice(u" + width + ") as twice" + width + ";");
}
"""
        self.assertIn("PASS generated", self.invoke(source, "test").stdout)
        self.assertIn("define i32 @twice32", self.invoke(source, "ir").stdout)

    def test_quote(self):
        self.invoke(r'''
#run {
    value := "a\"\n\\\0";
    #insert "DATA :: " + quote(value) + ";";
}
#test quoted :: () { #assert(DATA.len == 5 && DATA[1] == 34 && DATA[3] == 92 && DATA[4] == 0); }
''', "test")

    def test_values(self):
        result = self.invoke(r'''
#run {
    mut bytes := alloc(3);
    saved := bytes;
    mut i := 0;
    while (i < bytes.len) { bytes[i] = i + 5; i += 1; }
    #assert(saved[0] == 0 && bytes[0] == 5);
    mut total := 0;
    for b in bytes[1..] { total += b; }
    #assert(total == 13 && bytes[..1].len == 1);
    #assert(lower(replace("A-B", "-", "_")) == "a_b");
    #assert(parse_int("0xff") == 255 && (true || 1/0 == 0));
    #assert("a\0b".len == 3);
    #warning("table length " + str(bytes.len));
}
''')
        self.assertIn("warning: table length 3", result.stderr)

    def test_target(self):
        source = '#run { if (target() != "host") { #insert "B :: " + str(pointer_bits()) + ";"; } }'
        self.assertNotIn("constant B", self.invoke(source, "expand").stdout)
        self.assertIn("(constant B (literal 32))",
                      self.invoke(source, "expand", target=m33).stdout)

    def test_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            sub = root / "lib"
            sub.mkdir()
            entry = root / "main.alloy"
            mod = sub / "meta.alloy"
            entry.write_text('#import "lib/meta.alloy"; #import "lib/meta.alloy"; #assert(V == 255);')
            mod.write_text('#run { data := read_file("input"); #insert "V :: " + str(data[1]) + ";"; }')
            data = sub / "input"
            data.write_bytes(bytes([0, 255]))
            self.invoke(entry)
            data.write_bytes(bytes(1048577))
            self.invoke(entry, error="exceeds 1 MiB")
            data.unlink()
            data.symlink_to(entry)
            self.invoke(entry, error="inside the source directory")
            for path in ["../main.alloy", str(entry), "missing"]:
                mod.write_text('#run { x := read_file("' + path + '"); }')
                self.invoke(entry, error="file")

    def test_generated_errors(self):
        for body, error in [
            ('#insert "f :: () { x:=0; x=2; }";', "immutable"),
            ('#insert "f :: () { mut x:=0; p:=&x; x=2; *p; }";', "active borrow"),
            ('#insert "f :: (p:*u32) { *p; }";', "requires #unsafe"),
            ('#insert "a :: 1; a :: 2;";', "duplicate declaration"),
            ('#insert "a :: ;";', "expected expression"),
            ('#insert "#run {}";', "nested generators"),
            (r'#insert "#import \"bad.alloy\";";', "generated imports")]:
            with self.subTest(body=body):
                result = self.invoke("#run { " + body + " }", error=error)
                self.assertIn("<generated 1>", result.stderr)
                self.assertIn("<stdin>:1", result.stderr)

    def test_failures(self):
        for body, error in [
            ('#error("no device");', "no device"),
            ('#assert(false,"missing pin");', "missing pin"),
            ('x := identifier("bad-name");', "invalid generated identifier"),
            ('x := identifier("while");', "invalid generated identifier"),
            ('x := alloc(1048577);', "buffer exceeds"),
            ('for i in 0..20 { x := alloc(1048576); }', "allocation limit"),
            ('x := syntax("v :: 1;"); for i in 0..3 { #insert x; }', "duplicate declaration"),
            ('x := alloc(2); x[0] = 9;', "mutable generator"),
            ('mut x := alloc(2); x[0] = 256;', "byte out of range"),
            ('mut x := alloc(2); x[2] = 1;', "out of bounds"),
            ('x := 0 - 1;', "overflow"),
            ('x := 1/0;', "division by zero"),
            ('x := 2 << 64;', "shift out of range"),
            ('#assert((1 >>> 1) == 0x8000000000000000); #assert((3 <<< 65) == 6); #error("rotated");', "rotated"),
            ('x := xml("<wrong>");', "invalid generator XML"),
            ('x := xml("<!DOCTYPE root><root/>");', "without a DTD"),
            ('x := xml_text(xml("<a/>"), "b");', "exactly one XML child"),
            ('while (true) {}', "evaluation limit"),
            ('x := split("abc", "");', "nonempty separator"),
            ('x := read_file();', "argument count"),
            ('x := unknown(1);', "unknown generator builtin"),
            ('#insert 1;', "expected string")]:
            with self.subTest(body=body):
                self.invoke("#run { " + body + " }", error=error)
        for helper, msg in [
            ("f :: () { return f(); }", "call depth exceeded"),
            ("alloc :: () { return 1; }", "cannot shadow"),
            ("f :: (x,x) { return x; }", "duplicate #meta parameter"),
            ("f :: () { return secret; }", "unknown generator name"),
            ("f :: () {}", "did not return"),
            ("f :: (x) { return x; }", "argument count")]:
            self.invoke("#meta " + helper + " #run { secret := 2; x := f(); }", error=msg)


if __name__ == "__main__":
    unittest.main()
