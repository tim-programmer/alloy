"""Runtime cleanup order, static safety and freestanding code generation."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
tests = Path(__file__).resolve().parent
example = tests.parent / "examples/drop.alloy"
fixture = tests / "drop.alloy"


def run(*args, source=None, error=None):
    p = subprocess.run([compiler, *args], input=source, text=True,
                       capture_output=True, timeout=30)
    if error:
        assert p.returncode == 1 and error in p.stderr, (source, p)
    else:
        assert p.returncode == 0, p
    return p.stdout


assert "PASS releases_on_both_paths" in run("test", example)
assert "15 passed" in run("test", fixture)
record = "Token :: struct { n:u32; } "
impl = "#impl Drop for Token { drop = release; } "
release = "release :: (t:&mut Token) {} "
good = record + impl + release
for src, reason in [
    (record + impl, "safe Alloy function"),
    (record + impl + "#unsafe " + release, "safe Alloy function"),
    (record + impl + '#foreign "C" { release :: (t:&mut Token); }', "safe Alloy function"),
    (record + impl + "release :: (t:&Token) {}", "expected drop function"),
    (record + impl + "release :: (t:&mut Token) -> int { return 1; }", "returning void"),
    (good + impl, "duplicate trait implementation"),
    (record + "#impl Drop for Token {}", "missing trait method"),
    ("#impl Drop for int { drop = release; }", "struct defined in this module"),
    (good + "bad :: (t:&mut Token) { release(t); }", "called automatically"),
    (good + "bad :: (t:&mut Token) { defer release(t); }", "called automatically"),
    (good + "#trait Manual { run :: (v:&mut Self); } #impl Manual for Token { run=release; }",
     "cannot implement other traits"),
    (good + "bad := [Token.{1}];", "module storage"),
    (good + "bad :: () { t:=Token.{1}; a:=t; b:=t; }", "moved value"),
    (good + "bad :: () { mut t:=Token.{1}; p:=&t; t=Token.{2}; p.n; }", "active borrow"),
    (good + "bad :: (a:&mut Token, t:Token) { b:=#exchange(a, t); t.n; }", "moved value"),
    (good + "bad :: (a:&Token, t:Token) { b:=#exchange(a, t); }", "requires an exclusive reference"),
    (good + "bad :: (a:&mut Token) { b:=#exchange(a, 3); }", "expected Token, found i32"),
    (good + "same :: (a:&Token) -> Token { return Token.{a.n}; }"
     "bad :: () { mut a:=Token.{1}; b:=#exchange(&mut a, same(&a)); }", "active borrow"),
    (good + "bad :: () { mut a:=Token.{1}; p:=&a; b:=#exchange(&mut a, Token.{2}); p.n; }", "active borrow"),
    ("bad :: (a:&mut &u32, v:&u32) { #exchange(a, v); }", "#exchange cannot replace a borrow"),
    ("f :: () -> u32 { mut a: u32=1; return #exchange(&mut a, 2); } X :: #run f();", "requires runtime"),
    (good + "bad :: (t:Token) { a:[2]Option(Token)=[.Some(t); 2]; }", "array repetition needs"),
    (good + "bad :: (t:Token) -> &u32 { return &t.n; }", "reference input"),
    ("View :: struct { x:&int; } #impl Drop for View { drop=cleanup; }"
     "cleanup :: (v:&mut View) {} bad :: () { mut x:=0; view:=View.{&x}; x+=1; }",
     "active borrow"),
]:
    run("check", "-", source=src, error=reason)

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "lib.alloy").write_text(record)
    (root / "main.alloy").write_text('#import "lib.alloy";' + impl + release)
    run("check", root / "main.alloy", error="struct defined in this module")
    # Run the same control flow in optimized native code, independent of lli.
    program = fixture.read_text() + """
    main :: () -> int {
        branch(false);
        if (atomic_exchange(history, 0) != 321) { return 1; }
        replace(true);
        if (atomic_exchange(history, 0) != 123) { return 2; }
        large();
        if (atomic_exchange(history, 0) != 21234) { return 3; }
        partial(false);
        if (atomic_exchange(history, 0) != 21) { return 4; }
        return 0;
    }
    """
    run("build", "-O2", "-", root / "app", source=program)
    subprocess.run([root / "app"], check=True, timeout=10)
    for target in ("thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "riscv32-unknown-elf"):
        obj = root / "app.o"
        # RV32IM lacks the atomic instructions used by the event recorder.
        src = good + "use :: (t:Token) {}" if target.startswith("riscv") else fixture.read_text()
        run("object", "-Oz", "-g", "--target=" + target, "-", obj, source=src)
        assert not subprocess.check_output(["llvm-nm", "-u", obj])
        subprocess.run(["llvm-dwarfdump", "--verify", obj], check=True,
                       stdout=subprocess.DEVNULL)
