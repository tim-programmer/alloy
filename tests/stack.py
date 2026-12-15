"""Stack bounds from linked firmware, and stack and task storage budgets."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
# Windows adds .exe only to a name without an extension, such as ld.lld has.
LLD = shutil.which("ld.lld") or "ld.lld"
m33 = "thumbv8m.main-none-eabi"
arm = ["--target=" + m33, "-mcpu=cortex-m33", "-mfloat-abi=soft"]
riscv = ["--target=riscv32-unknown-elf", "-march=rv32im", "-mabi=ilp32"]
code = """
typedef unsigned u;
#define F __attribute__((noinline, used))
volatile u sink;
F void leaf(u *p) { sink = *p; }
F u buffer(u n) { u b[10]; b[n] = n; leaf(b); return b[n & 7]; }
F u deep(u n) { u b[20]; b[n] = n; leaf(b); return b[n & 7] + buffer(n) + 1; }
F u dynamic(u n) { u b[n]; b[0] = n; leaf(b); return b[0]; }
F u recursive(u n) { return n ? recursive(n - 1) * recursive(n / 2) + 1 : 1; }
F u even(u n);
F u odd(u n) { return n ? even(n - 1) * 3 + 1 : 1; }
F u even(u n) { return n ? odd(n - 1) * 5 + 1 : 1; }
F void indirect(void (*f)(void)) { f(); sink = 1; }
F void tail(void (*f)(void)) { f(); }
struct Big { u a[700]; };
F void big(struct Big b) { sink = b.a[sink]; }
F void calls_big(u n) { struct Big b; b.a[n] = 1; leaf(b.a); big(b); }
F u huge(u n) { u b[3000]; b[n] = 1; leaf(b); return b[n]; }
F u choose(u n) {
  switch (n) { case 0: return buffer(1); case 1: sink = 3; return 7; case 2: return deep(2);
    case 3: leaf(&n); return 1; case 4: sink = 9; return 22; case 5: sink = 91; return 23; }
  return 0;
}
void assembly(void);
void pushes(void);
void loops(void);
void _start(void) { ENTRY; while (1) {} }
#if defined(__arm__) && !defined(NO_VECTORS)
__attribute__((section(".vectors"), used)) void *const vectors[] = {0, _start};
#endif
"""
extra = """
.text
.globl assembly
.type assembly, %function
assembly: JUMPS
.globl pushes
.type pushes, %function
pushes: PUSHES
.globl loops
.type loops, %function
loops: LOOPS
.globl helper
.type helper, %function
helper: RETURN
"""


class Stack(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        shutil.copytree(repo / "examples", self.root / "examples", ignore=shutil.ignore_patterns("build", "kernel"))
        shutil.copytree(repo / "std", self.root / "std")
        self.dir = self.root / "examples/resources"
        self.out = self.dir / "build/alloy" / m33

    def run_tool(self, *args, error=None, cwd=None):
        result = subprocess.run([compiler, *args], cwd=cwd, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode != 0, error is not None, (args, result))
        for text in [error] if isinstance(error, str) else error or []:
            self.assertIn(text, result.stderr)
        return result.stdout

    def project(self, *args, plan="build.alloy", error=None):
        return self.run_tool("project", "--target=" + m33, *args, plan, error=error, cwd=self.dir)

    def report(self, name="tasks"):
        return json.loads((self.out / (name + ".resources.json")).read_text())

    def analyze(self, flags, entry, *args, level="-O2", vectors=True, error=None):
        asm = {"JUMPS": "cmp r0, #0\n it eq\n bxeq lr\n b.n 1f\n .word -1\n1: b.w helper", "PUSHES": "push {r4, lr}\n pop {r4, pc}",
               "LOOPS": "1: push {r4}\n subs r0, #1\n bne 1b\n bx lr"}
        if flags is riscv:
            asm = {"JUMPS": "beqz a0, 1f\n ret\n .word -1\n1: j helper", "PUSHES": "addi sp, sp, -16\n addi sp, sp, 16\n ret",
                   "LOOPS": "1: addi sp, sp, -16\n addi a0, a0, -1\n bnez a0, 1b\n ret"}
        text = extra.replace("RETURN", "ret" if flags is riscv else "bx lr")
        for key, value in asm.items():
            text = text.replace(key, value)
        (self.root / "a.c").write_text(code.replace("ENTRY", entry))
        (self.root / "b.s").write_text((".syntax unified\n.thumb\n" if flags is not riscv else "") + text)
        for name in ("a.c", "b.s"):
            sizes = [level, "-ffreestanding", "-fstack-size-section", *([] if vectors else ["-DNO_VECTORS"])] if name == "a.c" else []
            subprocess.run(["clang", *flags, *sizes, "-c", name, "-o", name + ".o"],
                           cwd=self.root, check=True)
        subprocess.run([LLD, "a.c.o", "b.s.o", "-o", "a.elf", "--defsym=memcpy=leaf", "--defsym=memset=leaf",
                        "--defsym=__aeabi_memcpy=leaf", "--defsym=__aeabi_memcpy4=leaf"], cwd=self.root, check=True)
        path = self.root / "a.json"
        path.unlink(missing_ok=True)
        self.run_tool("stack", f"--json={path}", *args, self.root / "a.elf", error=error)
        data = json.loads(path.read_text())
        return data, {f["name"]: f for f in data["functions"]}

    def test_known(self):
        for flags in (arm, riscv):
            for level in ("-O0", "-O2", "-Oz"):
                with self.subTest(flags[0], level=level):
                    data, f = self.analyze(flags, "sink = deep(1); assembly()", level=level)
                    path = data["entry"]["path"]
                    self.assertEqual(path[:3], ["_start", "deep", "buffer"])
                    self.assertEqual(data["stack"], sum(f[name]["frame"] for name in path))
                    self.assertEqual((f["assembly"]["total"], f["assembly"]["calls"]), (0, ["helper"]))
                    self.assertGreaterEqual(f["deep"]["frame"], 80)
                    self.assertGreaterEqual(f["huge"]["frame"], 12000)
                    # On Arm, the copied argument takes space only around the
                    # call, and is missing from the frame data.
                    self.assertGreaterEqual(f["calls_big"]["frame"], 2 * 2800 - 16 if flags is arm else 2800)
        # Assembly without loops claims at most the sum of its steps.
        for flags, frame in ((arm, 8), (riscv, 16)):
            data, f = self.analyze(flags, "pushes()")
            self.assertEqual(f["pushes"]["frame"], frame)
            self.assertIsNotNone(data["stack"])
        # Without a vector table, the interrupts are unknown.
        data, f = self.analyze(arm, "sink = 1", "--max-stack=999", vectors=False, error="no vector table")
        self.assertIsNone(data["stack"])
        data, f = self.analyze(arm, "sink = 1", "--max-stack=999", "--interrupt-nesting=0", vectors=False)
        self.assertEqual(data["stack"], f["_start"]["total"])
        # Arm uses an inline table here, which the analysis follows.
        data, f = self.analyze(arm, "sink = choose(sink)")
        self.assertEqual(f["choose"]["total"], f["choose"]["frame"] + f["deep"]["total"])

    def test_unknown(self):
        cases = {"dynamic(sink)": ("dynamic", "without frame data"), "recursive(sink)": ("recursive", "recursive"),
                 "odd(sink)": ("odd", "recursive"), "indirect((void *)sink)": ("indirect", "pointer"),
                 "tail((void *)sink)": ("tail", "pointer"), "loops()": ("loops", "without frame data")}
        for flags in (arm, riscv):
            for call, (name, reason) in cases.items():
                with self.subTest(flags[0], call=call):
                    data, f = self.analyze(flags, call)
                    self.assertIsNone(data["stack"])
                    self.assertIn(reason, f[name]["unknown"])
                    self.analyze(flags, call, "--max-stack=1000000", error=["its use is unknown", f"--assume-stack={name}="])
                    data, f = self.analyze(flags, call, f"--assume-stack={name}=640", "--max-stack=2000")
                    self.assertEqual(data["stack"], f["_start"]["frame"] + 640)
                    self.assertEqual(data["assumptions"][0]["function"], name)
                    self.assertTrue(data["assumptions"][0]["used"])

    def test_budgets(self):
        text = self.project("--stack", "--size")
        data = self.report()
        stack, tasks = data["stack"], data["tasks"]["bytes"]
        self.assertEqual(data["tasks"]["slots"], 2)
        ram = int(re.search(r"ram=(\d+)", text)[1])
        self.assertIn(f"ram={ram} ", self.project("--size"))
        # The task storage symbols lie inside the measured RAM.
        symbols = subprocess.check_output(["llvm-nm", "-S", self.out / "tasks.elf"], text=True)
        sizes = [int(m[1], 16) for m in re.finditer(r"^\w+ (\w+) b alloy\.(?:task|event)\.", symbols, re.M)]
        self.assertEqual(sum(sizes), tasks)
        self.assertLess(tasks, ram)

        limits = [f"--max-stack={stack}", f"--max-tasks={tasks}", f"--max-ram={ram}"]
        self.project(*limits)
        self.assertEqual(self.report()["stack_limit"], stack)
        before = {p.name: p.read_bytes() for p in self.out.iterdir()}
        self.project(f"--max-stack={stack - 1}", error=[f"stack budget exceeded ({stack} > {stack - 1} bytes)",
                                                        "deepest path Reset_Handler 0 > firmware"])
        self.project(f"--max-tasks={tasks - 1}", error=f"task budget exceeded ({tasks} > {tasks - 1} bytes)")
        self.assertEqual(before, {p.name: p.read_bytes() for p in self.out.iterdir()})

        # Every handler may nest once, each with an exception frame.
        handlers = data["interrupts"]
        self.assertEqual([h["counted"] for h in handlers], [1] * 3)
        self.assertEqual(stack, data["entry"]["stack"] + sum(h["stack"] for h in handlers))
        elf = self.out / "tasks.elf"
        path = self.root / "one.json"
        self.run_tool("stack", "--interrupt-nesting=1", f"--json={path}", elf)
        one = json.loads(path.read_text())
        self.assertEqual(one["stack"], data["entry"]["stack"] + max(h["stack"] for h in handlers))
        self.assertEqual(one["assumptions"], [{"interrupt_nesting": 1}])

    def test_levels(self):
        totals, paths = {}, {}
        for level in ("-O0", "-O2", "-Oz"):
            self.project("--stack", level)
            data = self.report()
            totals[level] = data["stack"]
            paths[level] = data["entry"]["path"]
            self.assertEqual(data["tasks"]["slots"], 2)
            functions = {f["name"]: f for f in data["functions"]}
            self.assertEqual(data["entry"]["stack"],
                             sum(functions[name]["frame"] for name in data["entry"]["path"]))
        self.assertGreater(totals["-O0"], totals["-O2"])
        # Optimized code may inline the task into the executor.
        self.assertIn("average", paths["-O0"])
        self.project("-O0", f"--max-stack={totals['-O2']}", error="stack budget exceeded")
        self.project("-O2", f"--max-stack={totals['-O2']}")

    def test_unbounded_fixture(self):
        plan = "unbounded.build.alloy"
        self.project(plan=plan)
        self.project("--max-stack=100000", plan=plan, error="depth is recursive")
        out = self.project("--max-stack=400", "--assume-stack=depth=300", plan=plan)
        self.assertIn("assumed  depth 300 bytes with callees, depth is recursive", out)
        self.project("--max-stack=300", "--assume-stack=depth=300", plan=plan, error="stack budget exceeded")
        self.project("--assume-stack=depth=1", plan=plan, error="below its own")
        self.assertIn("firmware not needed", self.project("--assume-stack=firmware=9000"))
        self.assertIn("missing not needed", self.project("--assume-stack=missing=9000"))

    def test_arguments(self):
        for args in (["--assume-stack=x"], ["--assume-stack==4"], ["--assume-stack=a=1", "--assume-stack=a=2"],
                     ["--interrupt-nesting=x"], ["--max-stack=-1"], ["--max-stack=1", "--max-stack=2"]):
            self.project(*args, error="expected")
        self.project("--max-ram=100000", "--stack")
        elf = self.out / "tasks.elf"
        self.run_tool("stack", "--max-ram=5", elf, error="use alloyc size")
        self.run_tool("size", "--max-stack=5", elf, error="byte limit")
        self.run_tool("stack", f"--json={elf}", elf, error="must differ")
        self.run_tool("stack", compiler, error="expected linked Arm or RISC-V")
        data = elf.read_bytes()
        for cut in range(60, len(data), 997):
            (self.root / "cut.elf").write_bytes(data[:cut])
            result = subprocess.run([compiler, "stack", self.root / "cut.elf"], capture_output=True)
            self.assertIn(result.returncode, (0, 1), cut)


if __name__ == "__main__":
    unittest.main()
