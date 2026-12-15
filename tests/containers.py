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
targets = ("thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi")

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
        head = f'#import "{repo.as_posix()}/std/{self.module}.alloy";\n'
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


# Both collections through one set of names, so each test covers the two.
KINDS = {
    "vector": ("Vector", "vector_new", "vector_push", "vector_pop", "vector_clear", "vector_get", "vector_len"),
    "ring": ("Ring", "ring_new", "ring_enqueue", "ring_dequeue", "ring_clear", "ring_get", "ring_len"),
}


class Ownership(Base):
    def both(self, text, check):
        for kind, names in KINDS.items():
            self.module = kind
            with self.subTest(kind=kind):
                source = text
                for old, new in zip(("TYPE", "NEW", "ADD", "REMOVE", "CLEAR", "GET", "LEN"), names):
                    source = source.replace(old, new)
                check(OWNER + "#insert " + names[1] + "(Owner, 3) as empty;\n" + source)

    def rejected(self, text, reason):
        self.both(text, lambda source: self.rejects(source, reason))

    def test_access(self):
        self.both("""
rename :: (c: &mut TYPE(Owner, 3), from: u32, to: u32) -> bool {
    for (i in 0..LEN(&*c)) {
        o := GET_mut(&mut *c, i);
        if (o.id == from) { o.id = to; return true; }
    }
    return false;
}
#test check :: () {
    mut c := empty();
    ADD(&mut c, own(1));
    ADD(&mut c, own(2));
    #assert(GET(&c, 0).id == 1 && GET(&c, 1).id == 2);
    #assert(rename(&mut c, 2, 7) && !rename(&mut c, 2, 8) && GET(&c, 1).id == 7);
    // Replacing an element through its borrow destroys the old one only.
    *GET_mut(&mut c, 0) = own(5);
    #assert(order() == 1 && GET(&c, 0).id == 5 && LEN(&c) == 2);
    a := GET(&c, 0);
    b := GET(&c, 1);
    #assert(a.id + b.id == 12);
    CLEAR(&mut c);
    #assert(balanced());
}
""", self.passes)

    def test_front(self):
        self.module = "ring"
        self.passes(OWNER + """
#insert ring_new(Owner, 3) as empty;
#test check :: () {
    mut r := empty();
    first: u32 = 1;
    for (id in first..8) {
        ring_enqueue(&mut r, own(id));
        ring_front_mut(&mut r).id += 0;
        #assert(ring_front(&r).id == id && ring_get(&r, 0).id == id);
        match (ring_dequeue(&mut r)) { .Some(o) => { #assert(o.id == id); }, .None => { #assert(false); }, }
    }
    // The positions count from the front, across the end of the storage.
    for (id in first..4) { ring_enqueue(&mut r, own(id)); }
    #assert(ring_get(&r, 0).id == 1 && ring_get(&r, 1).id == 2 && ring_get(&r, 2).id == 3);
    _ := order();
    ring_clear(&mut r);
    #assert(order() == 123 && balanced());
}
""")

    def test_traps(self):
        for kind, body, message in [
            ("vector", "vector_push(&mut c, own(1)); vector_get(&c, 1);", "vector index out of bounds"),
            ("vector", "vector_push(&mut c, own(1)); vector_pop(&mut c); vector_get_mut(&mut c, 0);", "vector index out of bounds"),
            ("vector", "vector_get(&c, 3);", "array index out of bounds"),
            ("ring", "ring_front(&c);", "ring position out of bounds"),
            ("ring", "ring_front_mut(&mut c);", "ring position out of bounds"),
            ("ring", "ring_enqueue(&mut c, own(1)); ring_get(&c, 1);", "ring position out of bounds"),
            ("ring", "ring_get(&c, 5);", "ring position out of bounds"),
        ]:
            self.module = kind
            with self.subTest(body=body):
                text = OWNER + f"#insert {kind}_new(Owner, 3) as empty;\n#test t :: () {{ mut c := empty(); {body} }}"
                result = self.run_tool("test", "-", text=text, code=1)
                self.assertIn(message, result.stderr)

    def test_loans(self):
        active = "access conflicts with an active borrow"
        f = "f :: () { mut c := empty(); p := GET(&c, 0); q := p; %s q.id; }"
        for change in ("ADD(&mut c, own(1));", "REMOVE(&mut c);", "CLEAR(&mut c);", "c = empty();",
                       "GET_mut(&mut c, 1);", "take(c);"):
            self.rejected("take :: (_: TYPE(Owner, 3)) { }" + f % change, active)
        self.rejected("f :: () { mut c := empty(); p := GET_mut(&mut c, 0); _ := LEN(&c); p.id = 1; }", active)
        self.rejected("f :: () { mut c := empty(); p := GET_mut(&mut c, 0); q := GET_mut(&mut c, 1); p.id = q.id; }", active)
        self.both(f % "LEN(&c); GET(&c, 1);" + "g :: () { mut c := empty(); GET(&c, 0); CLEAR(&mut c); }",
                  lambda source: self.run_tool("check", "-", text=source))
        self.module = "ring"
        self.rejects(OWNER + "#insert ring_new(Owner, 3) as empty; f :: () { mut c := empty();"
                     "p := ring_front(&c); ring_dequeue(&mut c); _ := p.id; }", active)

    def test_escapes(self):
        self.rejected("f :: (o: &Owner) -> &Owner { c := empty(); if (o.id == 1) { return o; } return GET(&c, 0); }",
                      "reference escapes function")
        self.rejected("f :: (c: TYPE(Owner, 3)) -> &Owner { return GET(&c, 0); }", "reference return needs a reference input, immutable module data or memory from a raw pointer")
        self.rejected("f :: (c: &TYPE(Owner, 3)) { o := *GET(c, 0); }", "cannot move out")
        self.rejected("f :: (c: &TYPE(Owner, 3)) { GET(c, 0).id = 1; }", "immutable")
        self.rejected("Keep :: struct { o: &Owner; } f :: () { mut c := empty(); k := Keep.{GET(&c, 0)}; CLEAR(&mut c); _ := k.o.id; }",
                      "access conflicts with an active borrow")
        self.both("f :: (c: &TYPE(Owner, 3)) -> &Owner { return GET(c, 0); }",
                  lambda source: self.run_tool("check", "-", text=source))

    def test_moves_and_propagation(self):
        self.both("""
Holder :: struct { c: TYPE(Owner, 3); extra: Owner; }
fill :: (count: u32) -> TYPE(Owner, 3) {
    mut c := empty();
    one: u32 = 1;
    for (id in one..count + 1) { ADD(&mut c, own(id)); }
    return c;
}
consume :: (c: TYPE(Owner, 3)) -> usize { return LEN(&c); }
// Adds one value more than fits, and forwards the rejected one.
overflow :: () -> Result(usize, Owner) {
    mut c := fill(2);
    defer note_defer();
    mut id: u32 = 3;
    while (true) { _ := ADD(&mut c, own(id))?; id += 1; }
    return .Ok(0);
}
note_defer :: () { atomic_store(trace, atomic_load(trace) * 10); }
drain :: (c: TYPE(Owner, 3)) -> Option(u32) {
    mut own_c := c;
    mut sum: u32 = 0;
    for (_ in 0..4) { o := REMOVE(&mut own_c)?; sum += o.id; }
    return .Some(sum);
}
early :: (stop: bool) {
    mut c := fill(2);
    if (stop) { return; }
    CLEAR(&mut c);
}
#test moved :: () {
    if (true) {
        a := fill(3);
        b := a;
        #assert(order() == 0);
        mut h := Holder.{b, own(4)};
        // Assignment destroys the old contents once.
        h.c = fill(1);
        #assert(order() == 321);
        old := #exchange(&mut h.c, empty());
        #assert(LEN(&h.c) == 0 && LEN(&old) == 1 && order() == 0);
        #assert(consume(old) == 1 && order() == 1);
    }
    #assert(order() == 4 && balanced());
}
#test forwarded :: () {
    match (overflow()) { .Ok(_) => { #assert(false); }, .Err(o) => { #assert(o.id == 4 && order() == 321); }, }
    #assert(order() == 4 && balanced());
    match (drain(fill(3))) { .Some(_) => { #assert(false); }, .None => {}, }
    #assert(balanced() && atomic_load(made) == 7);
}
#test exits :: () {
    early(true);
    #assert(order() == 21);
    early(false);
    #assert(balanced() && atomic_load(made) == 4);
    _ := fill(2);
    fill(1);
    #assert(atomic_load(made) == 7);
}
""", self.passes)

    def test_every_value_once(self):
        """A random script tracks each value from creation to its one drop."""
        rng = random.Random(51)
        for kind, names in KINDS.items():
            self.module = kind
            lines, dropped, held, number = [], 0, [], 0

            def expect():
                lines.append(f"#assert(atomic_load(made) == {number} && atomic_load(dropped) == {dropped} && {names[6]}(&c) == {len(held)});")

            for step in range(200):
                action = rng.choice("aaaarrrxgt" + "c" * (step % 25 == 0))
                if action == "a":
                    number += 1
                    if len(held) == 3:
                        dropped += 1
                    else:
                        held.append(number)
                    lines.append(f"{names[2]}(&mut c, own({number}));")
                elif action == "r":
                    if held:
                        value = held.pop(0 if kind == "ring" else -1)
                        dropped += 1
                        lines.append(f"#assert(removed({names[3]}(&mut c)) == {value});")
                    else:
                        lines.append(f"#assert(removed({names[3]}(&mut c)) == 0);")
                elif action == "x" and held:
                    i = rng.randrange(len(held))
                    number += 1
                    dropped += 1
                    held[i] = number
                    lines.append(f"*{names[5]}_mut(&mut c, {i}) = own({number});")
                elif action == "g" and held:
                    i = rng.randrange(len(held))
                    lines.append(f"#assert({names[5]}(&c, {i}).id == {held[i]});")
                elif action == "t":
                    lines.append("c = pass(c);")
                elif action == "c":
                    dropped += len(held)
                    held.clear()
                    lines.append(f"{names[4]}(&mut c);")
                expect()
            self.passes(OWNER.replace("* 10 + o.id", "<<< 1") + f"""
#insert {names[1]}(Owner, 3) as empty;
pass :: (c: {names[0]}(Owner, 3)) -> {names[0]}(Owner, 3) {{ return c; }}
removed :: (o: Option(Owner)) -> u32 {{ match (o) {{ .Some(v) => {{ return v.id; }}, .None => {{ return 0; }}, }} }}
#test check :: () {{
    if (true) {{
        mut c := empty();
        """ + "\n        ".join(lines) + "\n    }\n    #assert(balanced());\n}\n")

    def test_tasks(self):
        """A cancelled task destroys what its collection still holds."""
        self.both("""
#executor(1);
#async worker :: () {
    mut c := empty();
    mut id: u32 = 0;
    while (true) { id += 1; ADD(&mut c, own(id)); await yield(); if (id == 5) { REMOVE(&mut c); } }
}
#test cancelled :: () {
    match (task_spawn(worker())) {
        .Some(id) => { for (_ in 0..7) { #assert(task_poll()); } #assert(task_cancel(id)); },
        .None => { #assert(false); },
    }
    #assert(atomic_load(made) == 7 && balanced());
}
""", self.passes)

    def test_image(self):
        """Nothing is left for a heap or a C library to provide."""
        sample = repo / "examples/sample_queue.alloy"
        with tempfile.TemporaryDirectory() as tmp:
            for target in targets:
                for level in ("-O0", "-Os", "-O2"):
                    obj = Path(tmp) / "queue.o"
                    self.run_tool("object", level, f"--target={target}", sample, obj)
                    self.assertEqual(subprocess.check_output(["llvm-nm", "-u", obj]), b"", (target, level))


if __name__ == "__main__":
    unittest.main()
