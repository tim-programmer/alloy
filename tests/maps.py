"""The hash maps of std/map.alloy and std/table.alloy, compared with a dict."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
std = (Path(__file__).resolve().parents[1] / "std").as_posix()
targets = ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf")

# Counts the bytes in use. Allocations of more than `most` bytes fail. Memory has
# other content at first and after its release, and a resize always moves.
HEAD = "".join(f'#import "{std}/{name}.alloy";' for name in ("bytes", "heap_host", "heap_pool", "list", "map", "table")) + """
Counted :: struct {}
#shared bytes: u32 = 0;
#shared aligns: u32 = 0;
#shared most: u32 = 0xFFFFFFFF;
#shared calls: u32 = 0;
#impl Allocator for Counted { allocate = take; resize = change; release = give; }
#unsafe fill :: (memory: *mut void, from: usize, size: usize) {
    all := #unsafe cast(*mut u8, memory)[mut 0..size];
    for (i in from..size) { all[i] = 0xEE; }
}
take :: (size: usize, align: usize) -> *mut void {
    atomic_add(calls, 1);
    if (size > widen(usize, atomic_load(most))) { return null; }
    memory := host_allocate(size, align);
    if (memory == null) { return null; }
    atomic_add(bytes, narrow(u32, size));
    atomic_add(aligns, narrow(u32, align));
    #unsafe fill(memory, 0, size);
    return memory;
}
#unsafe change :: (memory: *mut void, old: usize, size: usize, align: usize) -> *mut void {
    new := take(size, align);
    if (new == null) { return null; }
    from := #unsafe cast(*u8, memory)[0..old];
    to := #unsafe cast(*mut u8, new)[mut 0..size];
    for (i in 0..old) { to[i] = from[i]; }
    #unsafe give(memory, old, align);
    return new;
}
#unsafe give :: (memory: *mut void, size: usize, align: usize) {
    atomic_add(bytes, 0 -% narrow(u32, size));
    atomic_add(aligns, 0 -% narrow(u32, align));
    #unsafe fill(memory, 0, size);
    #unsafe host_release(memory, size, align);
}
expect :: (ok: bool) { if (!ok) { #trap("wrong"); } }

// Owned keys and values. Keys are found by number, in only three buckets.
Id :: struct { id: u32; }
Token :: struct { id: u32; }
#shared dropped: u32 = 0;
#shared trace: u32 = 0;
gone :: (id: u32) { atomic_add(dropped, 1); atomic_store(trace, atomic_load(trace) *% 10 +% id); }
id_drop :: (t: &mut Id) { gone(t.id); }
token_drop :: (t: &mut Token) { gone(t.id); }
#impl Drop for Id { drop = id_drop; }
#impl Drop for Token { drop = token_drop; }
id_look :: (t: &Id) -> u32 { return t.id; }
id_hash :: (id: u32) -> u32 { return id % 3; }
id_equal :: (a: u32, b: u32) -> bool { return a == b; }
#impl Key for Id { type Look = u32; look = id_look; hash = id_hash; equal = id_equal; }
"""

# One program for both. `Any` is the type and `any_` starts the functions.
COMMON = """
put :: (m: &mut Any, id: u32, value: u32) -> u32 {
    match (any_insert(m, Id.{id}, Token.{value})) {
        .Ok(old) => { match (old) { .Some(t) => { return t.id; }, .None => { return 7777; }, } },
        .Err(t) => { expect(t.id == value); return 8888; },
    }
}
cut :: (m: &mut Any, id: u32) -> u32 {
    match (any_remove(m, id)) { .Some(t) => { return t.id; }, .None => { return 9999; }, }
}
get :: (m: &Any, id: u32) -> u32 {
    match (any_find(m, id)) {
        .Some(at) => { expect(any_key(m, at).id == id && any_has(m, id)); return any_value(m, at).id; },
        .None => { expect(!any_has(m, id)); return 9999; },
    }
}
entry :: (m: &Any, at: usize, id: u32, value: u32) -> bool {
    return any_key(m, at).id == id && any_value(m, at).id == value && get(m, id) == value;
}
three :: () -> Any { mut m := make(); put(&mut m, 1, 4); put(&mut m, 2, 5); put(&mut m, 3, 6); return m; }
"""


def program(kind, key="Id", value="Token", capacity=16):
    last = str(capacity) if kind == "table" else "Counted"
    title = kind.title()
    return HEAD + (f"#insert {title}({key}, {value}, {last}) as Any; #insert {kind}_new({key}, {value}, {last}) as make;" +
                   (COMMON if key == "Id" else "")).replace("any_", kind + "_")


class Maps(unittest.TestCase):
    def invoke(self, source, *args, code=0):
        result = subprocess.run([compiler, *args, "-"], input=source, text=True, capture_output=True, timeout=120)
        self.assertEqual(result.returncode, code, (source, result))
        return result

    def passes(self, kind, body, head="", firmware=True, **types):
        """The body runs in a function, so all its values are gone afterwards."""
        source = program(kind, **types) + (head + "go :: () {" + body).replace("any_", kind + "_") + \
            "}\n#test check :: () { go(); #assert(atomic_load(bytes) == 0 && atomic_load(aligns) == 0); }"
        self.assertIn("1 passed, 0 failed", self.invoke(source, "test").stdout)
        for target in targets if firmware and "critical" not in body else ():
            # RV32IM has no atomics, which only the allocator here uses.
            if not target.startswith("riscv"):
                self.invoke(source, "ir", "--target=" + target)

    def test_random(self):
        """Also while the allocator fails or the table is full."""
        rng = random.Random(11)
        for kind in ("map", "table"):
            for span in (4, 12, 40, 40):
                keys, values, gone, room, limit = [], [], 0, 0 if kind == "map" else 16, 1 << 30
                body = "mut m := make();\n"
                for step in range(150):
                    op = rng.choice(("put", "put", "put", "cut", "get", "limit" if kind == "map" else "get"))
                    key = rng.randrange(span)
                    if op == "limit":
                        most = rng.choice((0, 100, 300, 5000))
                        limit = most // 20
                        body += f"atomic_store(most, {most});\n"
                    elif op == "put":
                        if kind == "map" and key not in keys and len(keys) == room:
                            wanted = max(4, 2 * room)
                            room = wanted if wanted <= limit else len(keys) + 1 if len(keys) < limit else room
                        if key in keys:
                            at = keys.index(key)
                            result, values[at] = values[at], step
                            gone += 2
                        elif len(keys) == room:
                            result = 8888
                            gone += 2
                        else:
                            result = 7777
                            keys.append(key)
                            values.append(step)
                        body += f"expect(put(&mut m, {key}, {step}) == {result});\n"
                    elif op == "cut":
                        result = 9999
                        if key in keys:
                            at = keys.index(key)
                            result = values[at]
                            keys[at], values[at] = keys[-1], values[-1]
                            keys.pop()
                            values.pop()
                            gone += 2
                        body += f"expect(cut(&mut m, {key}) == {result});\n"
                    else:
                        body += f"expect(get(&m, {key}) == {values[keys.index(key)] if key in keys else 9999});\n"
                    body += f"expect(any_len(&m) == {len(keys)} && any_capacity(&m) == {room} && atomic_load(dropped) == {gone});\n"
                    if step % 10 == 0:
                        for at, (key, value) in enumerate(zip(keys, values)):
                            body += f"expect(entry(&m, {at}, {key}, {value}));\n"
                with self.subTest(kind=kind, span=span):
                    self.passes(kind, body, firmware=False)

    def test_destruction(self):
        """The last entry first, its value before its key."""
        for kind in ("map", "table"):
            end = 635241
            for body, trace in [("m := three();", end), ("_ := three();", end), ("a := three(); b := a;", end),
                                ("mut m := three(); any_clear(&mut m); expect(any_len(&m) == 0 && get(&m, 1) == 9999);", end),
                                ("mut m := three(); expect(cut(&mut m, 1) == 4); atomic_store(trace, 0);", 5263),
                                ("mut m := three(); m = three(); atomic_store(trace, 9);", 9635241)]:
                source = program(kind) + ("go :: () {" + body + "}").replace("any_", kind + "_") + \
                    f"#test check :: () {{ go(); #assert(atomic_load(trace) == {trace} && atomic_load(bytes) == 0); }}"
                with self.subTest(kind=kind, body=body):
                    self.assertIn("1 passed", self.invoke(source, "test").stdout)

    def test_numbers(self):
        """Every number type as a key, with the extremes and patterns that share low or high bits."""
        for name in ("u8", "u16", "u32", "u64", "usize", "i8", "i16", "i32", "i64", "isize"):
            size = {"8": 8, "6": 16, "2": 32, "4": 64, "e": 32}[name[-1]]
            low, high = (-(1 << size - 1), (1 << size - 1) - 1) if name[0] == "i" else (0, (1 << size) - 1)
            keys = {low, low + 1, 0, 1, high - 1, high} | {1 << i for i in range(size - 1)}
            if name[0] == "i":
                keys |= {-(1 << i) for i in range(size - 1)}
            # The smallest literal has no positive counterpart.
            text = [f"(-{-k - 1} - 1)" if k < 0 and k == low else str(k) for k in sorted(keys)]
            for kind in ("map", "table"):
                body = f"keys: [{len(keys)}]{name} = [{', '.join(text)}]; mut m := make();" + """
    for (i in 0..keys.len) {
        expect(!any_has(&m, keys[i]));
        match (any_insert(&mut m, keys[i], i)) { .Ok(old) => { match (old) { .Some(_) => { expect(false); }, .None => {}, } }, .Err(_) => { expect(false); }, }
    }
    for (i in 0..keys.len) {
        match (any_find(&m, keys[i])) { .Some(at) => { expect(at == i && *any_value(&m, at) == i && *any_key(&m, at) == keys[i]); }, .None => { expect(false); }, }
    }
    *any_value_mut(&mut m, 2) = 77;
    expect(*any_value(&m, 2) == 77);"""
                with self.subTest(name=name, kind=kind):
                    self.passes(kind, body, key=name, value="usize", capacity=len(keys))

    def test_spread(self):
        """Common sets of keys need few steps. The table of a full map has one bucket per entry."""
        body = ""
        for step in ("1", "2", "4", "8", "10", "256", "1000", "4096", "65536", "1048576"):
            body += f"expect(longest({step}) <= 8);\n"
        self.passes("map", body, """
longest :: (step: u32) -> u32 {
    mut counts: [1000]u32 = [0; 1000];
    mut most: u32 = 0;
    for (i in 0..1000) {
        bucket := _key_bucket(narrow(u32, i) *% step, 1000);
        counts[bucket] += 1;
        if (counts[bucket] > most) { most = counts[bucket]; }
    }
    return most;
}""")
        # Sizes above 16 bits take another path.
        self.passes("map", """
    expect(_key_bucket(0, 70000) == 0 && _key_bucket(0, 1) == 0 && _key_bucket(0xFFFFFFFF, 1) == 0);
    for (i in 0..100000) {
        key := narrow(u32, i) *% 0x01234567;
        expect(_key_bucket(key, 70000) < 70000 && _key_bucket(key, 65535) < 65535 && _key_bucket(key, 3) < 3);
    }""")

    def test_text(self):
        for kind in ("map", "table"):
            self.passes(kind, """
    mut m := make();
    any_insert(&mut m, word("one"), 1);
    any_insert(&mut m, word("two"), 2);
    match (any_insert(&mut m, word("one"), 3)) {
        .Ok(old) => { match (old) { .Some(n) => { expect(n == 1); }, .None => { expect(false); }, } },
        .Err(_) => { expect(false); },
    }
    any_insert(&mut m, word(""), 4);
    expect(any_len(&m) == 3 && any_has(&m, "one") && any_has(&m, "") && !any_has(&m, "on"));
    buffer: [4]u8 = [116, 119, 111, 33];
    expect(any_has(&m, buffer[..3]) && !any_has(&m, buffer[..]));
    expect(bytes_equal(list_slice(any_key(&m, 1)), "two"));
    match (any_remove(&mut m, "one")) { .Some(n) => { expect(n == 3); }, .None => { expect(false); }, }
    expect(bytes_equal(list_slice(any_key(&m, 0)), "") && !any_has(&m, "one"));""", """
#insert list_new(u8, Counted) as text;
#insert List(u8, Counted) as Text;
#insert list_slice(u8, Counted) as text_bytes;
#impl Key for Text { type Look = []u8; look = text_bytes; hash = bytes_hash; equal = bytes_equal; }
word :: (bytes: []u8) -> Text { mut t := text(); expect(list_append(&mut t, bytes)); return t; }
""", key="Text", value="i32")

    def test_reserve(self):
        self.passes("map", """
    mut m := make();
    expect(any_reserve(&mut m, 0) && atomic_load(calls) == 0 && any_reserve(&mut m, 100) && any_capacity(&m) == 100);
    for (i in 0..100) { expect(put(&mut m, narrow(u32, i), 1) == 7777); }
    expect(atomic_load(calls) == 1);
    // With room to spare, all of the old memory has to be given back.
    mut spare := make();
    put(&mut spare, 1, 1);
    expect(any_capacity(&spare) == 4 && any_reserve(&mut spare, 50) && any_capacity(&spare) == 51 && get(&spare, 1) == 1);
    largest: usize = ~0;
    expect(!any_reserve(&mut m, largest) && !any_reserve(&mut m, largest / 20) && !any_reserve(&mut m, largest / 2));
    expect(any_len(&m) == 100 && any_capacity(&m) == 100 && get(&m, 99) == 1);
    any_clear(&mut m);
    expect(any_capacity(&m) == 100 && put(&mut m, 5, 2) == 7777 && get(&m, 5) == 2 && get(&m, 8) == 9999);""")

    def test_capacity(self):
        """A table of every small size, also zero."""
        for size in (0, 1, 2, 3):
            body = f"mut m := make(); expect(any_capacity(&m) == {size} && cut(&mut m, 1) == 9999);"
            for i in range(5):
                body += f"expect(put(&mut m, {i}, {i}) == {7777 if i < size else 8888});"
            for i in range(5):
                body += f"expect(get(&m, {i}) == {i if i < size else 9999});"
            self.passes("table", body, capacity=size)

    def test_clear(self):
        """Nothing is left in the buckets."""
        for kind in ("map", "table"):
            self.passes(kind, """
    mut m := three();
    for (round in 0..5) {
        any_clear(&mut m);
        expect(any_len(&m) == 0);
        for (i in 0..4) { expect(get(&m, narrow(u32, i)) == 9999); }
        for (i in 0..4) { expect(put(&mut m, 3 - narrow(u32, i), 1) == 7777); }
        for (i in 0..4) { expect(entry(&m, narrow(usize, i), 3 - narrow(u32, i), 1)); }
        expect(cut(&mut m, 2) == 1 && get(&m, 2) == 9999 && get(&m, 0) == 1);
    }""")

    def test_storage(self):
        """A map in a pool slot, and both in protected state."""
        self.passes("map", """
    mut m := lines();
    mut n: u32 = 0;
    while (add(&mut m, n)) { n += 1; }
    expect(n == 10 && map_len(&m) == 10 && map_has(&m, 9) && !map_has(&m, 10));
    critical { kept = .Some(lines()); }
    critical { match (&mut kept) { .Some(k) => { expect(add(k, 3)); }, .None => { expect(false); }, } }
    critical { kept = .None; }
    critical { table_insert(&mut ports, 80, 1); expect(table_has(&ports, 80)); }""", """
Slot :: struct { bytes: [50]u32; }
#run { #insert pool("Slots", "Slot", 2); }
#insert map_new(u32, u32, Slots) as lines;
#protected kept: Option(Map(u32, u32, Slots)) = .None;
#insert table_new(u16, u8, 8) as no_ports;
#protected ports: Table(u16, u8, 8) = #run no_ports();
add :: (m: &mut Map(u32, u32, Slots), key: u32) -> bool {
    match (map_insert(m, key, key)) { .Ok(_) => { return true; }, .Err(_) => { return false; }, }
}""")

    def test_bounds(self):
        for kind in ("map", "table"):
            for call in ("any_key(&m, 3)", "any_value(&m, 3)", "any_value_mut(&mut m, 3)"):
                source = program(kind) + f"#test check :: () {{ mut m := three(); {call}; }}".replace("any_", kind + "_")
                result = self.invoke(source, "test", code=1)
                self.assertIn(kind + " position out of bounds", result.stderr + result.stdout, call)

    def test_errors(self):
        for kind in ("map", "table"):
            for body, reason in [("v := any_value(&*m, 0); put(m, 1, 2); v.id;", "active borrow"),
                                 ("k := any_key(&*m, 0); cut(m, 1); k.id;", "active borrow"),
                                 ("v := any_value_mut(&mut *m, 0); get(&*m, 1); v.id = 1;", "active borrow"),
                                 ("m.used = 4;", "opaque"),
                                 ("any_key(&*m, 0).id = 4;", "")]:
                source = program(kind) + ("f :: (m: &mut Any) {" + body + "}").replace("any_", kind + "_")
                with self.subTest(kind=kind, body=body):
                    self.assertIn(reason, self.invoke(source, "check", code=1).stderr)
        source = HEAD + "Plain :: struct { x: u32; } #insert map_new(Plain, u32, Counted) as plain;"
        self.assertIn("Key", self.invoke(source, "check", code=1).stderr)

    def test_code(self):
        """A search has one multiplication and no division, and calls nothing for the firmware sizes."""
        source = f'#import "{std}/table.alloy";' + """
#insert Table(u32, u32, 10) as T;
#export find :: (p: *void, key: u32) -> bool { return table_has(#unsafe &*cast(*T, p), key); }
"""
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "a.o"
            for target in targets:
                subprocess.run([compiler, "object", "-Os", "--target=" + target, "-", obj], input=source, text=True, check=True, timeout=60)
                names = subprocess.check_output(["llvm-nm", "-u", obj], text=True)
                self.assertEqual(names.split(), [], target)


unittest.main()
