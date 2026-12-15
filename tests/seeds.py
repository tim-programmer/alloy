"""Seed programs and fuzz regressions: verdicts, cleanup traces and properties.

Only the checked-in programs are executed, and only those written by hand.
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
fuzz = Path(__file__).resolve().parents[1] / "fuzz"
valid = sorted((fuzz / "seeds/valid").glob("*.alloy"))
invalid = sorted((fuzz / "seeds/invalid").glob("*.alloy"))
syntax = sorted((fuzz / "seeds/syntax").glob("*.alloy"))
regressions = sorted((fuzz / "regressions").glob("*.alloy"))
targets = ["", "--target=thumbv8m.main-none-eabi", "--target=thumbv7em-none-eabi", "--target=thumbv7m-none-eabi", "--target=thumbv8m.base-none-eabi", "--target=thumbv6m-none-eabi", "--target=riscv32-unknown-elf"]


def run(*args, text=None):
    return subprocess.run([compiler, *filter(None, args)], input=text, text=True, capture_output=True, timeout=60)


class Seeds(unittest.TestCase):
    def test_valid(self):
        """The tests inside observe drops, deferred calls and suspension."""
        for path in valid:
            with self.subTest(path=path.name):
                result = run("test", path)
                self.assertEqual(result.returncode, 0, result)
                if path.name != "device.alloy":
                    self.assertIn("PASS", result.stdout)

    def test_invalid(self):
        """Each program is rejected for the reason named in its first line."""
        for path in invalid:
            with self.subTest(path=path.name):
                expected = path.read_text().split("\n")[0].removeprefix("// error: ")
                result = run("check", path)
                self.assertEqual(result.returncode, 1, result)
                self.assertEqual(re.search(r"error: (.*)", result.stderr)[1], expected)

    def test_regressions(self):
        for path in regressions:
            for target in targets:
                with self.subTest(path=path.name, target=target):
                    self.assertIn(run("check", target, path).returncode, (0, 1))

    def test_messages_are_deterministic(self):
        for path in invalid + regressions:
            with self.subTest(path=path.name):
                self.assertEqual(len({run("check", path).stderr for _ in range(3)}), 1)

    def test_formatting(self):
        for path in valid + invalid + syntax + regressions:
            with self.subTest(path=path.name):
                once = run("fmt", "-", text=path.read_text())
                if once.returncode:
                    self.assertNotEqual(run("parse", path).returncode, 0)
                    continue
                self.assertEqual(run("fmt", "-", text=once.stdout).stdout, once.stdout)
                self.assertEqual(run("ast", path).stdout, run("ast", "-", text=once.stdout).stdout)

    def test_cached_builds_equal_clean_builds(self):
        with tempfile.TemporaryDirectory(prefix="alloy seeds ") as tmp:
            for path in valid + regressions:
                for target in targets[1:]:
                    outputs = []
                    for flags in ([], [f"--cache-dir={tmp}/cache"], [f"--cache-dir={tmp}/cache"]):
                        out = Path(tmp) / "out.o"
                        out.unlink(missing_ok=True)
                        result = run("object", *flags, target, path, out)
                        outputs.append((result.returncode, result.stderr, out.exists() and out.read_bytes()))
                    with self.subTest(path=path.name, target=target):
                        self.assertEqual(outputs[0], outputs[1])
                        self.assertEqual(outputs[0], outputs[2])
            self.assertTrue(os.listdir(f"{tmp}/cache/objects"))


if __name__ == "__main__":
    unittest.main()
