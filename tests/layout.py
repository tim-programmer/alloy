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

    def test_m33(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "layout.o"
            subprocess.run([compiler, "object", "--target=thumbv8m.main-none-eabi", "-", output],
                           input=sample, text=True, check=True, timeout=15)
            self.assertIn(b"cortex-m33", output.read_bytes())


if __name__ == "__main__":
    unittest.main()
