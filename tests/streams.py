"""Byte streams, the frame codec and the telemetry example built on them."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
target = "--target=thumbv8m.main-none-eabi"


class Base(unittest.TestCase):
    def run_tool(self, *args, text=None, code=0):
        result = subprocess.run([compiler, *args], input=text, text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, (text, result))
        return result.stdout if code == 0 else result.stderr

    def passes(self, text, count=1):
        self.assertIn(f"{count} passed, 0 failed", self.run_tool("test", "-", text=text))


class Streams(Base):
    def test_example(self):
        self.assertIn("3 passed, 0 failed", self.run_tool("test", repo / "examples/streams.alloy"))

    def test_calls(self):
        """A generic bound calls the device, a trait object calls through a pointer."""
        for options in ([], [target]):
            ir = self.run_tool("ir", *options, repo / "examples/streams.alloy")
            bodies = dict(re.findall(r'^define [^\n]*? @"?([\w.]+)"?\([^\n]*\{\n(.*?)^\}', ir, re.S | re.M))
            calls = {name: re.findall(r"call [^@%\n]*(?:%\w+ )?([@%][\w.]+)\(", body) for name, body in bodies.items()}
            reads = {callee for name, body in calls.items() if "source_read" in name for callee in body}
            self.assertEqual(reads, {"@queue_poll_read", "@script_poll_read", "@read_result"})
            writes = {callee for name, body in calls.items() if "sink_write" in name for callee in body}
            self.assertEqual(writes, {"@queue_poll_write", "@script_poll_write", "@write_result"})
            for name in ("sum_dynamic", "send_dynamic"):
                self.assertTrue(any(callee.startswith("%") for callee in calls[name]), calls[name])
                self.assertFalse([callee for callee in calls[name] if "_poll_" in callee])
            indirect = {name for name, body in calls.items() if any(c.startswith("%") for c in body)}
            self.assertEqual(indirect, {"sum_dynamic", "send_dynamic"})

    def test_serial_port(self):
        """Any SerialPort works as a stream, and its faults become errors."""
        self.passes(f"""
#import "{repo}/std/io.alloy";
#import "{repo}/examples/hal/sim.alloy";
#insert serial_poll_read(SimSerial) as sim_poll_read;
#insert serial_poll_write(SimSerial) as sim_poll_write;
#impl ByteSource for SimSerial {{ poll_read = sim_poll_read; }}
#impl ByteSink for SimSerial {{ poll_write = sim_poll_write; }}
next :: (port: &mut SimSerial) -> u32 {{
    match (source_read(port)) {{ .Byte(b) => {{ return widen(u32, b); }}, .WouldBlock => {{ return 1000; }}, .Failed => {{ return 2000; }}, }}
}}
#test stream :: () {{
    mut port := sim_serial([255, 0, 0, 0, 0, 0, 0, 0], 2, 1);
    #assert(next(&mut port) == 255);
    port.fault = true;
    #assert(next(&mut port) == 2000 && next(&mut port) == 0 && next(&mut port) == 1000);
    #assert(sink_write(&mut port, 7) == .Done && sink_write(&mut port, 8) == .WouldBlock);
    #assert(sink_write(&mut port, 8) == .Done && port.sent == 2 && port.output[1] == 8);
}}
""", 6)

    def test_codes(self):
        self.passes(f"""
#import "{repo}/std/io.alloy";
class :: (code: u32) -> u32 {{
    match (read_result(code)) {{ .Byte(b) => {{ return widen(u32, b); }}, .WouldBlock => {{ return 1000; }}, .Failed => {{ return 2000; }}, }}
}}
#test codes :: () {{
    for (n in IO_DONE..700) {{
        if (n == IO_WOULD_BLOCK) {{ #assert(class(n) == 1000 && write_result(n) == .WouldBlock); continue; }}
        // A code that only makes sense for the other direction is a failure.
        #assert(class(n) == 2000);
        #assert((write_result(n) == .Done) == (n == IO_DONE));
    }}
    for (n in 0..IO_DONE) {{ #assert(class(n) == n && write_result(n) == .Failed); }}
    #assert(class(IO_ERROR) == 2000 && write_result(IO_ERROR) == .Failed);
}}
""")


if __name__ == "__main__":
    unittest.main()
