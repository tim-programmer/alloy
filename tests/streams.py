"""Byte streams, the frame codec and the telemetry example built on them."""
from pathlib import Path
import os
import random
import re
import shutil
import struct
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
#import "{repo.as_posix()}/std/io.alloy";
#import "{repo.as_posix()}/examples/hal/sim.alloy";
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
#import "{repo.as_posix()}/std/io.alloy";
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
#import "{repo.as_posix()}/std/frame.alloy";
#import "{repo.as_posix()}/examples/telemetry/script.alloy";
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
#import "{repo.as_posix()}/std/crc.alloy";
#test pieces :: () {{
    data: [{len(data)}]u8 = {literal(data)};
    mut state := crc32_start();
    #assert(crc32_finish(state) == 0 && crc32("123456789") == 0xCBF43926);
    for (byte in &data) {{ state = crc32_add(state, *byte); }}
    #assert(crc32_finish(state) == {zlib.crc32(data)} && crc32(data[..]) == {zlib.crc32(data)});
}}
""")


class Uart:
    """The registers that the telemetry firmware uses. Like the real one it has a data and a shift register in each
    direction. A byte takes 1040 cycles at 12 MHz, or as many more as the core is faster."""

    def __init__(self, sent, clocks):
        self.clocks = clocks
        self.BYTE = 1040 * clocks.megahertz // 12
        # Pairs of arrival time and byte.
        self.incoming = sent
        self.time = self.systick = self.idle = 0
        self.data = None
        self.overrun = self.framing = False
        self.output = []
        self.overruns = 0
        self.control = self.enabled = 0

    def arrive(self):
        while self.incoming and self.incoming[0][0] <= self.time:
            value = self.incoming.pop(0)[1]
            if self.data is not None or self.overrun:
                self.overrun = True
                self.overruns += 1
            elif value is None:
                self.data, self.framing = 0, True
            else:
                self.data = value

    def requests(self):
        """Whether the UART asks for an interrupt that the program enabled."""
        if not self.enabled & 0x80:
            return False
        self.arrive()
        return bool(self.control >> 21 & 1 and self.data is not None or self.control >> 27 & 1 and self.overrun
                    or self.control >> 25 & 1 and self.framing
                    or self.control >> 23 & 1 and self.idle - self.time <= self.BYTE)

    def read(self, address, plain):
        self.arrive()
        if address == 0x500B4014:
            ready = self.idle - self.time <= self.BYTE
            return (ready << 23) | ((self.data is not None) << 21) | (self.overrun << 19) | (self.framing << 17)
        if address == 0x500B401C:
            value, self.data = self.data, None
            return value or 0
        if address == 0xE000E010:
            period = self.clocks.megahertz * 1000
            ended = self.time // period > self.systick // period
            self.systick = self.time
            return 5 | (ended << 16)
        return self.clocks.read(address, plain)

    def write(self, address, value):
        self.clocks.write(address, value)
        if address == 0xE000E014:
            # One tick is a millisecond, and the clock does not change any more.
            assert value == self.clocks.megahertz * 1000 - 1 == self.clocks.core * 1000 - 1, "wrong tick"
        if address == 0x500B4018:
            self.control = value
        if address == 0xE000E104:
            self.enabled |= value
        if address == 0xE000E184:
            self.enabled &= ~value
        if address == 0x500B4014:
            self.overrun &= not value >> 19 & 1
            self.framing &= not value >> 17 & 1
        if address == 0x500B401C:
            assert self.idle - self.time <= self.BYTE, "write to a full transmitter"
            self.idle = max(self.idle, self.time) + self.BYTE
            self.output.append(value & 0xFF)


class Clocks:
    """SCG0, SPC0 and FMU0, as far as the firmware uses them. Everything is ready at once, but steps in an order
    that the chip does not allow fail. The values after reset are from NXP's description."""
    RESET = {0x50044014: 0x3000000, 0x50044300: 0x3000031, 0x50044500: 0, 0x50045040: 1, 0x50045100: 0x3F100615,
             0x50043008: 0, 0x5004450C: 1, 0x50044510: 1, 0x50044514: 1, 0x50044518: 0x4F4C, 0x50044528: 0x80000000,
             0x50044800: 8, 0x50026028: 0xAAAAAAAA, 0x5002602C: 0xAAAAAAAA}

    def __init__(self, megahertz):
        self.megahertz, self.core = megahertz, 48
        self.values = dict(self.RESET)

    def read(self, address, plain):
        value = self.values.get(address, plain)
        if address == 0x50044010:
            return self.values[0x50044014]
        if address == 0x50044300:
            return value | (value & 1) << 24
        if address == 0x50044500:
            return value | (value & 3 == 3) << 24
        if address == 0x50045040:
            return value | (value >> 30 & 1) << 31
        return value

    def write(self, address, value):
        if address >> 12 not in (0x50043, 0x50044, 0x50045, 0x50026):
            return
        old = self.values.get(address, 0)
        self.values[address] = value
        if address in (0x50045100, 0x50043008, 0x50045040):
            assert self.core == 12, "voltage or wait states changed at full speed"
        if address == 0x50045100 and (old ^ value) & 0xC0C:
            assert old & 0x1000 and (old ^ value) & 0xC0C in (0xC00, 0xC, 0x800, 8), "two regulators at once"
        if 0x50044504 <= address <= 0x50044528:
            assert not self.values[0x50044500] & 3, "running PLL changed"
        if address == 0x50044014:
            source = value >> 24 & 15
            assert source in (2, 5), "unknown clock"
            self.core = 12 if source == 2 else self.pll()

    def pll(self):
        """Checks what 150 MHz need and returns the frequency of PLL0."""
        v = self.values
        assert v[0x50045100] & 0xF0D == 0xE0D, "core voltage or drive strength"
        assert v[0x50045040] == 3 and v[0x50043008] & 15 == 3, "SRAM margin or flash wait states"
        assert v[0x50044500] == 3 and v[0x50044300] & 1 and not v[0x50044308], "PLL or its oscillator is off"
        assert v[0x50044504] == 1 << 25 | 27 << 4 | 13 << 10 and not v[0x50044528], "PLL settings"
        # Each divider was written and then requested.
        n, m, p = (v[0x50044000 + i] for i in (0x50C, 0x510, 0x514))
        assert n & m & p & 0x80000000, "divider not requested"
        return 48 * (m & 0xFFFF) // (n & 0xFF) // (2 * (p & 31))


