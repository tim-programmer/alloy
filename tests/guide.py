"""The programs and mistakes in docs/getting-started.md work as it says."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
guide = Path(__file__).resolve().parents[1] / "docs/getting-started.md"
blocks = re.findall(r"<!-- (file|error): (.+?) -->\n```\w+\n(.*?)```", guide.read_text(), re.S)


class Guide(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for kind, name, code in blocks:
            if kind == "file":
                (self.root / name).write_text(code, newline="\n")

    def run_tool(self, *args, status=0):
        result = subprocess.run([compiler, *args], cwd=self.root, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, status, result)
        return result

    def test_files(self):
        self.assertEqual({name for kind, name, _ in blocks if kind == "file"},
                         {"hello.alloy", "readings.alloy", "thermostat.alloy", "scale.h", "scale.c", "app.alloy",
                          "led.alloy"})

    def test_programs(self):
        self.run_tool("build", "hello.alloy", "hello")
        run = subprocess.run([self.root / "hello"], capture_output=True, text=True, timeout=10)
        self.assertEqual(run.stdout, "Hello, world!\n")
        self.run_tool("build", "app.alloy", "app", "scale.c")
        self.assertEqual(subprocess.run([self.root / "app"], timeout=10).returncode, 30)

    def test_tests(self):
        expected = "PASS averages_one_channel\nPASS no_readings\n2 passed, 0 failed\n"
        self.assertEqual(self.run_tool("test", "readings.alloy").stdout, expected)
        self.assertIn(expected, guide.read_text())
        for name in ("thermostat.alloy", "led.alloy"):
            self.assertIn(" passed, 0 failed", self.run_tool("test", name).stdout)
        self.run_tool("object", "--target=thumbv8m.main-none-eabi", "led.alloy", "led.o")

    def test_style(self):
        for path in self.root.glob("*.alloy"):
            self.run_tool("fmt", "--check", path.name)
            self.run_tool("lint", "--warnings-as-errors", path.name)

    def test_mistakes(self):
        mistakes = [(name, code) for kind, name, code in blocks if kind == "error"]
        self.assertEqual(len(mistakes), 5)
        for message, code in mistakes:
            with self.subTest(message=message):
                errors = subprocess.run([compiler, "check", "-"], input=code, text=True, capture_output=True,
                                        timeout=10)
                self.assertEqual(errors.returncode, 1, errors)
                self.assertEqual(re.findall(r"error: (.*)", errors.stderr), [message])


if __name__ == "__main__":
    unittest.main()
