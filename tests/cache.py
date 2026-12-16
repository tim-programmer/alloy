"""Build cache reuse, invalidation, recovery and equality with clean builds."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33, m4, rv32 = "thumbv8m.main-none-eabi", "thumbv7em-none-eabi", "riscv32-unknown-elf"


class Cache(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="alloy cache ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.store = self.root / "store"

    def run_tool(self, *args, code=0, env=None, cwd=None):
        # The cache keeps nothing from a build that begins within 5 ms of an
        # edit to one of its inputs, which a compiler that starts quickly can.
        time.sleep(0.01)
        result = subprocess.run([compiler, *args], cwd=cwd or self.root, text=True, capture_output=True, timeout=60,
                                env={**os.environ, **(env or {})})
        self.assertEqual(result.returncode, code, (args, result))
        return result

    def compile(self, source, *flags, target=m33, **kw):
        """Build with the cache, and check that a clean build gives the same."""
        out, clean = self.root / "a.o", self.root / "clean.o"
        out.unlink(missing_ok=True)
        clean.unlink(missing_ok=True)
        depfiles = [self.root / "a.d", self.root / "clean.d"]
        common = [*flags, f"--target={target}"]
        cached = self.run_tool("object", f"--cache-dir={self.store}", "--explain-cache", f"--depfile={depfiles[0]}",
                               *common, source, out, **kw)
        plain = self.run_tool("object", f"--depfile={depfiles[1]}", *common, source, clean, **kw)
        self.assertEqual(cached.stderr, plain.stderr)
        if not kw.get("code"):
            self.assertEqual(out.read_bytes(), clean.read_bytes())
            self.assertEqual(out.stat().st_mode, clean.stat().st_mode)
            self.assertEqual(*(d.read_text().split(": ", 1)[1] for d in depfiles))
        return cached.stdout.strip()

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def test_imports_and_edits(self):
        leaf = self.write("leaf.alloy", "leaf :: () -> u32 { return 1; }\n")
        self.write("mid.alloy", '#import "leaf.alloy";\nmid :: () -> u32 { return leaf(); }\n')
        main = self.write("main.alloy", '#import "mid.alloy";\n#export firmware :: () -> u32 { return mid(); }\n')
        self.assertEqual(self.compile(main), "cache miss object main.alloy (first build)")
        self.assertEqual(self.compile(main), "cache hit  object main.alloy")
        leaf.write_text("leaf :: () -> u32 { return 2; }\n")
        self.assertEqual(self.compile(main), "cache miss object main.alloy (leaf.alloy changed)")
        self.assertEqual(self.compile(main), "cache hit  object main.alloy")
        # A comment changes the source but not the generated code.
        leaf.write_text("// Two.\nleaf :: () -> u32 { return 2; }\n")
        self.assertEqual(self.compile(main), "cache part object main.alloy (leaf.alloy changed, same generated code)")
        # An older version is still known.
        leaf.write_text("leaf :: () -> u32 { return 1; }\n")
        self.assertEqual(self.compile(main), "cache hit  object main.alloy")
        leaf.unlink()
        self.compile(main, code=1)
        leaf.write_text("leaf :: () -> u32 { return true; }\n")
        self.compile(main, code=1)
        self.compile(main, code=1)
        leaf.write_text("leaf :: () -> u32 { return 1; }\n")
        self.assertEqual(self.compile(main), "cache hit  object main.alloy")

    def test_symlinks(self):
        self.write("one.alloy", "leaf :: () -> u32 { return 1; }\n")
        self.write("two.alloy", "leaf :: () -> u32 { return 2; }\n")
        link = self.root / "leaf.alloy"
        link.symlink_to("one.alloy")
        main = self.write("main.alloy", '#import "leaf.alloy";\n#export firmware :: () -> u32 { return leaf(); }\n')
        self.compile(main)
        link.unlink()
        link.symlink_to("two.alloy")
        self.assertIn("leaf.alloy changed", self.compile(main))

    def test_flags_and_targets(self):
        main = self.write("main.alloy", "#export firmware :: (x: u32) -> u32 { return x * 3; }\n")
        self.compile(main)
        for flags, target, reason in ((["-Oz"], m33, "optimization changed"), (["-g"], m33, "debug information"),
                                      ([], m4, "first build"), ([], rv32, "first build"),
                                      (["--basepri=32"], m33, "first build"), (["--basepri=64"], m33, "first build")):
            with self.subTest(flags=flags, target=target):
                self.assertIn(reason, self.compile(main, *flags, target=target))
                self.assertIn("cache hit", self.compile(main, *flags, target=target))
        self.assertIn("cache hit", self.compile(main))
        self.assertIn("environment changed", self.compile(main, env={"CPATH": str(self.root)}))

    def test_generator_inputs(self):
        shutil.copytree(repo / "std", self.root / "std")
        shutil.copytree(repo / "examples/metaprogramming", self.root / "examples/metaprogramming")
        main = self.root / "examples/metaprogramming/device.alloy"
        self.compile(main)
        self.assertIn("cache hit", self.compile(main))
        svd = main.with_name("demo.svd")
        text = svd.read_bytes()
        svd.write_bytes(re.sub(rb"0x4[0-9A-Fa-f]{7}", b"0x50010000", text, count=1))
        self.assertIn("demo.svd changed", self.compile(main))
        svd.write_bytes(text)
        self.assertIn("cache hit", self.compile(main))
        # Messages from generators appear every time.
        noisy = self.write("noisy.alloy", '#run { #print("hello"); }\n#export firmware :: () {}\n')
        self.assertIn("the build prints messages", self.compile(noisy))
        self.assertIn("same generated code", self.compile(noisy))

    def test_packages(self):
        shutil.copytree(repo / "examples/packages", self.root / "packages")
        app = self.root / "packages/app"
        main = app / "main.alloy"
        (app / "alloy.lock").unlink(missing_ok=True)
        text = main.read_text()
        main.write_text(text + "\n#export firmware :: () { }\n")
        self.compile(main)
        self.assertIn("cache hit", self.compile(main))
        self.run_tool("package", app)
        self.assertIn("alloy.lock appeared", self.compile(main))
        (app / "alloy.lock").write_text("{}")
        self.compile(main, code=1)
        (app / "alloy.lock").unlink()
        self.assertIn("cache hit", self.compile(main))
        manifest = self.root / "packages/sensor/alloy.json"
        data = json.loads(manifest.read_text())
        data["version"] = "9.0.0"
        manifest.write_text(json.dumps(data))
        self.compile(main, code=1)

    def test_c_headers(self):
        self.write("sys/other.h", "int unused(void);\n")
        header = self.write("api.h", '#include "types.h"\n#include <stdint.h>\nword get(word x);\n')
        types = self.write("types.h", "typedef unsigned word;\n")
        main = self.write("main.alloy", '#c_import "api.h";\n#export firmware :: () -> u32 { return #unsafe get(1); }\n')
        self.compile(main)
        self.assertIn("cache hit", self.compile(main))
        types.write_text("typedef unsigned int word; // same\n")
        self.assertIn("types.h changed", self.compile(main))
        # A header that would be found first must not go unnoticed.
        header.write_text('#include "types.h"\n#include "stdint.h"\nword get(word x);\n')
        self.compile(main)
        self.assertIn("cache hit", self.compile(main))
        self.write("stdint.h", "typedef int shadow;\n")
        self.assertIn("stdint.h appeared", self.compile(main))
        header.write_text('#if __has_include("later.h")\n#error later\n#endif\nunsigned get(unsigned x);\n')
        self.assertIn("cannot be tracked", self.compile(main))
        self.write("later.h", "")
        self.compile(main, code=1)

    def test_header_options(self):
        """-I and -D for #c_import belong to the key, and headers found through -I are inputs."""
        self.write("inc/size.h", "#define EXTRA 1\n")
        self.write("api.h", '#include "size.h"\ntypedef struct state { unsigned v[COUNT + EXTRA]; } state_t;\n'
                   "void step(state_t *s);\n")
        main = self.write("main.alloy", '#c_import "api.h";\n#export firmware :: () -> usize { return size_of(state_t); }\n')
        options = ["-I", "inc", "-D", "COUNT=2"]
        self.assertIn("first build", self.compile(main, *options))
        self.assertIn("cache hit", self.compile(main, *options))
        self.assertIn("C import options changed", self.compile(main, "-I", "inc", "-DCOUNT=3"))
        # Relative folders are absolute in the key, so another working folder hits.
        nested = self.write("sub/x", "").parent
        self.assertIn("cache hit", self.compile(main, "-I", "../inc", "-DCOUNT=3", cwd=nested))
        self.write("inc/size.h", "#define EXTRA 2\n")
        self.assertIn("size.h changed", self.compile(main, "-I", "inc", "-DCOUNT=3"))
        self.assertIn(str(Path("inc/size.h")), (self.root / "a.d").read_text())
        # A header that would come first from a folder searched earlier.
        options = ["-I", "first", "-I", "inc", "-DCOUNT=3"]
        self.compile(main, *options)
        self.assertIn("cache hit", self.compile(main, *options))
        self.write("first/size.h", "#define EXTRA 3\n")
        self.assertIn("size.h appeared", self.compile(main, *options))
        # The same for the header of #c_import itself.
        main.write_text('#c_import "direct.h";\n#export firmware :: () -> usize { return size_of(direct_t); }\n')
        self.write("inc/direct.h", "typedef struct { int a; } direct_t;\n")
        self.compile(main, *options)
        self.assertIn("cache hit", self.compile(main, *options))
        self.write("first/direct.h", "typedef struct { int a, b; } direct_t;\n")
        self.assertIn("direct.h appeared", self.compile(main, *options))
        self.write("direct.h", "typedef struct { int a, b, c; } direct_t;\n")
        self.assertIn("direct.h appeared", self.compile(main, *options))

    def test_macros(self):
        """Macros that a generator reads follow options and headers."""
        self.write("level.h", "#define LEVEL 1\n")
        self.write("api.h", '#include "level.h"\n')
        main = self.write("main.alloy", '#c_import "api.h";\n#run {\n    mut n := c_macro("LEVEL");\n'
                          '    if (c_defined("EXTRA")) { n += c_macro("EXTRA"); }\n    #insert constant_decl("N", "u32", n);\n}\n'
                          "#export firmware :: () -> u32 { return N; }\n")
        self.compile(main)
        self.assertIn("cache hit", self.compile(main))
        self.assertIn("level.h", (self.root / "a.d").read_text())
        self.assertNotIn("alloy-macro", (self.root / "a.d").read_text())
        one = (self.root / "a.o").read_bytes()
        self.assertIn("C import options changed", self.compile(main, "-DEXTRA=2"))
        self.assertNotEqual((self.root / "a.o").read_bytes(), one)
        self.write("level.h", "#define LEVEL 5\n")
        self.assertIn("level.h changed", self.compile(main))
        self.assertNotEqual((self.root / "a.o").read_bytes(), one)

    def test_option_boundaries(self):
        """One option with a space in its value differs from two options."""
        self.write("api.h", "#ifndef COUNT\n#define COUNT 1\n#endif\nstruct state { int v[COUNT]; };\n")
        main = self.write("main.alloy", '#c_import "api.h";\n#export firmware :: () -> usize { return size_of(state); }\n')
        self.compile(main, "-DOTHER=1 -DCOUNT=3")
        one = (self.root / "a.o").read_bytes()
        self.assertIn("C import options changed", self.compile(main, "-DOTHER=1", "-DCOUNT=3"))
        self.assertNotEqual((self.root / "a.o").read_bytes(), one)
        self.assertIn("cache hit", self.compile(main, "-DOTHER=1", "-DCOUNT=3"))

    def test_damage(self):
        main = self.write("main.alloy", "#export firmware :: () -> u32 { return 7; }\n")
        self.compile(main)
        entries = [p for p in self.store.rglob("*") if p.is_file() and len(p.name) == 64]
        self.assertGreaterEqual(len(entries), 4)
        for change in (lambda b: b[:len(b) // 2], lambda b: b"", lambda b: b[:-1] + bytes([b[-1] ^ 1]),
                       lambda b: b"x" + b, lambda b: b[:80] + b[81:]):
            for entry in entries:
                if entry.exists():
                    entry.write_bytes(change(entry.read_bytes()))
            self.assertRegex(self.compile(main), "cache (miss|part)")
            self.assertIn("cache hit", self.compile(main))
        for entry in entries:
            if entry.parent.name == "objects":
                entry.unlink()
        self.assertIn("stored artifact is gone", self.compile(main))
        (self.store / "tmp-left").write_text("from an interrupted build")
        self.assertIn("cache hit", self.compile(main))

    def test_clear(self):
        main = self.write("main.alloy", "#export firmware :: () -> u32 { return 7; }\n")
        self.compile(main)
        own = [self.write("store/notes.txt", "mine"), self.write("store/objects/mine.o", "mine"),
               self.write("store/objects/" + "a" * 64, "not an entry")]
        self.assertRegex(self.run_tool("cache", "info", self.store).stdout, r": \d+ entries, \d+ bytes")
        self.run_tool("cache", "clear", self.store)
        self.assertEqual([p.read_text() for p in own[:2]], ["mine", "mine"])
        self.assertTrue(own[2].exists())
        self.assertIn("0 entries", self.run_tool("cache", "info", self.store).stdout)
        self.assertIn("first build", self.compile(main))
        for path in own:
            path.unlink()
        self.run_tool("cache", "clear", self.store)
        self.assertFalse(self.store.exists())
        self.assertIn("no cache", self.run_tool("cache", "clear", self.store).stdout)
        other = self.write("other/file", "x").parent
        self.run_tool("cache", "clear", other, code=1)
        self.run_tool("object", f"--cache-dir={other}", f"--target={m33}", main, "a.o", code=2)
        self.run_tool("cache", "wipe", code=2)
        self.assertEqual([p.name for p in other.iterdir()], ["file"])

    def test_concurrent(self):
        sources = [self.write(f"m{i}.alloy", f"#export firmware :: () -> u32 {{ return {i}; }}\n") for i in range(3)]
        for _ in range(3):
            jobs = []
            for i in range(12):
                out = self.root / f"out{i}.o"
                jobs.append((out, i % 3, subprocess.Popen(
                    [compiler, "object", f"--cache-dir={self.store}", f"--target={m33}", sources[i % 3], out],
                    stderr=subprocess.PIPE)))
            clear = subprocess.run([compiler, "cache", "info", self.store], capture_output=True)
            self.assertEqual(clear.returncode, 0, clear)
            for out, i, job in jobs:
                self.assertEqual(job.wait(60), 0, job.stderr.read())
                job.stderr.close()
        for out, i, _ in jobs:
            clean = self.root / "clean.o"
            self.run_tool("object", f"--target={m33}", sources[i], clean)
            self.assertEqual(out.read_bytes(), clean.read_bytes())

    def test_host_program(self):
        main = self.write("main.alloy", '#foreign "C" { add :: (x: i32) -> i32; }\n'
                          "main :: () -> i32 { return #unsafe add(4); }\n")
        driver = self.write("add.c", "int add(int x) { return x + 1; }\n")
        exe, clean = self.root / "app", self.root / "clean"

        def build(expected, text):
            args = [main, exe, driver]
            out = self.run_tool("build", f"--cache-dir={self.store}", "--explain-cache", *args).stdout
            self.assertIn(text, out)
            self.run_tool("build", main, clean, driver)
            self.assertEqual(exe.stat().st_mode, clean.stat().st_mode)
            self.assertEqual([subprocess.run([p]).returncode for p in (exe, clean)], [expected] * 2)

        build(5, "first build")
        build(5, "cache hit")
        # C drivers are compiled every time.
        driver.write_text("int add(int x) { return x + 2; }\n")
        build(6, "cache hit")

    def project(self, *args, code=0, target=m33):
        out = self.run_tool("project", "--explain-cache", f"--target={target}", *args, code=code).stdout
        return re.findall(r"^cache (.+)", out, re.M), out

    def outputs(self, target=m33):
        folder = self.root / "build/alloy" / target
        return {p.name: (p.read_bytes(), p.stat().st_mode) for p in folder.iterdir()}

    def test_project(self):
        shutil.copy(repo / "build.alloy", self.root)
        shutil.copytree(repo / "examples", self.root / "examples", ignore=shutil.ignore_patterns("build", "kernel"))
        shutil.copytree(repo / "std", self.root / "std")
        self.project("--no-cache")
        clean = self.outputs()
        self.assertFalse((self.root / "build/alloy/.cache").exists())
        first, _ = self.project()
        self.assertEqual(self.outputs(), clean)
        warm, text = self.project()
        self.assertEqual(self.outputs(), clean)
        self.assertEqual(len(warm), len(first))
        self.assertTrue(all(line.startswith("hit") for line in warm), warm)
        # Tests run in every build, also when everything else is reused.
        self.assertIn("PASS heartbeat", text)

        # An edit to one program leaves the others alone.
        board = self.root / "examples/frdm-mcxn947"
        leaf = board / "blink.alloy"
        leaf.write_text(leaf.read_text().replace('"tick', '"tock'))
        lines, _ = self.project()
        self.assertEqual([x for x in lines if not x.startswith("hit")],
                         ["miss object blink.alloy (blink.alloy changed)",
                          "miss link blink.elf (program object changed)",
                          "miss image blink.bin (linked image changed)"])
        # An edit to a shared file rebuilds exactly the programs using it.
        shared = board / "board.alloy"
        shared.write_text(shared.read_text().replace("attempts := 100000", "attempts := 90000"))
        lines, _ = self.project()
        self.assertEqual({x.split(" (")[0] for x in lines if x.startswith("miss object")},
                         {"miss object blink.alloy", "miss object uart_echo.alloy"})
        self.assertIn("hit  object large_values.alloy", lines)
        cached = self.outputs()
        self.project("--no-cache")
        self.assertEqual(self.outputs(), cached)

        script = board / "blink.ld"
        script.write_text(script.read_text().replace("- 4096", "- 2048"))
        lines, _ = self.project()
        self.assertIn("miss link blink.elf (linker script changed)", lines)
        self.assertIn("hit  object blink.alloy", lines)
        start = board / "blink_start.S"
        start.write_text(start.read_text().replace("cpsid i\n    ldr r0", "cpsid i\n    nop\n    ldr r0", 1))
        lines, _ = self.project()
        self.assertIn("miss assemble blink_start.S (blink_start.S changed)", lines)
        lines, _ = self.project("-Oz")
        self.assertIn("miss object blink.alloy (optimization changed)", lines)
        self.assertIn("hit  assemble blink_start.S", lines)
        # Failing tests and budgets still fail, and nothing is published.
        before = self.outputs()
        self.project("-Oz", "--max-ram=1", code=1)
        model = board / "model.alloy"
        model.write_text(model.read_text() + "\n#test broken :: () { #assert(1 == 2); }\n")
        self.project(code=1)
        self.project(code=1)
        self.assertEqual(self.outputs(), before)

    def test_included_assembly(self):
        shutil.copytree(repo / "examples/frdm-mcxn947", self.root / "board")
        shutil.copytree(repo / "std", self.root / "std")
        board = self.root / "board"
        for file in board.glob("*.alloy"):
            file.write_text(file.read_text().replace("../../std", "../std"))
        self.write("build.alloy", '#run { build_firmware("board/blink.alloy", "b", "board/flash_start.S", "board/flash.ld"); }')
        self.project()
        start = board / "blink_start.S"
        start.write_text(start.read_text().replace("cpsid i\n    ldr r0", "cpsid i\n    nop\n    ldr r0", 1))
        lines, _ = self.project()
        self.assertIn("miss assemble flash_start.S (blink_start.S changed)", lines)
        flash = board / "flash_start.S"
        flash.write_text(flash.read_text() + '.section .keep,"a"\n.incbin "data.bin"\n')
        self.write("data.bin", "1234")
        lines, _ = self.project()
        self.assertIn("miss assemble flash_start.S (includes of flash_start.S cannot be tracked)", lines)

    def test_c_inputs(self):
        for name in ("blink_start.S", "blink.ld"):
            shutil.copy(repo / "examples/frdm-mcxn947" / name, self.root)
        for folder in ("first", "second"):
            (self.root / folder).mkdir()
        self.write("second/size.h", '#ifndef BASE\n#error "include base.h before include size.h"\n#endif\n#define SIZE 1\n')
        self.write("part.c", "#define BASE 1\n#include <size.h>\nunsigned size(void) { return SIZE; }\n")
        self.write("main.alloy", '#foreign "C" { size :: () -> u32; }\n'
                                 "#export firmware :: (status: &mut u32) { #unsafe volatile_store(&mut *status, size()); }\n")
        self.write("build.alloy", '#run { build_firmware("main.alloy", "b", "blink_start.S", "blink.ld", "part.c", '
                                  '"first", "second"); }')
        self.project()
        lines, _ = self.project()
        self.assertIn("hit  compile part.c", lines)
        self.assertIn("hit  link b.elf", lines)
        self.write("second/size.h", "#define SIZE 2\n")
        lines, _ = self.project()
        self.assertIn("miss compile part.c (size.h changed)", lines)
        self.assertIn("miss link b.elf (linked input changed)", lines)
        # A header that appears in an earlier directory replaces the other.
        self.write("first/size.h", "#define SIZE 3\n")
        lines, _ = self.project()
        self.assertIn("miss compile part.c (size.h appeared)", lines)

    def test_stdin(self):
        args = ["object", f"--cache-dir={self.store}", "--explain-cache", f"--target={m33}", "-", "a.o"]
        for expected in ("source is standard input", "same generated code"):
            result = subprocess.run([compiler, *args], cwd=self.root, input="#export firmware :: () {}", text=True,
                                    capture_output=True)
            self.assertEqual(result.returncode, 0, result)
            self.assertIn(expected, result.stdout)


if __name__ == "__main__":
    unittest.main()
