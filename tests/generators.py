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
        self.assertIn("store volatile i32 769, ptr inttoptr (i32 1073745920", ir)
        self.assertNotIn("xml", ir)
        with tempfile.TemporaryDirectory() as tmp:
            for src in [layout, device]:
                for target in [m33, "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi", "riscv32-unknown-elf"]:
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
        self.assertIn("define internal i32 @twice32", self.invoke(source, "ir").stdout)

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
    // Integers go from the lowest i64 to the highest u64.
    #assert(3 - 5 == -2 && -2 + 5 == 3 && -3 * -4 == 12 && 3 * -4 == -12 && -(-7) == 7 && -0 == 0);
    #assert(-7 / 2 == -3 && -7 % 2 == -1 && 7 / -2 == -3 && 7 % -2 == 1);
    #assert(-1 < 0 && -2 < -1 && -1 <= 18446744073709551615 && 5 > -5 && -1 != 18446744073709551615);
    #assert(-9223372036854775807 - 1 + 18446744073709551615 == 9223372036854775807);
    #assert(str(-12) == "-12" && parse_int("-12") == -12 && parse_int("-0x10") == -16 && parse_int("-0") == 0);
    #assert(parse_int("-9223372036854775808") < 0);
    mut low := 2;
    for i in -3..2 { low += i; }
    #assert(low == -3);
    low = 4;
    #insert [constant_decl("LOW", "i32", -5), table_decl("AROUND", "i8", [-1, 0, 1]), constant_decl("PLAIN", "", 0 - 2)];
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
            for path in ["../main.alloy", entry.as_posix(), "missing"]:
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
            ('x := 0 - 9223372036854775807 - 2;', "overflow"),
            ('x := 18446744073709551615 + 1;', "overflow"),
            ('x := 18446744073709551615 * 18446744073709551615 * 1;', "overflow"),
            ('x := -(18446744073709551615);', "overflow"),
            ('x := parse_int("-9223372036854775809");', "overflow"),
            ('x := parse_int("--1");', "invalid or out-of-range generator integer"),
            ('x := parse_int("-");', "invalid or out-of-range generator integer"),
            ('x := "abc"[0 - 1];', "expected an integer that is not negative, found -1"),
            ('x := alloc(-1);', "expected an integer that is not negative, found -1"),
            ('x := 1 << -1;', "expected an integer that is not negative, found -1"),
            ('x := -8 >> 1;', "expected an integer that is not negative, found -8"),
            ('x := -8 | 1;', "expected an integer that is not negative, found -8"),
            ('mut x := alloc(1); x[0] = -1;', "expected an integer that is not negative, found -1"),
            ('x := -"a";', "expected integer"),
            ('x := -1 == "a";', "incompatible generator operands"),
            ('mut x := -1; x = "a";', "assignment type mismatch"),
            ('x := -1 / 0;', "division by zero"),
            ('#insert constant_decl("V", "u8", -1);', "expected signed number"),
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

    def test_structured_declarations(self):
        # Pair has padding that depends on the pointer width.
        source = r'''
#meta members :: (names) {
    mut out := [];
    for name in names { out += [[name, "u16"]]; }
    return out;
}
#run {
    mut out := [constant_decl("LIMIT", "u16", 300), constant_decl("TEXT", "", "a\"; x :: 1; //\n")];
    out += [table_decl("TABLE", "u32", [1, 2, 3]), table_decl("GRID", "[2]u8", [[1, 2], [3, 4]])];
    out += [enum_decl("Mode", "u8", [["Off", 0], ["On", 7]])];
    #assert(out.len == 5);
    out += [struct_decl("Pair", members(["a", "b"]) + [["next", "*Pair"], ["level", type_info(Level)]])];
    #insert out;
    #insert constant_decl("SIZE", "usize", pointer_bits() / 8 * 3);
    #insert register_decl("CTRL", "rw", 0x40001000, "u16");
}
Level :: enum u8 { Low, High }
#assert(LIMIT == 300);
#assert(offset_of(Pair, b) == 2);
#assert(size_of(Pair) == SIZE);
#test generated :: () {
    #assert(TEXT.len == 15 && TEXT[1] == 34 && TABLE[2] == 3);
    #assert(GRID[1][0] == 3 && Mode.On != Mode.Off);
    #unsafe { reg_store(CTRL, 9); #assert(reg_load(CTRL) == 9); }
}
'''
        self.assertIn("PASS generated", self.invoke(source, "test").stdout)
        for target in [None, m33, "riscv32-unknown-elf"]:
            self.invoke(source, target=target)
            first = self.invoke(source, "expand", target=target).stdout
            self.assertEqual(first, self.invoke(source, "expand", target=target).stdout)
            self.assertIn("(register CTRL (access rw) (literal 0x40001000) (type u16))", first)
            self.assertNotIn("meta", first)
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "generated.o"
            subprocess.run([compiler, "object", "--target=" + m33, "-", obj], input=source,
                           text=True, check=True, timeout=15)
            self.assertEqual(subprocess.check_output(["llvm-nm", "-u", obj]), b"")
            for word in [b"members", b"_decl", b"pointer_bits"]:
                self.assertNotIn(word, obj.read_bytes())

    def test_structured_errors(self):
        for body, error in [
            ('constant_decl("a b", "u8", 1)', "identifier 'a b'"),
            ('constant_decl("x: u8 : 1; y", "u8", 1)', "invalid generated identifier"),
            ('constant_decl("while", "u8", 1)', "invalid generated identifier"),
            ('constant_decl("x", "u8 : 1; y: u8", 1)', "invalid generated type"),
            ('constant_decl("x", "u8 // ", 1)', "invalid generated type"),
            ('struct_decl("x", [["a", "*(u8) - > u8"]])', "invalid generated type"),
            ('struct_decl("x", [["a", "*(u8) ->> u8"]])', "invalid generated type"),
            ('constant_decl("x", "u8", xml("<a/>"))', "expected integer, boolean"),
            ('constant_decl("x", "u8", 256)', "out of range"),
            ('constant_decl("x", "u8 u8", 1)', "expected '='"),
            ('table_decl("x", "u8", 1)', "expected a list"),
            ('table_decl("x", "u8", [1, true])', "expected u8"),
            ('register_decl("x", "rw) X: u8; #register(rw", 4, "u32")', "must be ro, wo or rw"),
            ('register_decl("x", "rw", 6, "u32")', "aligned 32-bit"),
            ('register_decl("x", "rw", 0x100000000, "u32")', "aligned 32-bit"),
            ('register_decl("x", "rw", 4, "u64")', "must be u8, u16 or u32"),
            ('struct_decl("x", [["a", "u8"], ["a", "u8"]])', "duplicate field 'a'"),
            ('struct_decl("x", [["a"]])', "[name, type]"),
            ('struct_decl("x", [["a", "x"]])', "infinite size"),
            ('enum_decl("x", "i8", [["a", 1]])', "enum storage"),
            ('enum_decl("x", "u8", [])', "at least one member"),
            ('enum_decl("x", "u8", [["a", 1], ["b", 1]])', "duplicate enum value")]:
            with self.subTest(body=body):
                self.invoke("#run { #insert " + body + "; }", error=error)

    def test_structured_limits(self):
        for body, error in [
            ('mut x := []; while (true) { x += [1]; }', "sequence limit"),
            ('mut x := []; while (true) { x = [x]; }', "nesting limit"),
            ('mut x := [1]; while (true) { x += x; }', "limit exceeded"),
            ('mut x := ["a"]; for i in 0..15 { x += x; } for i in 0..20 { y := x + x; }', "limit exceeded"),
            ('x := constant_decl("a", "", 1); mut y := []; for i in 0..60000 { y += [x]; } #insert y;',
             "limit exceeded"),
            ('mut x := []; for i in 0..60000 { x += [1]; } for i in 0..8 { #insert table_decl("t" + str(i), "u8", x); }',
             "limit exceeded")]:
            with self.subTest(body=body):
                self.invoke("#run { " + body + " }", error=error)

    def test_generated_safety(self):
        # Structured registers obey the same access rules as written ones.
        source = '#run { #insert register_decl("STATUS", "ro", 0x40001000, "u32"); }\n'
        self.invoke(source + "f :: () -> u32 { return #unsafe reg_load(STATUS); }", target=m33)
        self.invoke(source + "f :: () -> u32 { return reg_load(STATUS); }", error="requires #unsafe")
        self.invoke(source + "f :: () { #unsafe reg_store(STATUS, 1); }", error="read-only register")

    def test_input_locations(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            entry = root / "main.alloy"
            entry.write_text('''#meta inner :: (name) {
    return constant_decl(upper(trim(name)) + "_ID", "u8", 1);
}
#meta outer :: (name) { return [inner(name)]; }
#run {
    for name in split(read_file("names"), ",") { #insert outer(name); }
}
''')
            names = root / "names"
            names.write_text("stat,\n  ctrl,\n  bad-name")
            error = self.invoke(entry, error="identifier 'BAD-NAME_ID'").stderr
            self.assertIn(f"{names}:3:3: note: input is here", error)
            for site in ["2:12: error", "4:33: note: called", "6:58: note: called"]:
                self.assertIn(f"{entry}:{site}", error)
            # Both declarations and both inputs appear for a collision.
            names.write_text("stat,\n  ctrl,\nSTAT")
            error = self.invoke(entry, error="duplicate declaration of 'STAT_ID'").stderr
            self.assertIn("previous declaration is here", error)
            self.assertIn(f"{names}:1:1: note: generated from this input", error)
            self.assertIn(f"{names}:3:1: note: generated from this input", error)
            self.assertEqual(error.count(f"{entry}:2:12: note: generated here"), 2)
            self.assertEqual(error.count(f"{entry}:6:58: note: called from here"), 2)
            # Pieces keep their positions through ordinary source strings.
            names.write_text("u8,\n u99")
            entry.write_text('''#run {
    mut code := "";
    for t in split(read_file("names"), ",") { code += "A_" + upper(trim(t)) + ": " + trim(t) + " : 1;"; }
    #insert code;
}''')
            error = self.invoke(entry, error="unknown type 'u99'").stderr
            self.assertIn(f"{names}:2:2: note: generated from this input", error)
            self.assertIn(f"{entry}:4:5: note: generated here", error)
            # XML text keeps the line of its element. Long lines stay hidden.
            names.write_text('<d>\n  <n>ok</n>\n  <n a="x y">1x</n><!--' + "." * 600 + "-->\n</d>")
            entry.write_text('#run { for n in xml_children(read_xml("names"), "n") {'
                             ' #assert(xml_attribute(n, "a") == "", "attribute " + xml_attribute(n, "a")); } }')
            error = self.invoke(entry, error="attribute x y").stderr
            self.assertIn(f"{names}:3: note: input is here", error)
            self.assertNotIn("....", error)
            names.write_text("<d>\n<n>\n</d>")
            self.assertIn(f"{names}:3", self.invoke(entry, error="invalid generator XML").stderr)

    def test_xml_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            entry, data = Path(tmp) / "main.alloy", Path(tmp) / "big.xml"
            entry.write_text('#run { a := read_xml("big.xml"); #assert(a == read_xml("big.xml"));'
                             ' #insert constant_decl("V", "", parse_int(xml_text(a, "v"))); } #assert(V == 7);')
            data.write_text("<d>" + "<!--" + "x" * (2 << 20) + "--><v>7</v></d>")
            self.invoke(entry)
            data.write_bytes(b"<d>" + b" " * (32 << 20) + b"</d>")
            self.invoke(entry, error="exceeds 32 MiB")
            data.write_text("<!DOCTYPE d><d><v>7</v></d>")
            self.invoke(entry, error="without a DTD")
            entry.write_text('#run { a := read_xml("../big.xml"); }')
            self.invoke(entry, error="file")

    def test_dependencies(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve() / "a b"
            (root / "lib").mkdir(parents=True)
            entry = root / "main.alloy"
            entry.write_text('#import "lib/meta.alloy"; #c_import "c.h"; main :: () -> i32 { return V; }')
            (root / "lib/meta.alloy").write_text(
                '#run { #insert constant_decl("V", "i32", read_file("used").len); x := read_file("used");'
                ' if (false) { y := read_file("unused"); } z := read_xml("link.xml"); }')
            (root / "lib/used").write_text("abc")
            (root / "lib/unused").write_text("abc")
            (root / "lib/real.xml").write_text("<d/>")
            (root / "lib/link.xml").symlink_to("real.xml")
            (root / "c.h").write_text('#include "nested.h"\n')
            (root / "nested.h").write_text("typedef int number;\n")
            (root / "extra.c").write_text("int extra;\n")
            out, deps = root / "out", root / "out.d"
            command = [compiler, "build", f"--depfile={deps}", entry, out, root / "extra.c"]
            subprocess.run(command, check=True, timeout=15)
            rule = deps.read_text().replace("\\\n", "").replace("\\ ", "\0").split()
            self.assertEqual(rule[0].replace("\0", " "), f"{out}:")
            self.assertEqual({p.replace("\0", " ") for p in rule[1:]},
                             {str(root / p) for p in ["main.alloy", "lib/meta.alloy", "lib/used",
                                                      "lib/link.xml", "c.h", "nested.h", "extra.c"]})
            self.assertEqual(len(rule), 8)
            # A failed build leaves no stale rule, and inputs stay intact.
            deps.unlink()
            (root / "lib/link.xml").write_text("<d")
            self.assertEqual(subprocess.run(command, capture_output=True, timeout=15).returncode, 1)
            self.assertFalse(deps.exists())
            (root / "lib/link.xml").write_text("<d/>")
            command[2] = f"--depfile={root / 'lib/used'}"
            result = subprocess.run(command, capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 2)
            self.assertIn("would overwrite", result.stderr)
            self.assertEqual((root / "lib/used").read_text(), "abc")


if __name__ == "__main__":
    unittest.main()
