"""Boxes of std/heap.alloy with the allocator for the host and others."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
std = Path(__file__).resolve().parents[1] / "std"
targets = ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf")

# Adds up what is allocated and released, so sizes and alignments have to match.
# `left` limits how many allocations succeed.
COUNTED = f'#import "{std.as_posix()}/heap_host.alloy";' + """
Counted :: struct {}
#shared bytes: u32 = 0;
#shared aligns: u32 = 0;
#shared live: u32 = 0;
#shared left: u32 = 1000000;
#impl Allocator for Counted { allocate = take; resize = change; release = give; }
take :: (size: usize, align: usize) -> *mut void {
    if (atomic_load(left) == 0) { return null; }
    atomic_add(left, 0 -% 1);
    atomic_add(bytes, narrow(u32, size));
    atomic_add(aligns, narrow(u32, align));
    atomic_add(live, 1);
    return host_allocate(size, align);
}
#unsafe change :: (memory: *mut void, old: usize, size: usize, align: usize) -> *mut void {
    return #unsafe host_resize(memory, old, size, align);
}
#unsafe give :: (memory: *mut void, size: usize, align: usize) {
    atomic_add(bytes, 0 -% narrow(u32, size));
    atomic_add(aligns, 0 -% narrow(u32, align));
    atomic_add(live, 0 -% 1);
    #unsafe host_release(memory, size, align);
}
clean :: () -> bool { return atomic_load(bytes) == 0 && atomic_load(aligns) == 0 && atomic_load(live) == 0; }

