"""The growable list of std/list.alloy: results, ownership, memory and failures."""
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
std = (Path(__file__).resolve().parents[1] / "std").as_posix()
targets = ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi")

# Counts the bytes in use. Allocations of more than `most` bytes fail.
HEAD = f'#import "{std}/heap_host.alloy"; #import "{std}/heap_pool.alloy"; #import "{std}/list.alloy";' + """
Counted :: struct {}
#shared bytes: u32 = 0;
#shared most: u32 = 0xFFFFFFFF;
#shared calls: u32 = 0;
// The sum of the alignments in use, and the last one of a resize.
#shared aligns: u32 = 0;
#shared resized: u32 = 0;
#impl Allocator for Counted { allocate = take; resize = change; release = give; }
fits :: (size: usize) -> bool {
    atomic_add(calls, 1);
    return size <= widen(usize, atomic_load(most));
}
take :: (size: usize, align: usize) -> *mut void {
    if (!fits(size)) { return null; }
    atomic_add(bytes, narrow(u32, size));
    atomic_add(aligns, narrow(u32, align));
    return host_allocate(size, align);
}
#unsafe change :: (memory: *mut void, old: usize, size: usize, align: usize) -> *mut void {
    atomic_store(resized, narrow(u32, align));
    if (!fits(size)) { return null; }
    // Always moves, so that nothing can rely on the old place.
    new := host_allocate(size, align);
    if (new == null) { return null; }
    from := #unsafe cast(*u8, memory)[0..old];
    to := #unsafe cast(*mut u8, new)[mut 0..size];
    for (i in 0..old) { if (i < size) { to[i] = from[i]; } }
    give_old := #unsafe cast(*mut u8, memory)[mut 0..old];
    for (b in &mut give_old[mut ..]) { *b = 0xEE; }
    atomic_add(bytes, narrow(u32, size) -% narrow(u32, old));
    #unsafe host_release(memory, old, align);
    return new;
}
#unsafe give :: (memory: *mut void, size: usize, align: usize) {
    atomic_add(bytes, 0 -% narrow(u32, size));
    atomic_add(aligns, 0 -% narrow(u32, align));
    #unsafe host_release(memory, size, align);
}
expect :: (ok: bool) { if (!ok) { #trap("wrong"); } }

Token :: struct { id: u32; }
#shared dropped: u32 = 0;
#shared trace: u32 = 0;
token_drop :: (t: &mut Token) { atomic_add(dropped, 1); atomic_store(trace, atomic_load(trace) *% 10 +% t.id); }
#impl Drop for Token { drop = token_drop; }
#insert list_new(Token, Counted) as tokens;
#insert list_new(u32, Counted) as numbers;
#insert list_new(u8, Counted) as text;
push :: (l: &mut List(Token, Counted), id: u32) -> usize {
    match (list_push(l, Token.{id})) { .Ok(n) => { return n; }, .Err(_) => { return 0; }, }
}
insert :: (l: &mut List(Token, Counted), at: usize, id: u32) -> usize {
    match (list_insert(l, at, Token.{id})) { .Ok(n) => { return n; }, .Err(_) => { return 0; }, }
}
pop :: (l: &mut List(Token, Counted)) -> u32 {
    match (list_pop(l)) { .Some(t) => { return t.id; }, .None => { return 9999; }, }
}
three :: () -> List(Token, Counted) { mut l := tokens(); push(&mut l, 1); push(&mut l, 2); push(&mut l, 3); return l; }
"""


