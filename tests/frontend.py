"""Black-box tests for the Alloy compiler driver."""
import subprocess
import sys
from pathlib import Path

compiler = sys.argv[1]


def run(source, mode="parse", status=0):
    result = subprocess.run([compiler, mode, "-"], input=source, text=True,
                            capture_output=True, timeout=5)
    assert result.returncode == status, result
    if status:
        assert not result.stdout, result
        return result.stderr
    assert not result.stderr, result
    return result.stdout.strip()


run((Path(__file__).resolve().parents[1] / "examples/demo.alloy").read_text())
assert run("", "ast") == "(module)"
assert run("x := 32.0f; y: int = 12; mut i := 0; mut j: int = 1;", "ast") == (
    "(module (binding x (literal 32.0f)) (binding y (type int) (literal 12)) "
    "(mut i (literal 0)) (mut j (type int) (literal 1)))")
assert run("x :: (a - b - c) + d * e;", "ast") == (
    "(module (constant x (binary + (binary - (binary - (name a) (name b)) "
    "(name c)) (binary * (name d) (name e)))))")
assert run("/*x*/ n:=0xff;//end", "tokens").splitlines() == [
    "6 name n", "7 symbol :=", "9 int 0xff", "13 symbol ;", "19 end"]
run("""
Size: usize : 10;
Packet :: struct { data: [Size]u8; ptr: *mut u8; }
#unsafe read :: (p: *u8) -> u8 { return #unsafe *p; }
f :: (mut p: &mut Packet, s: []u8) {
    if (s[0] != 0 && !false) { p.data[0] = #unsafe read(p.ptr); }
    else { log("empty"); }
    return;
}
""")
for source, message in [
    ("x := 0x;", "invalid numeric"),
    ("x := 1e+;", "invalid numeric"),
    ('x := "bad', "unterminated string"),
    ("/*", "unterminated block"),
    ("x := 1", "expected ';'"),
    ("mut x :: 1;", "expected ':'"),
    ("let x = 1;", "expected ':'"),
    ("f :: () {", "expected '}'"),
    ('#foreign "Rust" {}', 'expected \'"C"\''),
    ("x := " + "-" * 300 + "1;", "nesting limit"),
]:
    assert message in run(source, status=1), source
errors = run("f :: () {\n  x := ;\n  y := ;\n}", status=1)
for line in [2, 3]:
    assert f":{line}:8: error: expected expression" in errors, errors
assert errors.count("^") == 2, errors
