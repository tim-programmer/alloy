"""The fixed-capacity collections in std/: results, ownership and images."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
targets = ("thumbv8m.main-none-eabi", "thumbv7em-none-eabi")

# Every Owner adds its number to `made` and, when it is destroyed, to
# `dropped`. The trace keeps the order of the latest drops.
OWNER = """
#shared trace: u32 = 0;
#shared made: u32 = 0;
#shared dropped: u32 = 0;
Owner :: struct { id: u32; }
owner_drop :: (o: &mut Owner) {
    atomic_add(dropped, 1);
    atomic_store(trace, atomic_load(trace) * 10 + o.id);
}
#impl Drop for Owner { drop = owner_drop; }
own :: (id: u32) -> Owner { atomic_add(made, 1); return Owner.{id}; }
order :: () -> u32 { return atomic_exchange(trace, 0); }
balanced :: () -> bool { return atomic_load(made) == atomic_load(dropped); }
"""


class Base(unittest.TestCase):
    module = ""

    def run_tool(self, *args, text=None, code=0):
        head = f'#import "{repo}/std/{self.module}.alloy";\n'
        result = subprocess.run([compiler, *args], input=text and head + text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result

    def passes(self, text):
        self.assertIn("PASS", self.run_tool("test", "-", text=text).stdout)
        for target in targets:
            self.run_tool("ir", f"--target={target}", "-", text=text)

    def rejects(self, text, reason):
        result = self.run_tool("check", "-", text=text, code=1)
        self.assertIn(reason, result.stderr)


class Vector(Base):
    module = "vector"
    head = """
#insert vector_new(u8, 3) as bytes;
#insert vector_new(Owner, 3) as owners;
popped :: (v: &mut Vector(u8, 3)) -> u32 {
    match (vector_pop(v)) { .Some(n) => { return widen(u32, n); }, .None => { return 1000; }, }
}
""" + OWNER

    def body(self, text):
        self.passes(self.head + "#test check :: () {" + text + "}")

    def test_operations(self):
        self.body("""
    mut v := bytes();
    #assert(vector_len(&v) == 0 && vector_capacity(&v) == 3 && popped(&mut v) == 1000);
    for (i in 0..vector_capacity(&v)) {
        match (vector_push(&mut v, 5)) { .Ok(n) => { #assert(n == i + 1); }, .Err(_) => { #assert(false); }, }
    }
    match (vector_push(&mut v, 6)) { .Ok(_) => { #assert(false); }, .Err(n) => { #assert(n == 6); }, }
    #assert(vector_len(&v) == 3 && popped(&mut v) == 5 && vector_len(&v) == 2);
    vector_push(&mut v, 7);
    #assert(popped(&mut v) == 7 && popped(&mut v) == 5 && popped(&mut v) == 5 && popped(&mut v) == 1000);
    vector_push(&mut v, 8);
    vector_clear(&mut v);
    #assert(vector_len(&v) == 0 && popped(&mut v) == 1000);
    vector_push(&mut v, 9);
    #assert(popped(&mut v) == 9);
""")

    def test_ownership(self):
        self.body("""
    first: u32 = 1;
    if (true) {
        mut v := owners();
        for (id in first..4) { vector_push(&mut v, own(id)); }
        #assert(order() == 0);
        // The rejected value comes back alive.
        match (vector_push(&mut v, own(4))) {
            .Ok(_) => { #assert(false); },
            .Err(o) => { #assert(o.id == 4 && order() == 0); },
        }
        #assert(order() == 4);
        match (vector_pop(&mut v)) { .Some(o) => { #assert(o.id == 3 && order() == 0); }, .None => { #assert(false); }, }
        #assert(order() == 3);
        vector_clear(&mut v);
        #assert(order() == 21);
        vector_push(&mut v, own(5));
        vector_push(&mut v, own(6));
    }
    #assert(order() == 65 && balanced());
""")

    def test_zero_capacity(self):
        self.passes(OWNER + """
#insert vector_new(Owner, 0) as nothing;
#test check :: () {
    mut v := nothing();
    #assert(vector_len(&v) == 0 && vector_capacity(&v) == 0);
    match (vector_push(&mut v, own(1))) { .Ok(_) => { #assert(false); }, .Err(o) => { #assert(o.id == 1); }, }
    match (vector_pop(&mut v)) { .Some(_) => { #assert(false); }, .None => {}, }
    vector_clear(&mut v);
    #assert(order() == 1 && balanced());
}
""")

    def test_large_elements(self):
        self.passes("""
#insert vector_new([200]u32, 2) as rows;
#test check :: () {
    mut v := rows();
    vector_push(&mut v, [3; 200]);
    vector_push(&mut v, [4; 200]);
    match (vector_push(&mut v, [5; 200])) { .Ok(_) => { #assert(false); }, .Err(row) => { #assert(row[199] == 5); }, }
    match (vector_pop(&mut v)) { .Some(row) => { #assert(row[0] == 4 && row[199] == 4); }, .None => { #assert(false); }, }
    #assert(vector_len(&v) == 1);
}
""")

    def test_checks(self):
        f = self.head + "take :: (_: Vector(u8, 3)) { } f :: (v: &Vector(u8, 3)) { mut w := bytes(); %s }"
        for body, reason in [
            ("w.used = 2;", "'Vector(u8, 3)' is opaque outside its module"),
            ("_ := w.slots[0];", "opaque outside its module"),
            ("_ := Vector(u8, 3).{[.None; 3], 3};", "opaque outside its module"),
            ("vector_push(v, 1);", "expected &mut Vector(u8, 3), found &Vector(u8, 3)"),
            ("_ := vector_len(w);", "expected &Vector(u8, 3), found Vector(u8, 3)"),
            ("vector_push(&mut w, 256);", "out of range"),
            ("n: u16 = 1; vector_push(&mut w, n);", "expected u8, found u16"),
            ("take(w); vector_len(&w);", "use of moved value"),
            ("x := own(1); mut o := owners(); vector_push(&mut o, x); _ := x.id;", "use of moved value"),
            ("vector_pop(3);", "cannot infer generic arguments"),
        ]:
            with self.subTest(body=body):
                self.rejects(f % body, reason)
        self.rejects("#insert vector_new(&u8, 2) as refs;", "union payload cannot contain a borrow")


if __name__ == "__main__":
    unittest.main()
