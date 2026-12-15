"""Formatter, linter and API documentation."""
import html
import json
import os
from pathlib import Path
import posixpath
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

update = "--update" in sys.argv
if update:
    sys.argv.remove("--update")
compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
data = repo / "tests/tools"
sources = [p for d in ("std", "examples") for p in sorted((repo / d).rglob("*.alloy"))]
sources += [repo / "build.alloy", repo / "hal.build.alloy"]


class Base(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="alloy tools ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def run_tool(self, *args, code=0, text=None, cwd=None):
        result = subprocess.run([compiler, *args], cwd=cwd or self.root, input=text, text=True,
                                capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (args, result))
        return result

    def golden(self, name, text):
        path = data / name
        if update:
            path.write_text(text)
        self.assertEqual(text, path.read_text(), f"run tests/tools.py with --update after checking {name}")


class Format(Base):
    def fmt(self, text, code=0):
        return self.run_tool("fmt", "-", text=text, code=code).stdout

    def test_golden(self):
        out = self.fmt((data / "format.in").read_text())
        self.golden("format.out", out)
        self.assertEqual(self.fmt(out), out)

    def test_sources_are_formatted(self):
        self.assertEqual(self.run_tool("fmt", "--check", "std", "examples", "build.alloy", "hal.build.alloy",
                                       cwd=repo).stdout, "")

    def test_layout_does_not_matter(self):
        """Damaged spacing is repaired to the same text for every example."""
        rng = random.Random(1)
        for path in sources:
            with self.subTest(path=path.name):
                lines = []
                for line in path.read_text().split("\n"):
                    lines.append(" " * rng.randrange(9) + line.strip() + rng.choice(["", " ", "\t"]))
                self.assertEqual(self.fmt("\n".join(lines)), path.read_text())

    def test_meaning_is_kept(self):
        """Blanks around symbols change, but the syntax tree must not."""
        rng = random.Random(2)
        for path in sources:
            with self.subTest(path=path.name):
                tokens = self.run_tool("tokens", path).stdout.split("\n")
                symbols = [t.split(" ", 2) for t in tokens if re.match(r"\d+ symbol ", t)]
                raw = bytearray(path.read_bytes())
                for at, _, text in reversed(symbols):
                    raw[int(at) + len(text):int(at) + len(text)] = b" " * rng.randrange(3)
                damaged = raw.decode()
                out = self.fmt(damaged)
                trees = [self.run_tool("ast", "-", text=t).stdout for t in (path.read_text(), damaged, out)]
                self.assertEqual(trees[0], trees[1])
                self.assertEqual(trees[0], trees[2])
                self.assertEqual(self.fmt(out), out)

    def test_comments(self):
        for text in ("", "// only\n", "/* a */\n\n// b\n", "f :: () {\n    // empty\n}\n",
                     "f :: (a: u32, // first\n    b: u32) // last\n{\n    return; // done\n}\n// end\n",
                     "X :: 1 /* in */ + /* between */ 2;\n", "f :: () {\n    g(/* none */);\n}\n"):
            self.assertEqual(self.fmt(text), text)
        self.assertEqual(self.fmt("\r\n// a  \r\nX :: 1;\r\n\r\n\r\n\r\nY :: 2;"), "// a\nX :: 1;\n\nY :: 2;\n")

    def test_files(self):
        good, bad = self.root / "good.alloy", self.root / "bad.alloy"
        good.write_text("X::1;")
        good.chmod(0o640)
        mode = good.stat().st_mode
        bad.write_text("f :: ( {   }")
        other = self.root / "notes.txt"
        other.write_text("X::1;")
        for hidden in ("build/out.alloy", ".git/x.alloy"):
            (self.root / hidden).parent.mkdir()
            (self.root / hidden).write_text("X::1;")
        link = self.root / "link.alloy"
        link.symlink_to("good.alloy")
        result = self.run_tool("fmt", "--check", ".", code=1)
        self.assertEqual(result.stdout, "good.alloy\n")
        self.assertIn("bad.alloy:1:8: error", result.stderr)
        self.assertEqual(good.read_text(), "X::1;")
        self.assertEqual(self.run_tool("fmt", ".", code=1).stdout, "formatted good.alloy\n")
        self.assertEqual(good.read_text(), "X :: 1;\n")
        self.assertEqual(good.stat().st_mode, mode)
        self.assertEqual(bad.read_text(), "f :: ( {   }")
        for path in (other, self.root / "build/out.alloy", self.root / ".git/x.alloy"):
            self.assertEqual(path.read_text(), "X::1;")
        # A link named on the command line stays a link.
        good.write_text("X::1;")
        self.run_tool("fmt", "link.alloy")
        self.assertTrue(link.is_symlink())
        self.assertEqual(good.read_text(), "X :: 1;\n")
        before = good.stat().st_mtime_ns
        self.run_tool("fmt", "good.alloy")
        self.assertEqual(good.stat().st_mtime_ns, before)
        self.run_tool("fmt", "--check", "-", text="X::1;", code=1)
        # Python would write CR LF into the pipe on Windows.
        subprocess.run([compiler, "fmt", "--check", "-"], input=b"X :: 1;\n", check=True, timeout=60)
        for args in ([], ["--check"], ["--wrong", "x"], ["missing.alloy"]):
            self.run_tool("fmt", *args, code=2)
        self.assertEqual(self.fmt("X :: ;", code=1), "")


class Lint(Base):
    def lint(self, text, *flags, code=0):
        path = self.root / "a.alloy"
        path.write_text(text)
        err = self.run_tool("lint", *flags, path.name, code=code).stderr
        return [(int(m[1]), m[2], m[3]) for m in
                re.finditer(r"^a\.alloy:(\d+):\d+: (warning|error): .*\[([a-z-]+)\]$", err, re.M)]

    def rules(self, body, head=""):
        return [(line - head.count("\n") - 1, rule) for line, _, rule in
                self.lint(f"{head}call :: () -> u32 {{ return 1; }}\n{body}")]

    def test_unused(self):
        self.assertEqual(self.rules("f :: () {\n    a := call();\n    mut b := 1;\n    c :: 2;\n}"),
                         [(2, "unused-local"), (3, "unused-local"), (4, "unused-local")])
        # The inner variable is used, the outer one is not.
        self.assertEqual(self.rules("f :: () -> u32 {\n    if (true) {\n        a := call();\n        return a;\n"
                                    "    }\n    a := call();\n    return 2;\n}"), [(6, "unused-local")])

    def test_intended(self):
        head = ("Lease :: struct { id: u32; }\nrelease :: (l: &mut Lease) { }\n"
                "#impl Drop for Lease { drop = release; }\n")
        self.assertEqual(self.rules(
            "f :: (unused: u32) {\n    _ := call();\n    _a := call();\n    mut _b := 1;\n    call();\n"
            "    guard := Lease.{1};\n    both := [Lease.{2}];\n}", head), [])

    def test_mut(self):
        self.assertEqual(self.rules("f :: (mut a: u32, mut b: u32) -> u32 {\n    mut c := a;\n    b += 1;\n"
                                    "    return c + b;\n}"), [(1, "redundant-mut"), (2, "redundant-mut")])
        self.assertEqual(self.rules(
            "P :: struct { x: u32; y: [2]u32; }\nset :: (p: &mut u32) { *p = 1; }\n"
            "f :: () -> u32 {\n    mut a := P.{1, [1, 2]};\n    mut b := P.{1, [1, 2]};\n    mut c := [1, 2];\n"
            "    mut d: u32 = 0;\n    a.x = 2;\n    b.y[1] = 3;\n    view := c[mut ..];\n    view[0] = 4;\n"
            "    set(&mut d);\n    return a.x + b.x + d;\n}"), [])
        # Writing through a reference does not change the variable holding it.
        self.assertEqual(self.rules("f :: (mut a: &mut u32) {\n    *a = 1;\n}"), [(1, "redundant-mut")])

    def test_unreachable(self):
        self.assertEqual(self.rules(
            "f :: (a: u32) -> u32 {\n    match (a) {\n        1 => { return 1; },\n        _ => {\n"
            "            return 2;\n            call();\n            call();\n        },\n    }\n    return 3;\n}"),
            [(6, "unreachable-code"), (10, "unreachable-code")])
        self.assertEqual(self.rules("f :: (a: bool) -> u32 {\n    if (a) { return 1; }\n"
                                    "    while (a) { return 2; }\n    return 3;\n}"), [])
        self.assertEqual(self.rules("f :: (a: bool) -> u32 {\n    while (true) { if (a) { break; } }\n    return 3;\n}"), [])
        self.assertEqual(self.rules("f :: () -> u32 {\n    while (true) { return 2; }\n    return 3;\n}"),
                         [(3, "unreachable-code")])

    def test_generics(self):
        generic = ("#generic(T: type)\nsum :: (v: &T) -> u32 {\n    mut total: u32 = 0;\n    step: u32 = 1;\n"
                   "    dead := 1;\n    #for f in type_info(T).fields { total += step; }\n    return total;\n}\n")
        # Without an instance nothing is known for certain.
        self.assertEqual(self.rules(generic), [])
        two = "A :: struct { x: u32; y: u32; }\nB :: struct { }\n"
        use = "use :: () -> u32 { a := A.{1, 2}; return sum(&a); }\n"
        self.assertEqual(self.rules(two + generic + use), [(7, "unused-local")])
        # A struct without fields leaves the loop empty, which is no mistake.
        use = "use :: () -> u32 { b := B.{}; return sum(&b); }\n"
        self.assertEqual(self.rules(two + generic + use), [(7, "unused-local")])

    def test_boundaries(self):
        (self.root / "lib.alloy").write_text("lib :: () { unused := 1; }\n")
        self.assertEqual(self.lint('#import "lib.alloy";\n#run { #insert "made :: () { unused := 1; }"; }\n'
                                   "#meta m :: () { unused := 1; return 1; }\n"), [])
        self.assertIn("lib.alloy:1:13: warning", self.run_tool("lint", ".").stderr)
        (self.root / "build.alloy").write_text('#run { build_exe("missing.alloy", "x"); }')
        self.run_tool("lint", "build.alloy")

    def test_severity(self):
        text = "f :: (mut a: u32) {\n    b := 1;\n}\n"
        levels = lambda *flags, **kw: [x[1] for x in self.lint(text, *flags, **kw)]
        self.assertEqual(levels(), ["warning"] * 2)
        self.assertEqual(levels("--allow=unused-local"), ["warning"])
        self.assertEqual(levels("--error=unused-local", code=1), ["warning", "error"])
        self.assertEqual(levels("--warnings-as-errors", code=1), ["error"] * 2)
        self.assertEqual(levels("--allow=unused-local", "--warnings-as-errors", code=1), ["error"])
        self.assertEqual(levels("--allow=unused-local", "--allow=redundant-mut", "--warnings-as-errors"), [])
        for args in (["--allow=nonsense", "a.alloy"], ["--wrong", "a.alloy"], [], ["missing.alloy"]):
            self.run_tool("lint", *args, code=2)
        (self.root / "bad.alloy").write_text("f :: () -> u32 { }")
        result = self.run_tool("lint", "--allow=unused-local", "bad.alloy", "a.alloy", code=1)
        self.assertIn("redundant-mut", result.stderr)

    def test_sources_are_clean(self):
        # The shared state example has the header options of its build.
        result = self.run_tool("lint", "-I", "examples/shared-state/include", "-D", "HISTORY_LENGTH=8",
                               "--warnings-as-errors", "std", "examples", "build.alloy", cwd=repo)
        self.assertEqual(result.stderr, "")

    def test_mut_is_needed(self):
        """Every `mut` in the examples is needed, so removing one must fail."""
        count = 0
        for name in ("traits", "critical", "standard", "async", "hal/sim", "associated"):
            path = repo / f"examples/{name}.alloy"
            text = path.read_text()
            for match in re.finditer(r"(?<=[ (])mut (?=\w+ :=|\w+: )", text):
                at, count = match.start(), count + 1
                result = subprocess.run([compiler, "check", "-"], input=text[:at] + text[at + 4:], text=True,
                                        capture_output=True, cwd=path.parent)
                self.assertEqual(result.returncode, 1, (name, text[at:at + 30], result))
        self.assertGreater(count, 8)


class Doc(Base):
    def pages(self, root):
        return {p.relative_to(root).as_posix(): p.read_text() for p in sorted(root.rglob("*")) if p.is_file()}

    def check_links(self, pages):
        for name, text in pages.items():
            for target in re.findall(r'href="([^"]*)"', text):
                path, _, anchor = target.partition("#")
                page = posixpath.normpath(posixpath.join(posixpath.dirname(name), path)) if path else name
                self.assertIn(page, pages, (name, target))
                if anchor:
                    self.assertIn(f'id="{anchor}"', pages[page], (name, target))

    def test_golden(self):
        for name in ("api.alloy", "shapes.alloy"):
            shutil.copy(data / name, self.root)
        self.run_tool("doc", "--output=out", "api.alloy", "shapes.alloy")
        pages = self.pages(self.root / "out")
        self.assertEqual(sorted(pages), [".alloydoc", "index.html", "modules/api.html", "modules/shapes.html"])
        self.check_links(pages)
        for name in ("api", "shapes"):
            body = pages[f"modules/{name}.html"].split("<body>")[1]
            self.golden(f"{name}.html", "<body>" + body)
        for text in pages.values():
            self.assertNotIn("<script", text)
            self.assertNotIn(str(self.root), text)
        self.assertNotIn("hidden", pages["modules/api.html"])
        self.assertNotIn("secret", pages["modules/shapes.html"])
        # Neither the order of arguments nor a second run makes a difference.
        self.run_tool("doc", "--output=again", "shapes.alloy", "api.alloy")
        self.assertEqual(self.pages(self.root / "again"), pages)

    def test_std(self):
        self.run_tool("doc", f"--output={self.root}/out", "std", "examples/hal", cwd=repo)
        pages = self.pages(self.root / "out")
        self.check_links(pages)
        self.assertIn('<a href="#SerialPort">SerialPort</a>', pages["modules/std/hal.html"])
        self.assertIn("SerialPort for SimSerial", pages["modules/std/hal.html"])
        self.run_tool("doc", "--output=x", repo / "std")
        self.assertEqual(pages["modules/std/crc.html"], self.pages(self.root / "x")["modules/std/crc.html"])

    def test_output_directory(self):
        (self.root / "src").mkdir()
        one, two = self.root / "src/one.alloy", self.root / "src/two.alloy"
        one.write_text("X :: 1;")
        two.write_text("Y :: 1;")
        mine = self.root / "mine"
        mine.mkdir()
        (mine / "file").write_text("keep")
        self.run_tool("doc", "--output=mine", "src", code=2)
        self.assertEqual([p.name for p in mine.iterdir()], ["file"])
        self.run_tool("doc", "src")
        out = self.root / "build/docs"
        (out / "extra.txt").write_text("keep")
        two.unlink()
        self.run_tool("doc", "src")
        self.assertEqual(sorted(p.name for p in out.rglob("*") if p.is_file()),
                         [".alloydoc", "extra.txt", "index.html", "one.html"])
        # A damaged list cannot make it remove files elsewhere.
        victim = self.root / "victim.html"
        victim.write_text("keep")
        (out / ".alloydoc").write_text(f"alloydoc 1\n../../victim.html\n{victim}\n")
        self.run_tool("doc", "src")
        self.assertTrue(victim.exists())
        before = (out / "index.html").read_text()
        one.write_text("X :: ;")
        self.run_tool("doc", "src", code=1)
        self.assertEqual((out / "index.html").read_text(), before)
        for args in ([], ["missing"], ["--wrong", "src"], ["build"]):
            self.run_tool("doc", *args, code=2)


class Editor(Base):
    def test_server(self):
        path = self.root / "a.alloy"
        doc = {"uri": path.as_uri()}
        text = "f :: () {\n  a:=1;\n}"
        messages = [("initialize", {}), ("textDocument/didOpen", {"textDocument": {**doc, "text": text}}),
                    ("textDocument/formatting", {"textDocument": doc}),
                    ("textDocument/didChange", {"textDocument": doc, "contentChanges": [{"text": "f :: ("}]}),
                    ("textDocument/formatting", {"textDocument": doc}), ("shutdown", {}), ("exit", {})]
        raw = ""
        for i, (method, params) in enumerate(messages):
            body = json.dumps({"jsonrpc": "2.0", "id": i, "method": method, "params": params})
            raw += f"Content-Length: {len(body)}\r\n\r\n{body}"
        out = self.run_tool("lsp", text=raw).stdout
        replies = [json.loads(x) for x in re.findall(r"^(\{.*?\})(?=Content-Length|\Z)", out, re.M | re.S)]
        self.assertTrue(replies[0]["result"]["capabilities"]["documentFormattingProvider"])
        warning, = replies[1]["params"]["diagnostics"]
        self.assertEqual((warning["code"], warning["severity"]), ("unused-local", 2))
        self.assertEqual(warning["range"], {"start": {"line": 1, "character": 2}, "end": {"line": 1, "character": 3}})
        edit, = replies[2]["result"]
        self.assertEqual(edit["newText"], "f :: () {\n    a := 1;\n}\n")
        self.assertEqual(replies[4]["result"], [])


if __name__ == "__main__":
    unittest.main()
