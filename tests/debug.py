"""Check source and variable information in linked host and target code."""
from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
examples = Path(__file__).resolve().parents[1] / "examples"


def run(*args):
    return subprocess.check_output(args, text=True, timeout=30)


def verify(path, *names):
    run("llvm-dwarfdump", "--verify", path)
    info = run("llvm-dwarfdump", "--debug-info", path)
    for name in names:
        assert f'"{name}"' in info, (name, path)


with tempfile.TemporaryDirectory(prefix="debug alloy ") as tmp:
    root = Path(tmp)
    source = root / "main.alloy"
    source.write_text("""Point :: struct { tag: u8; value: i32; }
read :: (p: &Point) -> i32 {
    local := p.value;
    return local;
}
scale :: (x: i32, factor: *i32) -> i32 { return x; }
// Function pointers, as C callbacks have them.
pick :: () -> *(i32, *i32) -> i32 { return &scale; }
main :: () -> i32 {
    point := Point.{3, 0};
    callback := pick();
    if (callback == null) { return 1; }
    return read(&point);
}
""")
    assert "!DICompileUnit" not in run(compiler, "ir", source)
    assert "!DICompileUnit" in run(compiler, "ir", "-g", source)
    run(compiler, "build", "-g", source, root / "app")
    run(root / "app")
    verify(root / "app", "main.alloy", "Point", "tag", "value", "p", "local")
    assert "DW_TAG_subroutine_type" in run("llvm-dwarfdump", "--debug-info", root / "app")
    run(compiler, "object", "-g", source, root / "host.o")
    verify(root / "host.o", "callback", "pick")
    board = examples / "frdm-mcxn947"
    for target in ("thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi", "riscv32-unknown-elf"):
        run(compiler, "object", "-g", "--target=" + target,
            board / "diagnostic.alloy", root / "app.o")
        verify(root / "app.o", "samples", "status", "values", "data", "len")
    target = "thumbv8m.main-none-eabi"
    plan = root / "build.alloy"
    plan.write_text(f'''#run {{
        build_firmware("{board.as_posix()}/diagnostic.alloy", "demo",
                       "{board.as_posix()}/startup.S", "{board.as_posix()}/ram.ld");
    }}''')
    run(compiler, "project", "--target=" + target, "-g", plan)
    image = root / "build/alloy" / target / "demo.elf"
    verify(image, "samples", "firmware", "sum")
    lines = run("llvm-dwarfdump", "--debug-line", image)
    for name in ("diagnostic.alloy", "slices.alloy", "startup.S"):
        assert name in lines, name
