"""Tests on a board, with a stand-in for LinkServer that runs no code.

It keeps the memory and registers that the compiler writes, and answers each
start of the program with the next outcome in OUTCOMES. Give --hardware after
the compiler to run a file on a connected FRDM-MCXN947 as well.
"""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
hardware = "--hardware" in sys.argv
if hardware:
    sys.argv.remove("--hardware")
repo = Path(__file__).resolve().parents[1]
board = "--board=frdm-mcxn947"
MAGIC = 0x414C4C59
PASS = {0: 1, 4: MAGIC}


def program(path, text):
    """Writes a Python script that runs as a program, and gives the path that runs it.
    Windows runs no script by itself, so there a .cmd file starts it."""
    path.write_text(text)
    path.chmod(0o755)
    if sys.platform != "win32":
        return path
    wrapper = path.with_suffix(".cmd")
    wrapper.write_text(f'@"{sys.executable}" "{path}" %*\n')
    return wrapper

SERVER = r'''#!/usr/bin/env python3
import json, os, re, socket, sys
args = sys.argv[1:]
log = open(os.environ["LOG"], "a")
print(json.dumps(args), file=log, flush=True)
mode = os.environ.get("MODE", "")
if mode == "absent":
    sys.exit("No probes matched")
if mode == "mute":
    import time
    print(os.getpid(), file=log, flush=True)
    listener = socket.create_server(("127.0.0.1", int(args[args.index("--gdb-port") + 1])))
    link = listener.accept()
    time.sleep(100)
outcomes = json.loads(os.environ["OUTCOMES"])
listener = socket.create_server(("127.0.0.1", int(args[args.index("--gdb-port") + 1])))
link, _ = listener.accept()
link.settimeout(20)
memory, registers, data = {}, [0] * 26, b""


def send(text):
    # Shorten runs like real servers do, and split packets across segments.
    def shorten(m):
        n = min(len(m[0]) - 1, 97)
        while chr(n + 29) in "#$+-" or n < 3:
            n -= 1
            if n < 3:
                return m[0]
        return m[1] + "*" + chr(n + 29) + m[1] * (len(m[0]) - 1 - n)
    if mode == "shorten":
        text = re.sub(r"(.)\1{3,}", shorten, text)
    raw = ("$%s#%02x" % (text, sum(text.encode()) % 256)).encode()
    for part in (raw[:3], raw[3:]):
        link.sendall(part)


while True:
    found = re.match(rb"\+*(?:\$([^#]*)#(..)|(\x03))", data, re.S)
    if not found:
        more = link.recv(65536)
        if not more:
            break
        data += more
        continue
    data = data[found.end():]
    if found[3]:
        send("S02")
        continue
    text = found[1].decode()
    assert sum(found[1]) % 256 == int(found[2], 16), text
    link.sendall(b"+")
    if text == "qSupported":
        send("PacketSize=400;qXfer:features:read+")
    elif text == "?":
        send("S05")
    elif text[0] == "M":
        place, bytes_ = text[1:].split(":")
        address, size = (int(x, 16) for x in place.split(","))
        assert len(bytes_) == 2 * size and len(text) <= 0x400
        for i, b in enumerate(bytes.fromhex(bytes_)):
            memory[address + i] = b ^ (mode == "broken")
        if address == 0xE000ED0C and bytes_ == "0400fa05":
            print('"reset"', file=log, flush=True)
            break
        send("OK")
    elif text[0] == "m":
        address, size = (int(x, 16) for x in text[1:].split(","))
        send(bytes(memory[address + i] for i in range(size)).hex())
    elif text[0] == "P":
        number, value = text[1:].split("=")
        registers[int(number, 16)] = int.from_bytes(bytes.fromhex(value), "little")
        send("OK")
    elif text == "g":
        send("".join(r.to_bytes(4, "little").hex() for r in registers[:16]) + "00" * 64)
    elif text == "c":
        words = [int.from_bytes(bytes(memory.get(0x30000000 + 4 * i + j, 0) for j in range(4)), "little")
                 for i in range(172)]
        system = {hex(a): int.from_bytes(bytes(memory[a + j] for j in range(4)), "little")
                  for a in (0xE000E010, 0xE000ED0C, 0xE000EDFC)}
        print(json.dumps({"vectors": words, "registers": registers, "system": system,
                          "size": sum(0x30000000 <= a < 0x30060000 for a in memory)}), file=log, flush=True)
        outcome = outcomes.pop(0)
        if outcome == "lost":
            break
        send("O" + b"console".hex())
        if outcome != "hang":
            for number, value in outcome.items():
                registers[int(number)] = value
            send("T05thread:1;")
    else:
        send("")
'''


