"""Verify layout semantics and compare the generated storage with native C."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
sample = (Path(__file__).resolve().parents[1] / "examples/layout.alloy").read_text()
point = "P :: struct { tag: u8; value: i32; }\n"


class Layout(unittest.TestCase):
    def invoke(self, source, mode="test", *args, error=None):
        result = subprocess.run([compiler, mode, *args, "-"], input=source,
                                capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def test_example(self):
        self.invoke(sample)
        self.invoke(point + """
        Box :: struct { items: #soa [2]P; }
        make :: () -> #soa [2]P { return [P.{1,2}, P.{3,4}]; }
        first :: (p: &[2]P) -> i32 { return p[0].value; }
        #test nested :: () {
            mut box := Box.{make()};
            box.items[1].tag = 7;
            #assert(box.items[1].tag == 7);
            rows := #aos [P.{1,2}, P.{3,4}];
            #assert(first(&rows) == 2);
            mut columns := #soa [P.{1,2}, P.{3,4}];
            columns = [P.{4,5}, P.{6,7}];
            #assert(columns[1].value == 7);
        }
        """)

    def test_row_assignment_evaluates_index_once(self):
        self.invoke(point + """
        index :: (calls: &mut int) -> int { *calls += 1; return 0; }
        #test once :: () {
            mut p := #soa [P.{0,0}];
            mut count := 0;
            p[index(&mut count)] = P.{7, 9};
            #assert(count == 1);
            #assert(p[0].tag == 7 && p[0].value == 9);
        }
        """)

    def test_globals(self):
        source = point + """
        table: #soa [2]P = [P.{1,-20}, P.{2,40}];
        mut data: #aos [2]P = [P.{3,4}, P.{5,6}];
        #test globals :: () {
            #unsafe {
                data[1].value = table[0].value;
                #assert(data[1].value == -20);
            }
        }
        """
        self.invoke(source)
        ir = self.invoke(source, "ir")
        self.assertIn("internal constant { [2 x i8], [2 x i32] }", ir)
        self.assertIn("internal global [2 x %P]", ir)

    def test_diagnostics(self):
        for body, message in [
            ("p: #soa [1]int = [1];", "struct elements"),
            ("p := #aos [1,2];", "struct elements"),
            ("p: #soa []P = [];", "fixed length"),
            ("p: #soa [1]P = #aos [P.{1,2}];", "expected #soa"),
            ("p := #soa [P.{1,2}]; q: [1]P = p;", "found #soa"),
            ("p := #soa [P.{1,2}]; q := &p[0];", "whole #soa row"),
            ("mut p := #soa [P.{1,2}]; q := &mut p[0];", "whole #soa row"),
            ("p := #soa [P.{1,2}]; p[0].tag = 0;", "immutable"),
            ("p := #soa [P.{1,2}]; p[1].tag;", "out of bounds"),
            ("p := #soa [P.{1,2}]; q := p; p[0].tag;", "moved value"),
            ("mut p := #soa [P.{1,2}]; q := &p[0].tag; p[0].tag = 2; *q;", "active borrow"),
        ]:
            with self.subTest(body=body):
                self.invoke(point + "f :: () {" + body + "}", "check", error=message)
        self.invoke(point + """#test bounds :: () {
            mut p := #soa [P.{1,2}]; i := 1; p[i] = P.{2,3};
        }""", error="array index out of bounds")

    def test_native_offsets(self):
        # Supply storage from C so a matching indexing bug in Alloy's reader
        # and writer cannot hide transposed data or missing alignment padding.
        ir = self.invoke(point + """
        #export rows :: (p: &mut #aos [3]P) { p[1].tag = 9; p[2].value += 7; }
        #export cols :: (p: &mut #soa [3]P) { p[1].tag = 9; p[2].value += 7; }
        """, "ir")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            (path / "layout.ll").write_text(ir)
            (path / "probe.c").write_text("""
            #include <stdint.h>
            typedef struct { uint8_t tag; int32_t value; } P;
            typedef struct { uint8_t tag[3]; int32_t value[3]; } Columns;
            extern void rows(P (*)[3]);
            extern void cols(Columns *);
            int main(void) {
                P a[3] = {{1,10},{2,20},{3,30}};
                Columns b = {{1,2,3},{10,20,30}};
                rows(&a);
                cols(&b);
                for (int i = 0; i < 3; i++) {
                    int tag = i == 1 ? 9 : i+1, val = i == 2 ? 37 : (i+1)*10;
                    if (a[i].tag != tag || a[i].value != val ||
                        b.tag[i] != tag || b.value[i] != val) return 1;
                }
                return 0;
            }
            """)
            subprocess.run(["clang", "-Wno-override-module", "layout.ll", "probe.c", "-o", "probe"],
                           cwd=tmp, check=True, timeout=15)
            subprocess.run([path / "probe"], check=True, timeout=5)

    # Payloads whose sizes are no multiple of the shared alignment.
    UNIONS = """
    Small :: struct { a: u8; b: u16; c: u8; }
    Wide :: union { Byte(u8), Five([5]u8), Long(u64), Small(Small), Real(f32), Flag(bool), Address(*u8), None }
    Odd :: union { Three([3]u8), Pair([2]u16), Nine([9]u8) }
    Plain :: union { A, B }
    byte: u8 = 9;
    WIDE: [5]Wide = [.Byte(0xA1), .Five([1, 2, 3, 4, 5]), .Long(0x1122334455667788), .Small(Small.{6, 0x7788, 9}), .Real(1.5)];
    ODD: [3]Odd = [.Three([1, 2, 3]), .Pair([0x1234, 0x5678]), .Nine([1, 2, 3, 4, 5, 6, 7, 8, 9])];
    wide :: (i: u32) -> Wide {
        if (i == 0) { return .Byte(0xA1); }
        if (i == 1) { return .Five([1, 2, 3, 4, 5]); }
        if (i == 2) { return .Long(0x1122334455667788); }
        if (i == 3) { return .Small(Small.{6, 0x7788, 9}); }
        if (i == 4) { return .Real(1.5); }
        if (i == 5) { return .Flag(true); }
        if (i == 6) { return .Address(#unsafe cast(*u8, &byte)); }
        return .None;
    }
    odd :: (i: u32) -> Odd {
        if (i == 0) { return .Three([1, 2, 3]); }
        if (i == 1) { return .Pair([0x1234, 0x5678]); }
        return .Nine([1, 2, 3, 4, 5, 6, 7, 8, 9]);
    }
    nested :: (i: u32) -> Option(Result(Option(u16), u64)) {
        if (i == 0) { return .Some(.Ok(.Some(0xABCD))); }
        if (i == 1) { return .Some(.Err(0x1122334455667788)); }
        if (i == 2) { return .Some(.Ok(.None)); }
        return .None;
    }
    NESTED: [4]Option(Result(Option(u16), u64)) = [.Some(.Ok(.Some(0xABCD))), .Some(.Err(0x1122334455667788)), .Some(.Ok(.None)), .None];
    RUN: [3]Odd = #run [odd(0), odd(1), odd(2)];
    plain :: (b: bool) -> Plain { if (b) { return .B; } return .A; }
    sum :: (w: &Wide) -> u64 {
        match (w) {
            .Byte(x) => { return widen(u64, *x); },
            .Five(x) => { mut s: u64 = 0; for (i in 0..5) { s = s * 10 + widen(u64, x[i]); } return s; },
            .Long(x) => { return *x; },
            .Small(x) => { return widen(u64, x.a) * 0x1000000 + widen(u64, x.b) * 0x100 + widen(u64, x.c); },
            .Real(x) => { if (*x == 1.5) { return 15; } return 0; },
            .Flag(x) => { if (*x) { return 1; } return 0; },
            .Address(x) => { return widen(u64, #unsafe **x); },
            .None => { return 77; },
        }
    }
    odd_sum :: (w: &Odd) -> u32 {
        mut s: u32 = 0;
        match (w) {
            .Three(x) => { for (b in &x[..]) { s = s * 10 + widen(u32, *b); } },
            .Pair(x) => { s = widen(u32, x[0]) * 0x10000 + widen(u32, x[1]); },
            .Nine(x) => { for (b in &x[..]) { s = s * 10 + widen(u32, *b); } },
        }
        return s;
    }
    nested_sum :: (n: &Option(Result(Option(u16), u64))) -> u64 {
        match (n) {
            .Some(r) => { match (r) {
                .Ok(o) => { match (o) { .Some(x) => { return widen(u64, *x); }, .None => { return 1; }, } },
                .Err(x) => { return *x; },
            } },
            .None => { return 2; },
        }
    }
    """

    def test_unions(self):
        body = ""
        wide = [0xA1, 12345, 0x1122334455667788, 0x06778809, 15, 1, 9, 77]
        for i, value in enumerate(wide):
            body += f"expect(sum(&kept[{i}]) == {value}); w{i} := wide({i}); expect(sum(&w{i}) == {value});\n"
            if i < 5:
                body += f"expect(sum(&WIDE[{i}]) == {value});\n"
        for i, value in enumerate([123, 0x12345678, 123456789]):
            body += f"o{i} := odd({i}); expect(odd_sum(&o{i}) == {value} && odd_sum(&ODD[{i}]) == {value} && odd_sum(&RUN[{i}]) == {value});\n"
        for i, value in enumerate([0xABCD, 0x1122334455667788, 1, 2]):
            body += f"n{i} := nested({i}); expect(nested_sum(&n{i}) == {value} && nested_sum(&NESTED[{i}]) == {value});\n"
        source = self.UNIONS + "expect :: (ok: bool) { if (!ok) { #trap(\"wrong\"); } }\n" + \
            f"#export main :: () -> i32 {{ kept := [{', '.join(f'wide({i})' for i in range(len(wide)))}];\n{body}" + \
            "expect(size_of(Wide) == 16 && size_of(Odd) == 12 && size_of(Plain) == 1 && align_of(Odd) == 2);\n" \
            "match (plain(true)) { .B => { return 0; }, .A => { return 1; }, } }"
        with tempfile.TemporaryDirectory() as tmp:
            for level in ("-O0", "-O2", "-Oz"):
                program = Path(tmp) / "unions"
                subprocess.run([compiler, "build", level, "-", program], input=source, text=True, check=True, timeout=60)
                subprocess.run([program], check=True, timeout=5)

    def test_union_code(self):
        """A small result arrives in registers and is not put together from bytes."""
        source = """
        look :: (p: *u32, n: u32) -> Option(u32) {
            all := #unsafe p[0..widen(usize, n)];
            for (i in 0..all.len) { if (all[i] > 7) { return .Some(all[i]); } }
            return .None;
        }
        #export first :: (p: *u32, n: u32) -> u32 { match (look(p, n)) { .Some(v) => { return v; }, .None => { return 0; }, } }
        #export next :: (p: *u32, n: u32) -> u32 { match (look(p, n)) { .Some(v) => { return v + 1; }, .None => { return 1; }, } }
        """
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "union.o"
            for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
                subprocess.run([compiler, "object", "-Os", "--target=" + target, "-", output],
                               input=source, text=True, check=True, timeout=15)
                code = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", output], text=True)
                self.assertIn("<look>:", code)
                self.assertNotIn("ldrb", code, target)
                self.assertNotIn("strb", code, target)

    def test_m33(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "layout.o"
            subprocess.run([compiler, "object", "--target=thumbv8m.main-none-eabi", "-", output],
                           input=sample, text=True, check=True, timeout=15)
            self.assertIn(b"cortex-m33", output.read_bytes())


if __name__ == "__main__":
    unittest.main()
