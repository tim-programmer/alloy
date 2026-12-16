"""Raw memory, unsafe trait methods and Drop for generic structs."""
import re
import subprocess
import sys
import unittest

compiler = sys.argv.pop(1)
token = """
Token :: struct { id: u32; }
#shared dropped: u32 = 0;
token_drop :: (t: &mut Token) { _ := atomic_add(dropped, t.id); }
#impl Drop for Token { drop = token_drop; }
"""
box = """
#generic(T: type) Box :: struct { item: T; }
#shared freed: u32 = 0;
#generic(T: type) box_drop :: (b: &mut Box(T)) { _ := atomic_add(freed, 1); }
#impl Drop for Box { drop = box_drop; }
"""
place = "#trait Place { #unsafe put :: (x: u32) -> u32; } Here :: struct {} "


class Memory(unittest.TestCase):
    def invoke(self, source, mode="check", error=None, options=()):
        result = subprocess.run([compiler, mode, *options, "-"], input=source, text=True, capture_output=True,
                                timeout=20)
        self.assertEqual(result.returncode, int(error is not None), (source, result))
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def passes(self, source):
        self.assertIn(" 0 failed", self.invoke(source, "test"))

    def test_errors(self):
        for param, body, error in [
            ("p: *u32", "cast(*u8, p);", "cast requires #unsafe"),
            ("p: *u32", "#unsafe cast(*mut u32, p);", "cast cannot make read-only memory writable"),
            ("p: &u32", "#unsafe cast(*mut u32, p);", "cast cannot make read-only memory writable"),
            ("p: u32", "#unsafe cast(*u32, p);", "cast makes a raw pointer from"),
            ("p: *u32", "#unsafe cast(&u32, p);", "cast makes a raw pointer from"),
            ("p: *()", "#unsafe cast(*void, p);", "cast cannot convert function pointers"),
            ("p: *void", "#unsafe cast(*(), p);", "cast cannot convert function pointers"),
            ("p: *u32", "load(p);", "load requires #unsafe"),
            ("p: *u32", "#unsafe load(p, p);", "load takes a pointer"),
            ("p: u32", "#unsafe load(p);", "expected pointer or reference"),
            ("p: *void", "#unsafe load(p);", "load requires a pointer to data"),
            ("p: *()", "#unsafe load(p);", "load requires a pointer to data"),
            ("p: *View", "#unsafe load(p);", "load and store cannot move a borrow"),
            ("p: *mut u32", "store(p, 1);", "store requires #unsafe"),
            ("p: *mut u32", "#unsafe store(p);", "store takes a pointer and a value"),
            ("p: *mut u32", "#unsafe store(p, true);", "expected u32, found bool"),
            ("p: *u32", "#unsafe store(p, 1);", "store requires writable memory"),
            ("p: *mut Token, t: Token", "#unsafe store(p, t); t.id;", "use of moved value"),
            ("t: &mut Token", "u := &mut *t; p := #unsafe cast(*mut u8, &mut *t); u.id = 1;", "active borrow"),
            ("t: &mut Token", "u := &mut *t; #unsafe load(&mut *t); u.id = 1;", "active borrow"),
            # Otherwise `u` could see the value after its new owner destroyed it.
            ("t: &mut Token", "u := &*t; #unsafe load(&mut *t); u.id;", "active borrow"),
            ("t: &Token", "#unsafe load(t);", "load moves this value out, which requires an exclusive reference"),
            ("t: &Option(u8)", "#unsafe load(t);", "load moves this value out, which requires an exclusive reference"),
            ("t: &[2]u8", "#unsafe load(t);", "load moves this value out, which requires an exclusive reference"),
        ]:
            with self.subTest(body=body):
                self.invoke(token + "View :: struct { data: []u8; }\nf :: (" + param + ") { " + body + " }", error=error)
        for name in ("cast", "load", "store"):
            self.invoke(name + " :: () {}", error=f"'{name}' is a builtin")
            self.invoke("#generic(T: type) f :: (x: T) {} #insert f(u8) as " + name + ";", error=f"'{name}' is a builtin")
        self.invoke("f :: () -> u32 { mut x: u32 = 1; return #unsafe load(&x); } X: u32 : #run f();",
                    error="unsupported or unsafe #run expression")
        # A C header cannot know that the names are taken, and locals can have them.
        self.invoke('#foreign "C" { load :: (); } f :: (store: u32) -> u32 { cast := store; return cast; }')

    def test_moves(self):
        """Nothing is destroyed in the memory, and a loaded value has one owner."""
        self.passes(token + """
go :: () -> u32 {
    mut a := [Token.{1}, Token.{10}];
    x := #unsafe load(&mut a[0]);
    #unsafe store(&mut a[0], Token.{100});
    id := #unsafe load(&mut a[1]).id;
    #unsafe store(&mut a[1], Token.{1000});
    return x.id + id;
}
#test t :: () { #assert(go() == 11); #assert(atomic_load(dropped) == 1111); }""")
        # The new value can be made from the old one, also when it is large.
        self.passes("""
Big :: struct { items: [40]u32; }
turn :: (b: Big) -> Big { mut r := b; first := r.items[0]; r.items[0] = r.items[39]; r.items[39] = first; return r; }
#test t :: () {
    mut b := Big.{[7; 40]};
    b.items[0] = 1;
    p := #unsafe cast(*mut Big, &mut b);
    #unsafe store(p, turn(load(p)));
    #assert(b.items[0] == 7 && b.items[39] == 1 && b.items[20] == 7);
}""")
        # A cast keeps the address and takes references too.
        self.passes("""
#test t :: () {
    mut x: u32 = 0x01020304;
    p := #unsafe cast(*u8, &x);
    #assert((#unsafe *p) == 4 && (#unsafe p[0..4])[3] == 1);
    #unsafe store(cast(*mut u32, &mut x), 5);
    #assert(x == 5);
}""")

    def test_code(self):
        """On a device a store is a plain store, and a cast is nothing."""
        source = token + """
#export put :: (p: *mut void, id: u32) { #unsafe store(cast(*mut Token, p), Token.{id}); }
#export assign :: (p: *mut void, id: u32) { #unsafe { *cast(*mut Token, p) = Token.{id}; } }
"""
        for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi"):
            code = self.invoke(source, "ir", options=["--target=" + target])
            body = {m[1]: m[2] for m in re.finditer(r"define \w* ?void @(put|assign)\((.*?)\n}", code, re.S)}
            self.assertNotIn("alloy.drop", body["put"])
            self.assertIn("alloy.drop", body["assign"])

    def test_unsafe_methods(self):
        self.passes(place + """#unsafe put :: (x: u32) -> u32 { return x + 1; } #impl Place for Here { put = put; }
#generic(T: Place) go :: (t: &T) -> u32 { return #unsafe T.put(3); }
#test t :: () { h := Here.{}; #assert(go(&h) == 4); }""")
        # A default method is unsafe too.
        default = "#trait Place { #unsafe put :: (x: u32) -> u32 { return x + 1; } } Here :: struct {} #impl Place for Here {}"
        self.passes(default + """#generic(T: Place) go :: (t: &T) -> u32 { return #unsafe T.put(3); }
#test t :: () { h := Here.{}; #assert(go(&h) == 4); }""")
        call = "#generic(T: Place) go :: (t: &T) -> u32 { return T.put(3); } f :: (h: &Here) { go(h); }"
        self.invoke(default + call, error="call requires #unsafe")
        impl = "put :: (x: u32) -> u32 { return x; } #impl Place for Here { put = put; }"
        self.invoke(place + impl, error="trait method requires an #unsafe Alloy function")
        self.invoke(place.replace("#unsafe ", "") + "#unsafe " + impl, error="trait method requires a safe Alloy function")
        self.invoke(place + '#foreign "C" { put :: (x: u32) -> u32; } #impl Place for Here { put = put; }',
                    error="trait method requires an #unsafe Alloy function")
        self.invoke("#trait Place { #unsafe put :: (p: &Self); } f :: (p: &dyn Place) {}",
                    error="unknown or non-object-safe trait")

    def test_generic_drop(self):
        self.passes(box + """
#insert Box(u64) as Named;
go :: () { a := Box(u32).{1}; b := Box(Box(u8)).{Box(u8).{2}}; c := Named.{3}; d: Option(Box(bool)) = .None; }
#test t :: () { go(); #assert(atomic_load(freed) == 4); }""")
        # An instance that only a generic function creates has one as well.
        self.passes(box + """
#generic(T: type) wrap :: (x: T) -> u32 { b := Box(T).{x}; return atomic_load(freed); }
#test t :: () { x: u16 = 1; #assert(wrap(x) == 0 && wrap(true) == 1 && atomic_load(freed) == 2); }""")
        called = "drop functions are called automatically"
        self.invoke(box + "f :: (b: &mut Box(u8)) { box_drop(b); }", error=called)
        self.invoke(box + "#insert box_drop(u8) as again;", error=called)
        self.invoke(box + "f :: (b: Box(u8)) { b; } g :: (b: Box(u8)) { f(b); f(b); }", error="use of moved value")
        self.invoke(box + "#insert Box(u64) as Named; d :: (b: &mut Named) {} #impl Drop for Named { drop = d; }",
                    error="duplicate trait implementation")
        same = "Drop for a generic struct requires a safe generic function with the same parameters"
        struct = "#generic(T: type) Box :: struct { item: T; } #impl Drop for Box { drop = d; } f :: (b: &Box(u8)) {} "
        self.invoke(struct + "d :: (b: &mut u8) {}", error=same)
        self.invoke(struct + "#generic(T: type, N: usize) d :: (b: &mut Box(T)) {}", error=same)
        self.invoke(struct + "#generic(T: type) d :: (b: &Box(T)) {}", error="expected drop function (&mut Box(u8))")
        self.invoke(place + struct + "#generic(T: Place) d :: (b: &mut Box(T)) {}", error="type does not implement 'Place'")
        self.invoke(struct + "#generic(T: type) #unsafe d :: (b: &mut Box(T)) {}", error=same)

    def test_unsafe_generics(self):
        get = "#generic(T: type) #unsafe get :: (p: *T) -> T { return #unsafe load(p); }\n"
        self.passes(get + """#insert get(u8) as get_byte;
#test t :: () { x: u32 = 7; y: u8 = 9; #assert((#unsafe get(cast(*u32, &x))) == 7 && (#unsafe get_byte(cast(*u8, &y))) == 9); }""")
        self.invoke(get + "f :: (p: *u32) -> u32 { return get(p); }", error="call requires #unsafe")
        self.invoke(get + "#insert get(u8) as g; f :: (p: *u8) -> u8 { return g(p); }", error="call requires #unsafe")
        # The body needs its own marks, as in other unsafe functions.
        self.invoke("#generic(T: type) #unsafe get :: (p: *T) -> T { return load(p); } f :: (p: *u8) { #unsafe get(p); }",
                    error="load requires #unsafe")
        self.invoke("#generic(T: type) #unsafe S :: struct { x: T; }", error="expected '('")
        text = "#generic(T: type)\n#unsafe f :: (x: T) {}\n"
        self.assertEqual(self.invoke(text, "fmt"), text)

    def test_null_in_run(self):
        self.passes("""
P :: struct { at: *mut u32; n: u32; }
make :: () -> P { p := P.{null, 3}; if (p.at == null) { return p; } return P.{null, 4}; }
#unsafe some :: () -> Option(*mut u32) { return .Some(null); }
G : P : #run make();
#protected state: P = #run make();
#protected option: Option(*mut u32) = #run #unsafe some();
#test t :: () {
    #assert(G.n == 3 && G.at == null);
    critical {
        #assert(state.at == null && state.n == 3);
        match (&option) { .Some(p) => { #assert(*p == null); }, .None => { #assert(false); }, }
    }
}""")


unittest.main()