class Lists(unittest.TestCase):
    def invoke(self, source, *args, code=0):
        result = subprocess.run([compiler, *args, "-"], input=HEAD + source, text=True, capture_output=True, timeout=120)
        self.assertEqual(result.returncode, code, (source, result))
        return result

    def passes(self, body, head="", firmware=True):
        """The body runs in a function, so all its values are gone afterwards."""
        source = head + "go :: () {" + body + "}\n#test check :: () { go(); #assert(atomic_load(bytes) == 0 && atomic_load(aligns) == 0); }"
        self.assertIn("1 passed, 0 failed", self.invoke(source, "test").stdout)
        for target in targets if firmware else ():
            self.invoke(source, "ir", "--target=" + target)

    def rejects(self, body, reason):
        self.assertIn(reason, self.invoke("f :: (l: &mut List(Token, Counted)) {" + body + "}", "check", code=1).stderr)

    def test_operations(self):
        self.passes("""
    mut l := tokens();
    expect(list_len(&l) == 0 && list_capacity(&l) == 0 && list_slice(&l).len == 0 && list_slice_mut(&mut l).len == 0);
    expect(atomic_load(calls) == 0 && pop(&mut l) == 9999);
    expect(push(&mut l, 1) == 1 && push(&mut l, 2) == 2 && insert(&mut l, 0, 3) == 3 && insert(&mut l, 3, 4) == 4);
    expect(atomic_load(calls) == 1 && list_capacity(&l) == 4 && atomic_load(aligns) == 4);
    expect(insert(&mut l, 2, 5) == 5 && atomic_load(calls) == 2 && atomic_load(resized) == 4);
    expect(list_slice(&l).len == 5 && list_slice_mut(&mut l).len == 5);
    // 3 1 5 2 4
    expect(list_get(&l, 0).id == 3 && list_get(&l, 2).id == 5 && list_get(&l, 4).id == 4);
    list_get_mut(&mut l, 2).id = 6;
    expect(list_remove(&mut l, 2).id == 6 && list_remove(&mut l, 0).id == 3 && list_remove(&mut l, 2).id == 4);
    expect(list_len(&l) == 2 && list_get(&l, 0).id == 1 && pop(&mut l) == 2 && pop(&mut l) == 1 && list_len(&l) == 0);
    expect(list_capacity(&l) == 8 && atomic_load(dropped) == 5);""")

    def test_random(self):
        """Compares with a list in Python, also while some allocations fail."""
        rng = random.Random(5)
        for _ in range(8):
            model, room, gone, limit, body = [], 0, 0, 1 << 30, "mut l := tokens();\n"
            for step in range(120):
                op = rng.choice(("push", "push", "insert", "insert", "pop", "remove", "limit"))
                if op == "limit":
                    most = rng.choice((0, 40, 100, 1000))
                    body += f"atomic_store(most, {most});\n"
                    limit = most // 4
                    continue
                if op in ("push", "insert"):
                    if len(model) == room:
                        wanted = max(4, 2 * room)
                        room = wanted if wanted <= limit else len(model) + 1 if len(model) < limit else room
                    at = len(model) if op == "push" else rng.randrange(len(model) + 1)
                    if len(model) < room:
                        model.insert(at, step)
                        result = len(model)
                    else:
                        gone += 1
                        result = 0
                    call = f"push(&mut l, {step})" if op == "push" else f"insert(&mut l, {at}, {step})"
                    body += f"expect({call} == {result} && list_capacity(&l) == {room});\n"
                elif op == "pop":
                    body += f"expect(pop(&mut l) == {model[-1] if model else 9999});\n"
                    gone += bool(model)
                    model = model[:-1]
                elif model:
                    at = rng.randrange(len(model))
                    body += f"expect(list_remove(&mut l, {at}).id == {model.pop(at)});\n"
                    gone += 1
                body += f"expect(list_len(&l) == {len(model)} && list_slice(&l).len == {len(model)} && atomic_load(dropped) == {gone});\n"
                for i in {0, len(model) // 2, len(model) - 1} if model else ():
                    body += f"expect(list_slice(&l)[{i}].id == {model[i]});\n"
            self.passes(body, firmware=False)

    def test_destruction(self):
        """The last value first, and each one once."""
        for body, trace in [("l := three();", 321), ("_ := three();", 321),
                            ("mut l := three(); list_clear(&mut l); expect(list_capacity(&l) == 4);", 321),
                            ("mut l := three(); l = three(); atomic_store(trace, 9);", 9321),
                            ("mut l := three(); t := list_remove(&mut l, 0); list_clear(&mut l);", 321),
                            ("a := three(); b := a;", 321)]:
            source = "go :: () {" + body + "} #test check :: () { go(); " \
                f"#assert(atomic_load(trace) == {trace} && atomic_load(bytes) == 0); }}"
            self.assertIn("1 passed", self.invoke(source, "test").stdout)

    def test_append(self):
        self.passes("""
    mut l := text();
    expect(list_append(&mut l, "") && atomic_load(calls) == 0);
    expect(list_append(&mut l, "ab") && list_append(&mut l, "cdefghijklm") && list_len(&l) == 13);
    s := list_slice(&l);
    for (i in 0..13) { expect(s[i] == narrow(u8, i) + 97); }
    atomic_store(most, 20);
    expect(!list_append(&mut l, "01234567") && list_len(&l) == 13 && list_append(&mut l, "0123456") && list_len(&l) == 20);
    expect(!list_append(&mut l, "x") && *list_get(&l, 19) == 54);
    all := list_slice_mut(&mut l);
    for (c in &mut all) { *c = 65; }
    expect(*list_get(&l, 0) == 65);""")

    def test_reserve(self):
        self.passes("""
    mut l := numbers();
    expect(list_reserve(&mut l, 0) && list_capacity(&l) == 0);
    expect(list_reserve(&mut l, 100) && list_capacity(&l) == 100 && atomic_load(calls) == 1);
    for (i in 0..100) { list_push(&mut l, narrow(u32, i)); }
    expect(atomic_load(calls) == 1 && list_reserve(&mut l, 0));
    // Sizes that no memory has, also where they do not fit in an integer.
    largest: usize = ~0;
    expect(!list_reserve(&mut l, largest) && !list_reserve(&mut l, largest / 4) && !list_reserve(&mut l, largest / 4 - 90));
    expect(list_len(&l) == 100 && *list_get(&l, 99) == 99 && list_capacity(&l) == 100);""")

    def test_types(self):
        self.passes("""
    mut n := nothings();
    for (_ in 0..10) { list_push(&mut n, Nothing.{}); }
    expect(list_len(&n) == 10 && atomic_load(bytes) == 0);
    mut nested := lists();
    for (_ in 0..6) { list_push(&mut nested, three()); }
    expect(list_get(list_get(&nested, 5), 2).id == 3);
    push(list_get_mut(&mut nested, 0), 7);
    first := list_remove(&mut nested, 0);
    expect(list_len(&first) == 4 && list_len(&nested) == 5);
    mut boxes := boxed();
    match (box(Token.{5})) { .Ok(b) => { list_push(&mut boxes, b); }, .Err(_) => { expect(false); }, }
    expect(box_get(list_get(&boxes, 0)).id == 5);
    mut tree := Tree.{1, trees()};
    list_push(&mut tree.below, Tree.{2, trees()});
    child := list_get_mut(&mut tree.below, 0);
    list_push(&mut child.below, Tree.{3, trees()});
    expect(list_get(&child.below, 0).id == 3);""", """
Nothing :: struct {}
Tree :: struct { id: u64; below: List(Tree, Counted); }
#insert list_new(Nothing, Counted) as nothings;
#insert list_new(List(Token, Counted), Counted) as lists;
#insert box_new(Token, Counted) as box;
#insert list_new(Box(Token, Counted), Counted) as boxed;
#insert list_new(Tree, Counted) as trees;
""")

    def test_pool(self):
        """A list in a slot grows up to its size, and protected state can hold one."""
        self.passes("""
    mut l := lines();
    mut n: usize = 0;
    while (list_append(&mut l, "x")) { n += 1; }
    expect(n >= 30 && n == list_len(&l) && n == list_capacity(&l));
    b := lines();
    critical { expect(pool_peak(&slots_pool) == 1); shared = .Some(lines()); }
    critical { match (&mut shared) { .Some(s) => { expect(list_append(&mut *s, "abc") && list_len(&*s) == 3); }, .None => { expect(false); }, } }
    critical { expect(pool_peak(&slots_pool) == 2); shared = .None; }
    mut c := lines();
    expect(list_append(&mut c, "abc"));""", """
Slot :: struct { bytes: [30]u8; }
#run { #insert pool("Slots", "Slot", 2); }
#insert list_new(u8, Slots) as lines;
#protected shared: Option(List(u8, Slots)) = .None;
""")

    def test_bounds(self):
        for call in ("list_get(&l, 3)", "list_get_mut(&mut l, 3)", "list_remove(&mut l, 3)", "insert(&mut l, 4, 1)"):
            result = self.invoke(f"#test check :: () {{ mut l := three(); {call}; }}", "test", code=1)
            self.assertIn("list index out of bounds", result.stderr + result.stdout, call)

    def test_errors(self):
        self.rejects("t := list_get(&*l, 0); list_push(l, Token.{1}); t.id;", "active borrow")
        self.rejects("s := list_slice(&*l); list_pop(l); s.len;", "active borrow")
        self.rejects("s := list_slice_mut(&mut *l); list_len(&*l); s[0].id = 1;", "active borrow")
        self.rejects("l.used = 4;", "opaque")
        self.rejects('m := list_append(l, [Token.{1}][..]);', "error")
        self.rejects("list_drop(l);", "drop functions are called automatically")
        result = self.invoke("get :: (l: List(Token, Counted)) -> &Token { return list_get(&l, 0); }", "check", code=1)
        self.assertIn("reference return", result.stderr)
        result = self.invoke("#insert list_new([]u8, Counted) as slices; f :: (x: []u8) { mut l := slices(); list_push(&mut l, x); }",
                             "check", code=1)
        self.assertIn("borrow", result.stderr)

    def test_code(self):
        """Loops over a list, and those inside of its functions, check nothing per element."""
        source = f'#import "{std}/heap_host.alloy"; #import "{std}/list.alloy";' + """
#insert list_new(u32, Host) as new;
#export sum :: (p: *void) -> u32 {
    v := list_slice(#unsafe &*cast(*List(u32, Host), p));
    mut s: u32 = 0;
    for (x in &v) { s = s +% *x; }
    return s;
}
#export get :: (p: *void, i: usize) -> u32 { return *list_get(#unsafe &*cast(*List(u32, Host), p), i); }
#export remove :: (p: *mut void, i: usize) -> u32 { return list_remove(#unsafe &mut *cast(*mut List(u32, Host), p), i); }
"""
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "a.o"
            for target in targets:
                subprocess.run([compiler, "object", "-Os", "--target=" + target, "-", obj], input=source, text=True, check=True, timeout=60)
                sizes = dict(line.split()[:2] for line in subprocess.check_output(["llvm-size", "-A", obj], text=True).splitlines()
                             if line.startswith(".text."))
                for name, most in (("sum", 48), ("get", 36), ("remove", 112)):
                    self.assertLessEqual(int(sizes[".text." + name]), most, (target, name))


unittest.main()