class Telemetry(Base):
    images = ("telemetry", "telemetry-flash", "telemetry-irq", "telemetry-irq-flash")
    budgets = ["--max-flash=6144", "--max-ram=6144", "--max-stack=1024"]

    def project(self, root, *args, code=0):
        for name in ("examples", "std"):
            shutil.copytree(repo / name, root / name, ignore=shutil.ignore_patterns("build", "kernel"), dirs_exist_ok=True)
        shutil.copy(repo / "telemetry.build.alloy", root)
        result = subprocess.run([compiler, "project", *args, "telemetry.build.alloy"], cwd=root, text=True,
                                capture_output=True, timeout=120)
        self.assertEqual(result.returncode, code, result)
        return result.stdout if code == 0 else result.stderr

    def test_model(self):
        self.assertNotIn("telemetry", (repo / "build.alloy").read_text())
        with tempfile.TemporaryDirectory() as tmp:
            output = self.project(Path(tmp))
            self.assertIn("10 passed, 0 failed", output)
            self.assertIn("7 passed, 0 failed", output)
            self.assertIn("6 passed, 0 failed", output)

    def test_images(self):
        """Budgets, a known stack bound and no symbols from elsewhere."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.project(root, target, *self.budgets)
            out = root / "build/alloy/thumbv8m.main-none-eabi"
            for name in self.images:
                symbols = subprocess.check_output(["llvm-nm", out / f"{name}.elf"], text=True)
                self.assertNotRegex(symbols, r"(?i) U |vtable|malloc|alloc\b|free\b|mem(set|cpy|move)|__aeabi|printf")
            error = self.project(root, target, "--max-stack=512", code=1)
            self.assertIn("stack", error)
            # Nothing here is ever offered for programming.
            error = self.project(root, "--board=frdm-mcxn947", "--flash", "--probe=NONE", code=1)
            self.assertIn("requires a build_flash", error)

    @staticmethod
    def megahertz(elf):
        return 150 if "irq" in elf.name else 12

    def emulate(self, elf, sent, cycles, cost=1):
        """Run the image from reset with bytes arriving at the UART. Every
        instruction takes `cost` cycles, and so does nothing else except entering
        and leaving an interrupt."""
        import unicorn
        from unicorn import arm_const
        uart = Uart(sent, Clocks(self.megahertz(elf)))
        cpu = unicorn.Uc(unicorn.UC_ARCH_ARM, unicorn.UC_MODE_THUMB | unicorn.UC_MODE_MCLASS)
        for address, size in ((0x10000000, 0x20000), (0x30000000, 0x8000), (0x50000000, 0x200000), (0xE000E000, 0x1000)):
            cpu.mem_map(address, size)
        data = elf.read_bytes()
        offset, = struct.unpack_from("<I", data, 28)
        size, count = struct.unpack_from("<HH", data, 42)
        for i in range(count):
            kind, start, _, physical, length = struct.unpack_from("<5I", data, offset + i * size)
            if kind == 1:
                cpu.mem_write(physical, data[start:start + length])
        names = {row.split()[2]: int(row.split()[0], 16) for row in
                 subprocess.check_output(["llvm-nm", elf], text=True).splitlines()}
        base = 0x10000000 if "flash" in elf.name else 0x30000000
        stack, reset = struct.unpack("<II", cpu.mem_read(base, 8))
        cpu.mem_write(stack - 4096, b"\xA5" * 4096)

        # Unicorn has no interrupt controller. The loop below stacks registers
        # like the processor does. This address stands in for EXC_RETURN.
        leave = 0x10010000
        cpu.mem_write(leave, b"\x00\xbf" * 8)
        saved = [getattr(arm_const, f"UC_ARM_REG_{name}") for name in
                 ("R0", "R1", "R2", "R3", "R12", "LR", "PC", "XPSR")]
        conditional = active = False
        uart.interrupts = uart.longest = began = 0

        def step(_, address, size, __):
            nonlocal conditional
            if address == leave:
                cpu.emu_stop()
                return
            if conditional:
                conditional -= 1
            elif not active and uart.requests() and not cpu.reg_read(arm_const.UC_ARM_REG_PRIMASK):
                cpu.emu_stop()
                return
            elif size == 2:
                # The instructions after IT depend on state that is not stacked here.
                code, = struct.unpack("<H", cpu.mem_read(address, 2))
                if code & 0xFF00 == 0xBF00 and code & 15:
                    conditional = 4 - (code & -code).bit_length() + 1
            uart.time += cost

        def access(_, kind, address, size, value, __):
            if kind == unicorn.UC_MEM_WRITE:
                uart.write(address, value)
            else:
                plain, = struct.unpack("<I", cpu.mem_read(address, 4))
                cpu.mem_write(address, struct.pack("<I", uart.read(address, plain)))

        cpu.hook_add(unicorn.UC_HOOK_CODE, step)
        for begin, end in ((0x50000000, 0x501FFFFF), (0xE000E010, 0xE000E01F), (0xE000E100, 0xE000E1FF)):
            cpu.hook_add(unicorn.UC_HOOK_MEM_READ | unicorn.UC_HOOK_MEM_WRITE, access, begin=begin, end=end)
        cpu.reg_write(arm_const.UC_ARM_REG_SP, stack)
        stopped = names["finished" if "finished" in names else "stopped"] & ~1
        place = reset
        while uart.time < cycles:
            cpu.emu_start(place, stopped, count=(cycles - uart.time) // cost + 1)
            place = cpu.reg_read(arm_const.UC_ARM_REG_PC)
            if place == stopped:
                break
            sp = cpu.reg_read(arm_const.UC_ARM_REG_SP)
            if place == leave:
                for register, value in zip(saved, struct.unpack("<8I", cpu.mem_read(sp, 32))):
                    if register != arm_const.UC_ARM_REG_PC:
                        cpu.reg_write(register, value)
                    else:
                        place = value
                cpu.reg_write(arm_const.UC_ARM_REG_SP, frames.pop())
                active = False
                uart.longest = max(uart.longest, uart.time - began)
            elif not active and uart.requests():
                frames = [sp]
                sp = (sp & ~7) - 32
                values = [cpu.reg_read(register) for register in saved]
                values[6] = place
                cpu.mem_write(sp, struct.pack("<8I", *values))
                cpu.reg_write(arm_const.UC_ARM_REG_SP, sp)
                cpu.reg_write(arm_const.UC_ARM_REG_LR, leave | 1)
                place, = struct.unpack("<I", cpu.mem_read(base + 55 * 4, 4))
                active, began = True, uart.time
                uart.interrupts += 1
            else:
                continue
            place |= 1
            uart.time += 12
        uart.status, = struct.unpack("<I", cpu.mem_read(names["alloy_status"], 4))
        left = bytes(cpu.mem_read(stack - 4096, 4096))
        uart.stack = 4096 - next(i for i, byte in enumerate(left) if byte != 0xA5)
        return uart

    def test_emulation(self):
        """The linked images answer over a simulated UART at full speed."""
        try:
            import unicorn  # noqa: F401
        except ImportError:
            self.skipTest("install unicorn to emulate the telemetry images")

        def at(start, data):
            """Bytes one after the other, `start` byte times after reset."""
            return [((start + i) * byte_time, byte) for i, byte in enumerate(data)]

        def read(sequence):
            return frame(bytes([1, sequence]))

        def replies(uart):
            return decode(bytes(uart.output))

        def reading(sequence):
            return ("Ready", bytes([0x81, sequence]) + (20000 + 25 * sequence).to_bytes(4, "big"))

        def counters(sequence, *values):
            return ("Ready", bytes([0x82, sequence]) + b"".join(v.to_bytes(4, "big") for v in values))

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for level in ("-O2", "-Os", "-Oz"):
                self.project(root, target, level, "--stack")
                out = root / "build/alloy/thumbv8m.main-none-eabi"
                for name in self.images:
                    with self.subTest(level=level, image=name):
                        elf = out / f"{name}.elf"
                        # The fast images get fewer instructions than one per cycle,
                        # so that both have about 1000 for each byte.
                        speed = self.megahertz(elf) // 12
                        byte_time = 1040 * self.megahertz(elf) // 12
                        # Requests without a pause, then one damaged by the line.
                        burst = read(0) + read(255) + frame(b"\x07\x03") + frame(b"\x02\x04")
                        cut = read(5)[:6]
                        sent = at(20, burst) + at(150, cut + bytes([0]))
                        sent[-1] = (sent[-1][0], None)
                        # A truncated request, a pause and two more.
                        sent += at(220, read(6)[:4]) + at(600, read(7) + frame(b"\x02\x08"))
                        uart = self.emulate(elf, sent, 700 * byte_time, speed)
                        self.assertEqual(uart.overruns, 0)
                        self.assertEqual(replies(uart), [
                            reading(0), reading(255), ("Ready", b"\xFF\x03"), counters(4, 3, 0, 0, 0, 0, 0),
                            reading(7), counters(8, 5, 0, 0, 1, 1, 0)])
                        self.assertEqual(uart.status, 0x10006)
                        bound = re.search(r'"stack": *(\d+)', (out / f"{name}.resources.json").read_text())
                        if bound:
                            self.assertLessEqual(uart.stack, int(bound[1]))
                        if os.environ.get("ALLOY_VERBOSE"):
                            print(level, name, "stack", uart.stack, "bound", bound and bound[1])
                        if "irq" in name:
                            self.assertGreater(uart.interrupts, 50)
                            self.flood(elf, level)

    def flood(self, elf, level):
        """Requests without a pause and only 520 instructions for each byte,
        where the polled images lose bytes. That is two cycles per instruction at
        12 MHz, or 25 at 150. Neither the UART nor the queue loses any here."""
        byte_time = 1040 * self.megahertz(elf) // 12
        rng = random.Random(level)
        asked = [(rng.choice((1, 1, 2, 7)), i) for i in range(30)]
        start, end = 200 * byte_time, 800 * byte_time
        sent = [(start + i * byte_time, byte) for i, byte in enumerate(b"".join(frame(bytes(r)) for r in asked))]
        sent += [(end + i * byte_time, byte) for i, byte in enumerate(frame(b"\x02\x63"))]
        uart = self.emulate(elf, sent, end + 80 * byte_time, cost=byte_time // 520)
        replies = [payload for _, payload in decode(bytes(uart.output))]
        counters = struct.unpack(">6I", replies.pop()[2:])
        self.assertEqual((uart.overruns, counters[0]), (0, len(replies)))
        self.assertEqual((counters[0] + counters[1], *counters[2:]), (30, 0, 0, 0, 0))
        # The answered ones keep their order.
        left = iter(i for _, i in asked)
        self.assertTrue(all(any(reply[1] == i for i in left) for reply in replies))
        # The handler must end within one byte time, or the UART overruns.
        self.assertLess(uart.longest, byte_time // 2)
        if os.environ.get("ALLOY_VERBOSE"):
            print(level, elf.name, "longest handler", uart.longest // (byte_time // 520), "instructions")


if __name__ == "__main__":
    unittest.main()