expect :: (ok: bool) { if (!ok) { #trap("wrong"); } }

Token :: struct { id: u32; }
#shared dropped: u32 = 0;
token_drop :: (t: &mut Token) { atomic_add(dropped, t.id); }
#impl Drop for Token { drop = token_drop; }
#insert box_new(Token, Counted) as new_token;
token :: (id: u32) -> Box(Token, Counted) {
    match (new_token(Token.{id})) { .Ok(b) => { return b; }, .Err(_) => { #trap("no memory"); }, }
}
"""


class Heap(unittest.TestCase):
    def invoke(self, source, *args, code=0):
        result = subprocess.run([compiler, *args, "-"], input=COUNTED + source, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (source, result))
        return result

    def passes(self, body, head=""):
        source = head + "#test check :: () {" + body + "}"
        self.assertIn("1 passed, 0 failed", self.invoke(source, "test").stdout)
        # The counters need atomic words, which RV32IM lacks.
        for target in targets[:2]:
            self.invoke(source, "ir", "--target=" + target)

    def rejects(self, body, reason):
        self.assertIn(reason, self.invoke("f :: (b: Box(Token, Counted)) {" + body + "}", "check", code=1).stderr)

    def test_end_of_life(self):
        self.passes("go(); #assert(clean() && atomic_load(dropped) == 111);", """
go :: () {
    a := token(1);
    expect(atomic_load(live) == 1 && atomic_load(bytes) == 4 && atomic_load(aligns) == 4 && box_get(&a).id == 1);
    moved := a;
    mut b := token(10);
    b = token(100);
    expect(atomic_load(dropped) == 10 && atomic_load(live) == 2 && box_get(&moved).id == 1);
}""")

    def test_access(self):
        self.passes("go(); #assert(clean() && atomic_load(dropped) == 33);", """
go :: () {
    mut b := token(1);
    box_get_mut(&mut b).id += 1;
    expect(box_get(&b).id == 2);
    old := #exchange(box_get_mut(&mut b), Token.{30});
    expect(old.id == 2);
    box_get_mut(&mut b).id += 1;
}""")

    def test_take(self):
        """The value has one owner afterwards, and the memory is already free."""
        self.passes("go(); #assert(clean() && atomic_load(dropped) == 7);", """
go :: () {
    t := box_take(token(7));
    expect(clean() && atomic_load(dropped) == 0 && t.id == 7);
}""")

    def test_no_memory(self):
        self.passes("""
    atomic_store(left, 0);
    match (new_token(Token.{5})) { .Ok(_) => { #assert(false); }, .Err(t) => { #assert(t.id == 5 && atomic_load(dropped) == 0); }, }
    #assert(clean() && atomic_load(dropped) == 5);""")

    def test_early_return(self):
        self.passes("go(); #assert(clean() && atomic_load(dropped) == 3);", """
go :: () -> Result(u32, Token) {
    a := token(1);
    atomic_store(left, 0);
    b := new_token(Token.{2})?;
    #trap("has no memory");
}""")

    def test_types(self):
        """Values without size, large ones, and boxes of boxes."""
        self.passes("go(); #assert(clean() && atomic_load(dropped) == 4);", """
Nothing :: struct {}
Big :: struct { words: [100]u64; }
#insert box_new(Nothing, Counted) as new_nothing;
#insert box_new(Big, Counted) as new_big;
#insert box_new(Box(Token, Counted), Counted) as new_outer;
go :: () {
    match (new_nothing(Nothing.{})) { .Ok(_) => { expect(atomic_load(live) == 1 && atomic_load(bytes) == 0); }, .Err(_) => { expect(false); }, }
    match (new_big(Big.{[3; 100]})) { .Ok(b) => { expect(box_get(&b).words[99] == 3 && box_take(b).words[0] == 3); }, .Err(_) => { expect(false); }, }
    match (new_outer(token(4))) { .Ok(b) => { expect(box_get(box_get(&b)).id == 4 && atomic_load(live) == 2); }, .Err(_) => { expect(false); }, }
}""")

    def test_long_list(self):
        """Taking the nodes in a loop destroys a list of any length."""
        self.passes("go(); #assert(clean());", """
Node :: struct { id: u32; next: Option(Box(Node, Counted)); }
#insert box_new(Node, Counted) as new_node;
go :: () {
    mut list: Option(Box(Node, Counted)) = .None;
    mut sum: u64 = 0;
    for (i in 0..300000) {
        match (new_node(Node.{narrow(u32, i), list})) { .Ok(b) => { list = .Some(b); }, .Err(_) => { #trap("no memory"); }, }
    }
    mut going := true;
    while (going) {
        match (#exchange(&mut list, .None)) {
            .Some(b) => { mut node := box_take(b); sum += widen(u64, node.id); list = #exchange(&mut node.next, .None); },
            .None => { going = false; },
        }
    }
    expect(sum == 44999850000);
}""")

    def test_host(self):
        self.passes("""
    #assert(host_allocate(8, 64) == null);
    #unsafe {
        p := host_allocate(0, 1);
        #assert(p != null);
        q := cast(*mut u32, host_resize(p, 0, 8, 4));
        #assert(q != null);
        store(q, 5);
        // Large enough that writing to the end stops the program if it is not there.
        r := cast(*mut u32, host_resize(cast(*mut void, q), 8, 64000000, 4));
        #assert(r != null && load(r) == 5);
        (*cast(*mut [16000000]u32, r))[15999999] = 6;
        s := host_resize(cast(*mut void, r), 64000000, 0, 4);
        #assert(s != null);
        host_release(s, 0, 4);
    }""")

    def test_errors(self):
        self.rejects("c := b; box_get(&b);", "use of moved value")
        self.rejects("t := box_take(b); box_get(&b);", "use of moved value")
        self.rejects("t := box_get(&b); c := b; t.id;", "active borrow")
        self.rejects("t := box_get(&b); box_take(b); t.id;", "active borrow")
        self.rejects("mut c := b; t := box_get(&c); box_get_mut(&mut c).id = 1; t.id;", "active borrow")
        self.rejects("box_get_mut(&mut b).id = 1;", "immutable")
        self.rejects("b.item;", "opaque")
        self.rejects("box_drop(&mut b);", "drop functions are called automatically")
        result = self.invoke("Other :: struct {} f :: (b: Box(u8, Other)) {}", "check", code=1)
        self.assertIn("Allocator", result.stderr)

    def test_firmware(self):
        """Only the file with Host refers to the C heap, in unoptimized code even when unused."""
        with tempfile.TemporaryDirectory() as tmp:
            for name, wanted in (("heap", False), ("heap_host", True)):
                source = f'#import "{std.as_posix()}/{name}.alloy"; #export f :: () {{}}'
                for target in targets:
                    obj = Path(tmp) / "a.o"
                    subprocess.run([compiler, "object", "-O0", "--target=" + target, "-", obj], input=source, text=True,
                                   check=True, timeout=60)
                    symbols = subprocess.check_output(["llvm-nm", "-u", obj], text=True)
                    self.assertEqual("malloc" in symbols, wanted, (name, target, symbols))

    def test_cost(self):
        """The optimizer removes a box that nothing needs."""
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "a.o"
            source = f'#import "{std.as_posix()}/heap_host.alloy"; #insert box_new(u64, Host) as new; ' \
                "#export f :: (x: u64) -> u64 { match (new(x)) { .Ok(b) => { return box_take(b); }, .Err(v) => { return v; }, } }"
            subprocess.run([compiler, "object", "-O2", "-", obj], input=source, text=True, check=True, timeout=60)
            self.assertNotIn("malloc", subprocess.check_output(["llvm-nm", "-u", obj], text=True))


POOL = f'#import "{std.as_posix()}/heap_pool.alloy";' + """
Token :: struct { id: u32; }
#shared dropped: u32 = 0;
token_drop :: (t: &mut Token) { atomic_add(dropped, t.id); }
#impl Drop for Token { drop = token_drop; }
#run { #insert pool("Tokens", "Token", 3); }
#insert box_new(Token, Tokens) as new_token;
token :: (id: u32) -> Box(Token, Tokens) {
    match (new_token(Token.{id})) { .Ok(b) => { return b; }, .Err(_) => { #trap("no memory"); }, }
}
full :: () -> bool { match (new_token(Token.{0})) { .Ok(_) => { return false; }, .Err(_) => { return true; }, } }
peak :: () -> usize { critical { return pool_peak(&tokens_pool); } }
"""


class Pool(unittest.TestCase):
    def invoke(self, source, *args, code=0):
        result = subprocess.run([compiler, *args, "-"], input=POOL + source, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (source, result))
        return result

    def passes(self, source, count=1):
        self.assertIn(f"{count} passed, 0 failed", self.invoke(source, "test").stdout)
        for target in targets[:2]:
            self.invoke(source, "ir", "--target=" + target)

    def rejects(self, source, reason):
        self.assertIn(reason, self.invoke(source, "check", code=1).stderr)

    def test_slots(self):
        """Slots are reused in any order, and no two boxes share one."""
        self.passes("""
#test check :: () {
    #assert(peak() == 0);
    for (round in 0..4) {
        mut a := token(1);
        b := token(2);
        mut c := token(3);
        #assert(full() && peak() == 3);
        a = c;
        d := token(4);
        #assert(full() && box_get(&a).id == 3 && box_get(&b).id == 2 && box_get(&d).id == 4);
        box_take(b);
        e := token(5);
        #assert(box_get(&a).id == 3 && box_get(&d).id == 4 && box_get(&e).id == 5);
    }
    // Three rejected tokens have the number zero.
    #assert(atomic_load(dropped) == 60 && peak() == 3 && !full());
    critical { #assert(pool_capacity(&tokens_pool) == 3); }
}""")

    def test_types(self):
        """Small, large and recursive values, and the largest alignment."""
        self.passes("""
Nothing :: struct {}
Big :: struct { words: [4]u64; byte: u8; }
Node :: struct { id: u8; next: Option(Box(Node, Nodes)); }
#run {
    #insert pool("Bytes", "u8", 5);
    #insert pool("Nothings", "Nothing", 2);
    #insert pool("Bigs", "Big", 2);
    #insert pool("Nodes", "Node", 4);
    #insert pool("None_", "u8", 0);
}
#insert box_new(u8, Bytes) as new_byte;
#insert box_new(Nothing, Nothings) as new_nothing;
#insert box_new(Big, Bigs) as new_big;
#insert box_new(Node, Nodes) as new_node;
#insert box_new(u8, None_) as new_none;
byte :: (x: u8) -> Box(u8, Bytes) { match (new_byte(x)) { .Ok(b) => { return b; }, .Err(_) => { #trap("full"); }, } }
big :: (x: u64) -> Box(Big, Bigs) { match (new_big(Big.{[x, x, x, x], 7})) { .Ok(b) => { return b; }, .Err(_) => { #trap("full"); }, } }
#test bytes :: () {
    a := byte(1); b := byte(2); c := byte(3); d := byte(4); e := byte(5);
    #assert(*box_get(&a) == 1 && *box_get(&b) == 2 && *box_get(&c) == 3 && *box_get(&d) == 4 && *box_get(&e) == 5);
}
#test others :: () {
    a := big(1); b := big(2);
    #assert(box_get(&a).words[3] == 1 && box_get(&a).byte == 7 && box_get(&b).words[0] == 2);
    match (new_nothing(Nothing.{})) { .Ok(_) => {}, .Err(_) => { #assert(false); }, }
    match (new_none(1)) { .Ok(_) => { #assert(false); }, .Err(x) => { #assert(x == 1); }, }
}
#test list :: () {
    for (round in 0..3) {
        mut list: Option(Box(Node, Nodes)) = .None;
        for (i in 0..4) {
            match (new_node(Node.{narrow(u8, i), list})) { .Ok(b) => { list = .Some(b); }, .Err(_) => { #trap("full"); }, }
        }
    }
}""", 3)

    def test_interrupts(self):
        """A handler allocates at every point of what the main program does."""
        self.passes("""
#shared kept: u32 = 0;
#interrupt(16) Handler :: () {
    match (new_token(Token.{100})) { .Ok(b) => { atomic_add(kept, box_get(&b).id); }, .Err(_) => { #trap("no memory"); }, }
}
#test check :: () {
    mut delay: u32 = 0;
    mut pending := false;
    while (!pending) {
        simulate_interrupt(Handler, delay);
        delay += 1;
        a := token(1);
        b := token(1);
        #assert(box_get(&a).id == 1 && box_get(&b).id == 1);
        box_take(a);
        c := token(1);
        #assert(box_get(&b).id == 1 && box_get(&c).id == 1);
        simulate_mask(true);
        pending = simulate_pending(Handler);
        simulate_mask(false);
    }
    #assert(delay > 15 && atomic_load(kept) == delay * 100 && peak() == 3);
}""")

    def test_resize(self):
        self.passes("""
#test check :: () {
    p := tokens_pool_allocate(4, 4);
    #assert(p != null && tokens_pool_allocate(100, 4) == null && tokens_pool_allocate(4, 64) == null);
    #unsafe {
        #assert(tokens_pool_resize(p, 4, 0, 4) == p && tokens_pool_resize(p, 4, 8, 4) == p);
        #assert(tokens_pool_resize(p, 4, 100, 4) == null);
        tokens_pool_release(p, 4, 4);
    }
    #assert(tokens_pool_allocate(4, 4) == p && peak() == 1);
}""")

    def test_errors(self):
        # A second pool in place of one in use would hand out its slots again.
        self.rejects("f :: () { critical { tokens_pool = tokens_pool_empty(); } }", "call requires #unsafe")
        self.rejects("f :: () { critical { p := tokens_pool; } }", "cannot move out of protected state")
        self.rejects("f :: () { critical { tokens_pool.fresh = 0; } }", "opaque")
        self.rejects("f :: (p: *mut void) { critical { pool_release(&mut tokens_pool, p); } }", "call requires #unsafe")
        # The destructor of the box uses the pool.
        self.rejects("f :: (b: Box(Token, Tokens)) { critical { p := &mut tokens_pool; box_take(b); pool_peak(&*p); } }",
                     "can reach protected state that is still borrowed")
        self.rejects('#run { #insert pool("a b", "u8", 1); }', "invalid")
        self.rejects('#run { #insert pool("Tokens", "u8", 1); }', "duplicate")
        result = subprocess.run([compiler, "check", "--target=riscv32-unknown-elf", "-"], input=POOL, text=True, capture_output=True)
        self.assertIn("RV32IM", result.stderr)

    def test_code(self):
        """The state starts as zeros, and the operations need no division or check."""
        source = f'#import "{std.as_posix()}/heap_pool.alloy";' + """
Node :: struct { a: u32; b: u32; c: u32; }
#run { #insert pool("Nodes", "Node", 20); }
#export take :: () -> *mut void { return nodes_pool_allocate(12, 4); }
#export #unsafe give :: (p: *mut void) { #unsafe nodes_pool_release(p, 12, 4); }
"""
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "a.o"
            for target in targets[:2]:
                subprocess.run([compiler, "object", "--target=" + target, "-", obj], input=source, text=True, check=True, timeout=60)
                sizes = dict(line.split()[:2] for line in subprocess.check_output(["llvm-size", "-A", obj], text=True).splitlines()
                             if line.startswith("."))
                # A word for each slot, and two for the pool.
                self.assertEqual(int(sizes[".bss"]), 20 * 16 + 8)
                self.assertNotIn(".data", sizes)
                self.assertLessEqual(int(sizes[".text.take"]), 64, target)
                self.assertLessEqual(int(sizes[".text.give"]), 32, target)
                code = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", obj], text=True)
                self.assertNotIn("trap", code)


unittest.main()
