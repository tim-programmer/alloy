"""Byte streams, the frame codec and the telemetry example built on them."""
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import unittest
import zlib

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


def frame(payload):
    body = bytes([len(payload)]) + payload
    return b"\xa5\x5a" + body + zlib.crc32(body).to_bytes(4, "big")


def decode(stream):
    """An independent decoder that looks at the whole stream at once."""
    events, i = [], 0
    while (i := stream.find(b"\xa5\x5a", i)) >= 0 and i + 2 < len(stream):
        size = stream[i + 2]
        if size > 64:
            events.append(("TooLong", b""))
            i += 2
            continue
        end = i + size + 7
        if end > len(stream):
            break
        good = stream[i:end] == frame(stream[i + 3:i + 3 + size])
        events.append(("Ready", stream[i + 3:i + 3 + size]) if good else ("BadChecksum", b""))
        i = end
    return events


def literal(data):
    return "[" + ", ".join(map(str, data)) + "]"


IMPORTS = f"""
#import "{repo}/std/frame.alloy";
#import "{repo}/examples/telemetry/script.alloy";
"""


class Frames(Base):
    def test_golden(self):
        """The frames in docs/streams.md, which derives the first one by hand."""
        self.assertEqual(frame(b"").hex(" "), "a5 5a 00 d2 02 ef 8d")
        text = (repo / "docs/streams.md").read_text()
        for payload in (b"", b"\x01\x07"):
            golden = frame(payload)
            self.assertIn(golden.hex(" ").upper(), text)
            self.passes(IMPORTS + f"""
#test golden :: () {{
    wire: [{len(golden)}]u8 = {literal(golden)};
    mut encoder := frame_encoder();
    mut port := script_port();
    // The payload begins after the marker and the length.
    #assert(frame_begin(&mut encoder, wire[3..{3 + len(payload)}]));
    #assert(frame_send(&mut encoder, &mut port, 100) == .Done && !frame_active(&encoder));
    #assert(port.sent == {len(golden)});
    for (i in 0..port.sent) {{ #assert(port.output[i] == wire[i]); }}
    mut decoder := frame_decoder();
    script_add(&mut port, wire[..]);
    #assert(frame_receive(&mut decoder, &mut port, 100) == .Ready);
    #assert(frame_payload(&decoder).len == {len(payload)} && !frame_started(&decoder));
}}
""")

    def decoder(self, stream, limit, stalls):
        """Compare all events for a stream with the independent decoder."""
        expected = decode(stream)
        checks = []
        for name, payload in expected:
            checks.append(f"expect(&mut d, &mut p, .{name}, {sum(payload)}, {len(payload)}, {payload[-1] if payload else 0});")
        split = [stream[i:i + 100] for i in range(0, len(stream), 100)]
        adds = "\n    ".join(f"part{i}: [{len(s)}]u8 = {literal(s)}; script_add(&mut p, part{i}[..]);" for i, s in enumerate(split))
        self.passes(IMPORTS + f"""
next :: (d: &mut FrameDecoder, p: &mut ScriptPort) -> FrameEvent {{
    for (_ in 0..5000) {{
        before := p.taken;
        event := frame_receive(&mut *d, &mut *p, {limit});
        if (p.taken - before > {limit}) {{ return .Failed; }}
        if (event == .Partial) {{ continue; }}
        if (event == .WouldBlock && p.taken < p.arrived) {{ continue; }}
        return event;
    }}
    return .Failed;
}}
expect :: (d: &mut FrameDecoder, p: &mut ScriptPort, event: FrameEvent, sum: u32, size: usize, last: u8) {{
    if (next(&mut *d, &mut *p) != event) {{ #trap("wrong event"); }}
    payload := frame_payload(&*d);
    if (payload.len != size) {{ #trap("wrong size"); }}
    mut total: u32 = 0;
    for (byte in &payload) {{ total += widen(u32, *byte); }}
    if (total != sum || (size > 0 && payload[size - 1] != last)) {{ #trap("wrong payload"); }}
}}
#test stream :: () {{
    mut d := frame_decoder();
    mut p := script_port();
    p.read_stalls = {stalls};
    {adds}
    {chr(10).join(checks)}
    #assert(next(&mut d, &mut p) == .WouldBlock);
}}
""")
        return [name for name, _ in expected]

    def test_chunks(self):
        """Limits and stalls cut the stream at every position."""
        stream = frame(b"one") + frame(b"") + frame(bytes(range(64)))
        for limit in (1, 2, 3, 5, 64, 1000):
            for stalls in (0, 0x55555555, 0xFFFFFFFE, 0x13370F0F):
                self.assertEqual(self.decoder(stream, limit, stalls), ["Ready"] * 3)

    def test_malformed(self):
        ready = frame(b"ok")
        long = b"\xa5\x5a\x41"
        for name, stream, events in [
            ("noise", b"\x00\xff\x5a\xa5\x00" + ready + b"\x5a" + ready, ["Ready", "Ready"]),
            ("repeated marker byte", b"\xa5\xa5" + ready, ["Ready"]),
            ("too long", long + ready, ["TooLong", "Ready"]),
            ("longest length", b"\xa5\x5a\xff" + ready, ["TooLong", "Ready"]),
            ("marker in place of length", b"\xa5\x5a" + ready, ["TooLong", "Ready"]),
            ("marker in payload", frame(ready) + ready, ["Ready", "Ready"]),
            ("truncated, next frame lost", frame(b"123456")[:-4] + ready + ready, ["BadChecksum", "Ready"]),
        ]:
            with self.subTest(name):
                self.assertEqual(self.decoder(stream, 7, 0x924), events)

    def test_every_bit(self):
        """No single flipped bit after the marker gives a valid frame."""
        good = frame(b"\x01\x07")
        tests = []
        for bit in range(len(good) * 8):
            bad = bytearray(good)
            bad[bit // 8] ^= 1 << bit % 8
            tests.append(literal(bad))
        self.passes(IMPORTS + f"""
#test flips :: () {{
    mut frames: [{len(tests)}][{len(good)}]u8 = [{", ".join(tests)}];
    good: [{len(good)}]u8 = {literal(good)};
    for (bytes in &frames) {{
        mut d := frame_decoder();
        for (byte in &*bytes) {{ #assert(frame_add(&mut d, *byte) != .Ready && frame_payload(&d).len == 0); }}
        // After a reset the decoder works as if it were new.
        frame_reset(&mut d);
        mut last: FrameEvent = .Partial;
        for (byte in &good) {{ last = frame_add(&mut d, *byte); }}
        #assert(last == .Ready && frame_payload(&d).len == 2);
    }}
}}
""")

    def test_random(self):
        rng = random.Random(53)
        seen = set()
        for _ in range(25):
            stream = b""
            while len(stream) < 380:
                data = bytearray(frame(bytes(rng.choices([0, 0x5A, 0xA5, 7, 255], k=rng.choice([0, 1, 5, 64])))))
                change = rng.randrange(6)
                if change == 0:
                    data[rng.randrange(len(data))] ^= 1 << rng.randrange(8)
                elif change == 1:
                    del data[rng.randrange(len(data)):]
                elif change == 2:
                    data += bytes(rng.choices([0, 0x5A, 0xA5, 200], k=rng.randrange(6)))
                stream += data
            seen.update(self.decoder(stream, rng.choice([1, 4, 9, 200]), rng.getrandbits(32) & ~1))
        self.assertEqual(seen, {"Ready", "BadChecksum", "TooLong"})

    def test_sending(self):
        """Stalls, limits and a failure neither lose nor repeat a byte."""
        payload = bytes(range(100, 164))
        wire = frame(payload)
        for limit in (1, 3, 100):
            for stalls in (0, 0xAAAAAAAA, 0xFFFFFFFE, 0x0F0F1337):
                self.passes(IMPORTS + f"""
#test sends :: () {{
    wire: [71]u8 = {literal(wire)};
    data: [64]u8 = {literal(payload)};
    mut e := frame_encoder();
    mut p := script_port();
    #assert(frame_send(&mut e, &mut p, 9) == .Done && p.sent == 0);
    #assert(!frame_begin(&mut e, wire[..65]) && !frame_active(&e));
    #assert(frame_begin(&mut e, data[..]));
    // The frame under way is not disturbed.
    #assert(!frame_begin(&mut e, "x"));
    p.write_stalls = {stalls};
    p.write_error_at = 40;
    mut failures := 0;
    for (_ in 0..5000) {{
        before := p.sent;
        match (frame_send(&mut e, &mut p, {limit})) {{
            .Done => {{ break; }},
            .Failed => {{ failures += 1; #assert(p.sent == 40); }},
            .Partial => {{ #assert(p.sent - before == {limit}); }},
            .WouldBlock => {{}},
        }}
        #assert(p.sent - before <= {limit});
    }}
    #assert(failures == 1 && !frame_active(&e) && p.sent == 71);
    for (i in 0..p.sent) {{ #assert(p.output[i] == wire[i]); }}
    // The next frame starts afresh, also after a cancelled one.
    #assert(frame_begin(&mut e, data[..]) && frame_begin(&mut e, "") == false);
    frame_advance(&mut e); frame_advance(&mut e); frame_advance(&mut e);
    frame_cancel(&mut e);
    #assert(frame_begin(&mut e, ""));
    p.sent = 0; p.write_stalls = 0;
    #assert(frame_send(&mut e, &mut p, 7) == .Done && p.sent == 7 && p.output[6] == 0x8D);
}}
""")

    def test_device_error(self):
        """Lost bytes end the partial frame, so the rest cannot join another."""
        data = frame(b"lost") + frame(b"kept")
        self.passes(IMPORTS + f"""
#test recovers :: () {{
    data: [{len(data)}]u8 = {literal(data)};
    mut d := frame_decoder();
    mut p := script_port();
    script_add(&mut p, data[..]);
    p.read_error_at = 6;
    #assert(frame_receive(&mut d, &mut p, 100) == .Failed && !frame_started(&d));
    #assert(frame_receive(&mut d, &mut p, 100) == .Ready && frame_payload(&d)[0] == 107);
    #assert(frame_receive(&mut d, &mut p, 100) == .WouldBlock && frame_payload(&d).len == 4);
    #assert(frame_receive(&mut d, &mut p, 0) == .Partial);
    frame_add(&mut d, 0);
    #assert(frame_payload(&d).len == 0);
}}
""")

    def test_storage(self):
        """The sizes in docs/streams.md."""
        self.run_tool("check", target, "-", text=IMPORTS + "#assert(size_of(FrameDecoder) == 80 && size_of(FrameEncoder) == 76);")

    def test_payload_borrow(self):
        error = self.run_tool("check", "-", code=1, text=IMPORTS + """
f :: () { mut d := frame_decoder(); p := frame_payload(&d); frame_add(&mut d, 1); _ := p.len; }""")
        self.assertIn("active borrow", error)

    def test_checksum_pieces(self):
        data = bytes(range(0, 250, 3))
        self.passes(f"""
#import "{repo}/std/crc.alloy";
#test pieces :: () {{
    data: [{len(data)}]u8 = {literal(data)};
    mut state := crc32_start();
    #assert(crc32_finish(state) == 0 && crc32("123456789") == 0xCBF43926);
    for (byte in &data) {{ state = crc32_add(state, *byte); }}
    #assert(crc32_finish(state) == {zlib.crc32(data)} && crc32(data[..]) == {zlib.crc32(data)});
}}
""")


if __name__ == "__main__":
    unittest.main()
