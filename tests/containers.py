"""The fixed-capacity collections in std/: results, ownership and images."""
import collections
from pathlib import Path
import random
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


class Ring(Base):
    module = "ring"

    def test_operations(self):
        self.passes("""
#insert ring_new(u8, 3) as bytes;
next :: (r: &mut Ring(u8, 3)) -> u32 {
    match (ring_dequeue(r)) { .Some(n) => { return widen(u32, n); }, .None => { return 1000; }, }
}
#test check :: () {
    mut r := bytes();
    #assert(ring_len(&r) == 0 && ring_capacity(&r) == 3 && next(&mut r) == 1000);
    ring_enqueue(&mut r, 1);
    ring_enqueue(&mut r, 2);
    #assert(next(&mut r) == 1);
    ring_enqueue(&mut r, 3);
    match (ring_enqueue(&mut r, 4)) { .Ok(n) => { #assert(n == 3); }, .Err(_) => { #assert(false); }, }
    match (ring_enqueue(&mut r, 5)) { .Ok(_) => { #assert(false); }, .Err(n) => { #assert(n == 5); }, }
    #assert(ring_len(&r) == 3 && next(&mut r) == 2 && next(&mut r) == 3 && next(&mut r) == 4);
    #assert(next(&mut r) == 1000 && ring_len(&r) == 0);
    ring_enqueue(&mut r, 6);
    ring_enqueue(&mut r, 7);
    ring_clear(&mut r);
    #assert(next(&mut r) == 1000);
    for (n in ring_len(&r)..9) { ring_enqueue(&mut r, 8); #assert(next(&mut r) == 8 && n < 9); }
}
""")

    def test_reference_sequence(self):
        """Numbered values leave in order under a pseudorandom mix of calls."""
        for capacity in (1, 2, 3, 5, 7, 8, 100):
            with self.subTest(capacity=capacity):
                self.passes(f"""
#insert ring_new(u32, {capacity}) as numbers;
#test check :: () {{
    mut r := numbers();
    mut sent: usize = 0; mut received: usize = 0; mut value: u32 = 0; mut expected: u32 = 0;
    mut random: u32 = 0xACE1; mut full := 0; mut empty := 0;
    for (step in 0..20000) {{
        bit := random & 1;
        random = random >> 1;
        if (bit == 1) {{ random ^= 0xB400; }}
        // Phases that mostly fill and mostly drain reach both ends.
        filling := step / 300 % 2 == 0;
        if ((random % 4 == 0) != filling) {{
            match (ring_enqueue(&mut r, value)) {{
                .Ok(n) => {{ sent += 1; value += 1; #assert(n == sent - received && n <= {capacity}); }},
                .Err(back) => {{ full += 1; #assert(back == value && sent - received == {capacity}); }},
            }}
        }} else {{
            match (ring_dequeue(&mut r)) {{
                .Some(n) => {{ #assert(n == expected); expected += 1; received += 1; }},
                .None => {{ empty += 1; #assert(sent == received); }},
            }}
        }}
        #assert(ring_len(&r) == sent - received);
    }}
    #assert(full > 100 && empty > 100 && sent > 1000);
}}
""")

    def test_model(self):
        """A recorded script agrees with collections.deque at every step."""
        rng = random.Random(50)
        for capacity in (1, 3, 6):
            model, lines = collections.deque(), []
            for value in range(150):
                action = rng.choice("eeeddd" + "c" * (value % 40 == 0))
                if action == "e":
                    full = len(model) == capacity
                    if not full:
                        model.append(value)
                    lines.append(f"#assert(put(&mut r, {value}) == {'1000 + ' if full else ''}{value if full else len(model)});")
                elif action == "d":
                    lines.append(f"#assert(next(&mut r) == {model.popleft() if model else 1000});")
                else:
                    model.clear()
                    lines.append("ring_clear(&mut r);")
                lines.append(f"#assert(ring_len(&r) == {len(model)});")
            self.passes(f"""
#insert ring_new(u32, {capacity}) as numbers;
put :: (r: &mut Ring(u32, {capacity}), value: u32) -> usize {{
    match (ring_enqueue(r, value)) {{ .Ok(n) => {{ return n; }}, .Err(v) => {{ return 1000 + wide(v); }}, }}
}}
wide :: (v: u32) -> usize {{ return widen(usize, v); }}
next :: (r: &mut Ring(u32, {capacity})) -> u32 {{
    match (ring_dequeue(r)) {{ .Some(n) => {{ return n; }}, .None => {{ return 1000; }}, }}
}}
#test check :: () {{
    mut r := numbers();
    """ + "\n    ".join(lines) + "\n}\n")

    def test_zero_capacity(self):
        self.passes(OWNER + """
#insert ring_new(Owner, 0) as nothing;
#test check :: () {
    mut r := nothing();
    match (ring_enqueue(&mut r, own(1))) { .Ok(_) => { #assert(false); }, .Err(o) => { #assert(o.id == 1); }, }
    match (ring_dequeue(&mut r)) { .Some(_) => { #assert(false); }, .None => {}, }
    ring_clear(&mut r);
    #assert(ring_len(&r) == 0 && ring_capacity(&r) == 0 && order() == 1 && balanced());
}
""")

    def test_index_limits(self):
        """The slot of a position does not overflow with the largest capacity."""
        self.passes("""
#test check :: () {
    mut top: usize = 1;
    while (top < top <<< 1) { top = top <<< 1; }
    largest := top - 1 + top;
    #assert(_ring_slot(largest - 1, 0, largest) == largest - 1);
    #assert(_ring_slot(largest - 1, 1, largest) == 0);
    #assert(_ring_slot(largest - 1, largest - 1, largest) == largest - 2);
    #assert(_ring_slot(0, largest - 1, largest) == largest - 1);
}
""")


if __name__ == "__main__":
    unittest.main()
