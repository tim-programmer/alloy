from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
sample = Path(__file__).resolve().parents[1] / "examples/traits.alloy"


def invoke(src, mode="check", error=None):
    proc = subprocess.run([compiler, mode, "-"], text=True, input=src,
                          capture_output=True, timeout=10)
    if error:
        assert proc.returncode == 1 and error in proc.stderr, (src, proc)
    else:
        assert proc.returncode == 0, (src, proc)
    return proc.stdout


example = sample.read_text()
assert "PASS static_dispatch" in invoke(example, "test")
ir = invoke(example, "ir")
assert "call i32 @counter_read(" in ir and "call void @counter_reset(" in ir
assert "vtable" not in ir
invoke(example.replace("result :=", "counter_read := 1; result :="), "test")
prefix = "#trait Bump { bump :: (x:Self) -> Self; } "
impl = "#impl Bump for i32 { bump = plus_one; } "
fn = "plus_one :: (n:int) -> int { return n+1; } "
generic = "#generic(T:Bump) apply :: (n:T) -> T { return T.bump(n); } "
insert = "#insert apply(int) as next;"
good = prefix + impl + fn + generic + insert
invoke(insert + generic + impl + fn + prefix + "#assert(next(41)==42);")
invoke(good + """
#generic(T:Bump) Cell :: struct { item:T; }
#insert Cell(i32) as Box;
#assert(size_of(Box)==4);
""")
borrow = """
#trait Pick { get :: (a:&Self,b:&Self) -> &Self from(a); }
#impl Pick for i32 { get = first; }
first :: (x:&i32,y:&i32) -> &i32 from(x) { return x; }
#generic(T:Pick) pick :: (a:&T,b:&T) -> &T from(a) { return T.get(a,b); }
#insert pick(i32) as select_int;
"""
invoke(borrow)
for source, error in [
    (prefix + prefix, "duplicate trait"),
    (prefix + generic + insert, "does not implement"),
    (generic, "unknown trait bound"),
    (prefix + impl + impl.replace("i32", "int"), "duplicate trait implementation"),
    (prefix + "#impl Bump for i32 {}", "missing trait method"),
    (prefix + impl.replace("bump", "other"), "unknown trait method"),
    (prefix + impl.replace(";", "; bump = plus_one;"), "duplicate method"),
    (prefix + impl, "safe Alloy function"),
    (prefix + impl + "#unsafe " + fn, "safe Alloy function"),
    (prefix + impl + '#foreign "C" { plus_one :: (n:i32) -> i32; }', "safe Alloy function"),
    (prefix + impl + fn.replace("int", "u32"), "signature mismatch"),
    (prefix + impl + fn.replace("n:int", "n:&mut int"), "signature mismatch"),
    (good.replace("T.bump(n)", "T.missing(n)"), "method not in trait"),
    (good.replace("T.bump(n)", "T.bump"), "must be called"),
    (good.replace("T:Bump", "T:Bump+Bump"), "duplicate trait bound"),
    (good.replace("T:Bump", "T:Bump+Other") +
     (prefix + impl).replace("Bump", "Other"), "ambiguous method"),
    (borrow.replace("from(a);", "from(b);"), "lifetime origins"),
    (borrow.replace("from(a);", ";"), "ambiguous reference"),
    (borrow + "bad :: () -> &int { n:=0; return select_int(&n,&n); }", "reference"),
    (example.replace("T.reset(device);", "T.reset(device); T.reset(device);"), "moved value"),
    (example.replace("&mut T", "&T"), "expected &mut"),
]:
    invoke(source, error=error)

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "lib.alloy").write_text(prefix + generic)
    source = root / "main.alloy"
    source.write_text('#import "lib.alloy";' + impl + fn + insert)
    for target in ("thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "riscv32-unknown-elf"):
        subprocess.run([compiler, "object", "-g", "-Oz", "--target=" + target,
                        source, root / "app.o"], check=True, timeout=15)
        assert not subprocess.check_output(["llvm-nm", "-u", root / "app.o"])

associated = sample.with_name("associated.alloy").read_text()
assert "PASS inferred_dispatch" in invoke(associated, "test")
invoke(associated.replace("read = sensor_read;", "read = sensor_read; twice = sensor_read;")
       .replace("== 42", "== 21"), "test")
invoke(associated.replace("type Item = u32;", ""), error="missing associated type")
invoke(associated.replace("type Item = u32;", "type Item = f32;"), error="signature mismatch")
invoke(associated.replace("T.Item", "T.Unknown"), error="unknown associated type")
invoke(associated.replace("type Item;", "type Item; type Item;"), error="duplicate associated")
invoke(associated.replace("sample(&s)", "sample(&1)"), error="does not implement")
invoke("#generic(T:type) make :: () -> T {return 0;} f :: () {make();}",
       error="cannot infer")
invoke("""
#generic(T:type,N:usize) length :: (a:&[N]T) -> usize { return N; }
#test size :: () { a := [1,2]; #assert(length(&a)==2); }
""", "test")
