from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[1]
board = repo / "examples/frdm-mcxn947"


def run(*args, error=None):
    p = subprocess.run([compiler, *args], capture_output=True, text=True, timeout=20)
    if error:
        assert p.returncode and error in p.stderr, p
    else:
        assert p.returncode == 0, p
    return p.stdout


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for flag in ["-O0", "-O1", "-O2", "-O3", "-Os", "-Oz"]:
        run("build", flag, repo / "examples/math.alloy", root / "math")
        subprocess.run([root / "math"], check=True, timeout=5)
    run("build", "-O4", error="expected one")
    run("size", "--max-ram=-1", error="byte limit")
    run("size", root / "math", error="ELF32")
    plan = root / "build.alloy"
    plan.write_text(f'''#run {{
        build_flash("{board.as_posix()}/blink.alloy","app","{board.as_posix()}/flash_start.S","{board.as_posix()}/flash.ld");
        build_firmware("{board.as_posix()}/diagnostic.alloy","ram","{board.as_posix()}/startup.S","{board.as_posix()}/ram.ld");
    }}''')
    args = ["project", "--board=frdm-mcxn947", "--size"]
    dest = root / "build/alloy/frdm-mcxn947"
    elf = dest / "app.elf"
    image = dest / "app.bin"
    run(*args, "-O0", plan)
    slow = image.read_bytes()
    result = run(*args, "-Oz", plan)
    data = image.read_bytes()
    assert slow != data
    size = len(data)
    expected = f"image={size}  flash={size}  ram=8 bytes"
    assert expected in result and expected in run("size", f"--max-flash={size}", elf)
    assert "flash=0" in run("size", dest / "ram.elf")
    run("size", "--max-ram=7", elf, error="ram budget exceeded")
    run("size", f"--max-image={size-1}", elf, error="image budget exceeded")
    run(*args, "-O0", "--max-flash=0", plan, error="flash budget exceeded")
    assert image.read_bytes() == data