class Board(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="alloy board ")
        self.addCleanup(tmp.cleanup)
        self.log = Path(tmp.name) / "log"
        self.temporary = Path(tmp.name) / "tmp"
        self.temporary.mkdir()
        self.tool = program(Path(tmp.name) / "LinkServer", SERVER)

    def run_tests(self, source, outcomes, code=0, mode="", args=(), inputs=()):
        self.log.write_text("")
        env = dict(os.environ, ALLOY_LINKSERVER=str(self.tool), LOG=str(self.log), MODE=mode, TMPDIR=str(self.temporary),
                   OUTCOMES=json.dumps(outcomes))
        result = subprocess.run([compiler, "test", board, *args, "-", *inputs], input=source, env=env, text=True,
                                capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, result)
        self.assertEqual(list(self.temporary.iterdir()), [])
        lines = [json.loads(line) for line in self.log.read_text().splitlines()]
        return result.stdout, result.stderr, lines

    def test_outcomes(self):
        source = """
            #register(rw, 0xE000E010) TICK: u32;
            tick :: () { #unsafe reg_store(TICK, 0); }
            #interrupt(15) Tick :: () { tick(); }
            #interrupt(20) Other :: () { }
            #test good :: () { #assert(1 == 1); }
            #test wrong :: () { x := 3; #assert(x == 3); #assert(x == 4); }
            #test fault :: () { }
            #test recursion :: () { }
            #test stray :: () { }
            #test simulated :: () { simulate_interrupt(Tick, 1); }
            #test again :: () { }
        """
        fault = {0: 3, 1: 3, 2: 0x30000010, 3: 0x8200, 4: MAGIC}
        out, err, log = self.run_tests(source, [
            PASS, {0: 2, 1: 1, 4: MAGIC}, fault, fault | {3: 0x100000}, fault | {1: 33}, PASS], code=1,
            args=["--probe=SERIAL1"])
        self.assertEqual(out, "PASS good\nFAIL wrong\nFAIL fault\nFAIL recursion\nFAIL stray\nSKIP simulated\n"
                              "PASS again\n2 passed, 4 failed, 1 skipped\n")
        # The message belongs to the second check, and the first one is quiet.
        self.assertIn("<stdin>:7:58: error: assertion failed\n", err)
        self.assertEqual(err.count("assertion failed"), 1)
        self.assertIn("hard fault at 0x30000010, fault status 0x8200\n", err)
        self.assertIn("stack overflow\n", err)
        self.assertIn("interrupt 33 has no handler\n", err)
        self.assertIn("simulated interrupts need a test on the host\n", err)
        command, *runs, last = log
        self.assertEqual(last, "reset")
        self.assertEqual(command[:6], ["gdbserver", "--update-mode", "none", "--core", "cm33_core0", "--gdb-port"])
        self.assertEqual(command[7:], ["--probe", "SERIAL1", "MCXN947:FRDM-MCXN947"])
        self.assertEqual(len(runs), 6)
        for run in runs:
            vectors, registers = run["vectors"], run["registers"]
            self.assertEqual(vectors[0], 0x30060000)
            self.assertEqual(registers[13], vectors[0])
            self.assertEqual(registers[15], vectors[1] - 1)
            self.assertEqual(registers[25], 1 << 24)
            # The mark of the previous test is gone.
            self.assertEqual(registers[4], 0)
            self.assertTrue(all(v & 1 and 0x30000000 < v < 0x30060000 for v in vectors[1:]))
            unused = {v for i, v in enumerate(vectors) if i > 1 and i not in (15, 20)}
            self.assertEqual(len(unused), 1)
            self.assertFalse(unused & {vectors[15], vectors[20]})
            self.assertEqual(run["system"], {"0xe000e010": 0, "0xe000ed0c": 0x05FA0002, "0xe000edfc": 1 << 24})

    def test_inputs(self):
        """C code is linked into every test and can call exported Alloy functions."""
        folder = self.log.parent / "parts"
        folder.mkdir()
        (folder / "factor.h").write_text("#define FACTOR 2\n")
        code = folder / "code.c"
        code.write_text("#include <factor.h>\nvoid task(unsigned);\n"
                        "void start(void) { task(FACTOR); }\nvoid SVC_Handler(void) {}\nvoid PendSV_Handler(void) {}\n")
        source = """
            #foreign "C" { start :: (); pass_test :: (); }
            main :: () {}
            #export task :: (n: u32) { if (n != 2) { #trap("wrong factor"); } #unsafe pass_test(); }
            #test a :: () { #unsafe start(); }
            #test b :: () { #unsafe start(); }
        """
        out, _, log = self.run_tests(source, [PASS, PASS], inputs=[code, folder])
        self.assertEqual(out, "PASS a\nPASS b\n2 passed, 0 failed\n")
        vectors = log[1]["vectors"]
        self.assertEqual(len({vectors[11], vectors[14], vectors[2]}), 3)
        self.assertEqual({vectors[i] for i in range(2, 172) if i not in (11, 14)}, {vectors[2]})
        # Without the directory the header is missing, and nothing runs.
        out, err, log = self.run_tests(source, [], code=1, inputs=[code])
        self.assertEqual((out, log), ("", []))
        self.assertIn("'factor.h' file not found", err)
        for extra in (folder / "factor.h", folder / "none.c"):
            _, err, _ = self.run_tests(source, [], code=2, inputs=[extra])
            self.assertIn("invalid input for the board", err)

    def test_transport(self):
        """Packets can be shortened, and images need several of them."""
        source = """
            #shared index: u32 = 0;
            TABLE: [2000]u8 : #run table();
            table :: () -> [2000]u8 {
                mut t: [2000]u8 = [0; 2000];
                for (i in 0..2000) { t[i] = narrow(u8, i % 251); }
                return t;
            }
            #test t :: () { atomic_add(index, 1); #assert(TABLE[atomic_load(index)] == 1); }
        """
        out, _, log = self.run_tests(source, [PASS], mode="shorten")
        self.assertEqual(out, "PASS t\n1 passed, 0 failed\n")
        self.assertGreater(log[1]["size"], 2000)

    def test_hang(self):
        out, err, _ = self.run_tests("#test t :: () { while (true) {} } #test u :: () {}", ["hang", PASS], code=1)
        self.assertEqual(out, "FAIL t\nPASS u\n1 passed, 1 failed\n")
        self.assertIn("no result after 10 seconds, stopped at 0x30000", err)

    def test_problems(self):
        source = "#test t :: () {} #test u :: () {}"
        for outcomes, mode, error in [([PASS], "absent", "cannot connect to the board\nLinkServer said:\nNo probes"),
                                      ([PASS], "broken", "memory at 0x30000000 does not keep its contents"),
                                      ([PASS, "lost"], "", "lost the connection to the board"),
                                      ]:
            with self.subTest(error=error):
                self.assertIn(error, self.run_tests(source, outcomes, code=2, mode=mode)[1])
        # A server that never answers does not stay behind.
        _, err, log = self.run_tests(source, [], code=2, mode="mute")
        self.assertIn("the board does not answer", err)
        if sys.platform == "win32":
            # A signal of 0 would be Ctrl+C there.
            running = subprocess.run(["tasklist", "/FI", f"PID eq {log[1]}"], capture_output=True, text=True).stdout
            self.assertNotIn(str(log[1]), running)
        else:
            with self.assertRaises(ProcessLookupError):
                os.kill(log[1], 0)
        # Nothing is started for a file without tests or with errors.
        out, _, log = self.run_tests("f :: () {}", [])
        self.assertEqual((out, log), ("0 passed, 0 failed\n", []))
        out, err, log = self.run_tests("#test t :: () { x; }", [], code=1)
        self.assertEqual((out, log), ("", []))
        # A missing C function only fails the test that needs it.
        out, err, _ = self.run_tests('#foreign "C" { missing :: (); } #test t :: () { #unsafe missing(); } '
                                     "#test u :: () {}", [PASS], code=1)
        self.assertEqual(out, "FAIL t\nPASS u\n1 passed, 1 failed\n")
        self.assertIn("undefined symbol: missing", err)

    def test_options(self):
        for args in (["--probe=A", "x"], [board, "-g", "x"], ["--board=other", "x"], ["-O2", "x"],
                     [board, "--flash", "x"], ["--target=thumbv8m.main-none-eabi", "x"]):
            with self.subTest(args=args):
                result = subprocess.run([compiler, "test", *args], text=True, capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 2, result)

    @unittest.skipUnless(hardware, "needs a connected board")
    def test_hardware(self):
        for level in ("-O0", "-O2", "-Oz"):
            result = subprocess.run([compiler, "test", board, level, repo / "tests/board.alloy"], text=True,
                                    capture_output=True, timeout=120)
            for line in result.stdout.splitlines()[:-1]:
                outcome, name = line.split()
                self.assertEqual(outcome, {"f": "FAIL", "s": "SKIP"}.get(name.split("_")[0], "PASS"), (name, result))
            self.assertIn("stack overflow\n", result.stderr)
            self.assertIn("interrupt 19 has no handler\n", result.stderr)
            self.assertIn("hard fault at 0x3000", result.stderr)
            self.assertIn("no result after 10 seconds", result.stderr)

    @unittest.skipUnless(hardware, "needs a connected board")
    def test_collections(self):
        for level in ("-O0", "-O2", "-Oz"):
            result = subprocess.run([compiler, "test", board, level, repo / "tests/collections.alloy"], text=True,
                                    capture_output=True, timeout=120)
            self.assertIn("5 passed, 0 failed", result.stdout, (level, result))

    @unittest.skipUnless(hardware, "needs a connected board")
    def test_basepri(self):
        """Urgent interrupts nest in critical sections, and the core wakes up in one."""
        for level in ("-O0", "-O2", "-Oz"):
            result = subprocess.run([compiler, "test", board, level, "--basepri=0x40", repo / "tests/basepri.alloy"],
                                    text=True, capture_output=True, timeout=120)
            self.assertEqual(result.stdout.splitlines()[-1], "3 passed, 1 failed", result)
            self.assertIn("FAIL f_handler_is_too_urgent\n", result.stdout)
            self.assertIn("its priority is more urgent than --basepri", result.stderr)

    @unittest.skipUnless(hardware, "needs a connected board")
    def test_float_abi(self):
        """Both float ABIs, also for a core without DSP such as the second one of the chip."""
        for options in (["-O0"], ["-O2"], ["-O0", "--float-abi=hard"], ["-O2", "--float-abi=hard"],
                        ["--cpu=cortex-m33+nodsp"], ["--cpu=cortex-m33+nodsp", "--float-abi=hard"]):
            result = subprocess.run([compiler, "test", board, *options, repo / "tests/float.alloy",
                                     repo / "tests/float.c"], text=True, capture_output=True, timeout=120)
            self.assertEqual(result.stdout.splitlines()[-1], "3 passed, 0 failed", (options, result))

    @unittest.skipUnless(hardware and (repo / "examples/freertos/kernel").exists(), "needs a board and FreeRTOS")
    def test_freertos(self):
        result = subprocess.run([repo / "examples/freertos/test.sh"], text=True, capture_output=True, timeout=60,
                                env=dict(os.environ, ALLOYC=str(compiler)))
        self.assertEqual(result.stdout.splitlines()[-1], "2 passed, 0 failed", result)


unittest.main()
