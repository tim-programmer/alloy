"""Compare HAL operations with equivalent direct register accesses.

Compiles static.alloy and direct.alloy for Cortex-M33 with the same flags and
prints HAL/direct code sizes in bytes, the volatile accesses of each operation
and the size of the complete echo firmware. Exits with an error unless every
HAL operation at -O2 makes the same accesses, is no larger and calls nothing.
"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
board = here.parents[1] / "frdm-mcxn947"
target = "--target=thumbv8m.main-none-eabi"
arm = [target, "-mcpu=cortex-m33", "-mfloat-abi=soft"]
operations = ["pulse", "receive", "fault", "write", "step"]


def run(*command, **options):
    # Windows adds .exe only to a name without an extension, such as ld.lld has.
    command = [shutil.which(command[0]) or command[0], *command[1:]]
    return subprocess.run(list(map(str, command)), check=True, capture_output=True,
                          timeout=60, **options).stdout


def functions(obj):
    """Instructions of each function, without addresses."""
    text = run("llvm-objdump", "-d", "-r", "--no-leading-addr", obj).decode()
    out, name = {}, None
    for line in text.splitlines():
        if match := re.match(r"<(.+)>:$", line):
            name = match[1]
            out[name] = []
        elif name and line.strip() and not line.startswith("Disassembly"):
            out[name].append(re.sub(r"\s+", " ", line.strip()))
    return out


def reachable(listing, name):
    """The instructions of a function and of everything it calls."""
    names = [name]
    for caller in names:
        for line in listing[caller]:
            if (match := re.search(r"R_ARM_THM_(?:CALL|JUMP\d+) (\S+)", line)) and match[1] not in names:
                names.append(match[1])
    return [line for name in names for line in listing[name]]


def code_size(lines):
    """Bytes from the encoded halfwords or data words of each line."""
    total = 0
    for line in lines:
        if match := re.match(r"((?:[0-9a-f]{2} ){4}|(?:[0-9a-f]{4} ){1,2})(?!\S*_)", line + " "):
            total += len(match[1].replace(" ", "")) // 2
    return total


def accesses(compiler, source, tmp):
    """Volatile accesses of each function in optimized IR, in order.

    Unrolling is off so that a polling loop lists its accesses once."""
    module = tmp / "module.ll"
    module.write_bytes(run(compiler, "ir", target, source))
    ir = run("clang", *arm, "-O2", "-fno-unroll-loops", "-ffreestanding", "-S", "-emit-llvm", "-x", "ir",
             module, "-o", "-").decode()
    out, name = {}, None
    for line in ir.splitlines():
        if match := re.match(r'define .*@"?([^"(]+)"?\(', line):
            name = match[1]
            out[name] = []
        elif name and (match := re.search(
                r"(load|store) volatile i(\d+)(?: [^,]+)?, ptr inttoptr \(i32 (\d+) to ptr\)", line)):
            out[name].append(f"{match[1]}{match[2]} 0x{int(match[3]):08X}")
        elif name and " volatile " in line:
            out[name].append("other")
    return out


def link(compiler, source, level, tmp):
    """Section sizes of the complete firmware, and its undefined symbols."""
    app, start, elf = tmp / "app.o", tmp / "start.o", tmp / "app.elf"
    run(compiler, "object", level, target, source, app)
    run("clang", *arm, "-c", board / "startup.S", "-o", start)
    run("ld.lld", "-T", board / "ram.ld", "--gc-sections", "--no-undefined", start, app, "-o", elf)
    sizes = {row.split()[0]: int(row.split()[1]) for row in
             run("llvm-size", "-A", elf).decode().splitlines() if row.startswith(".")}
    return sizes, run("llvm-nm", elf).decode()


def compare(compiler, level):
    """Function listings for both variants at one optimization level."""
    with tempfile.TemporaryDirectory() as tmp:
        out = []
        for name in ["static", "direct"]:
            obj = Path(tmp) / "module.o"
            run(compiler, "object", level, target, here / f"{name}.alloy", obj)
            out.append(functions(obj))
        return out


def main():
    compiler = Path(sys.argv[1] if len(sys.argv) > 1 else "build/alloyc").resolve()
    different = False
    for level in ["-O1", "-O2", "-O3", "-Os", "-Oz"]:
        static, direct = compare(compiler, level)
        row = []
        for name in operations:
            a, b = reachable(static, name), reachable(direct, name)
            row.append(f"{name} {code_size(a)}/{code_size(b)}{' identical' if a == b else ''}")
            if level == "-O2":
                different |= code_size(a) > code_size(b) or any("R_ARM_THM_" in line for line in a)
        print(f"{level}  " + "  ".join(row))
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        static, direct = (accesses(compiler, here / f"{n}.alloy", tmp) for n in ["static", "direct"])
        for name in operations:
            same = "same" if static[name] == direct[name] else "DIFFERENT"
            different |= static[name] != direct[name]
            print(f"{name}: {same} volatile accesses: " + ", ".join(static[name]))
            if static[name] != direct[name]:
                print("    direct: " + ", ".join(direct[name]))
        for level in ["-O2", "-Oz"]:
            for name, source in [("HAL", board / "hal_echo.alloy"), ("direct", here / "direct.alloy")]:
                sizes, _ = link(compiler, source, level, tmp)
                print(f"{level} {name} firmware: .text {sizes['.text']}, .bss {sizes.get('.bss', 0)}")
    return int(different)


if __name__ == "__main__":
    sys.exit(main())
