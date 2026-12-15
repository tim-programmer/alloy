"""Embedded primitives and board images."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
root = Path(__file__).resolve().parents[1]
m33 = "thumbv8m.main-none-eabi"
# Windows adds .exe only to a name without an extension, such as ld.lld has.
LLD = shutil.which("ld.lld") or "ld.lld"


class Embedded(unittest.TestCase):
    def compile(self, source, mode="check", target=m33, error=None):
        args = [compiler, mode]
        if target:
            args.append("--target=" + target)
        result = subprocess.run([*args, "-"], input=source, text=True,
                                capture_output=True, timeout=15)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def example(self, name):
        path = root / "examples" / name
        subprocess.run([compiler, "test", path], check=True, timeout=15)
        return path.read_text()

    @unittest.skipIf(sys.platform == "win32", "runs a shell script")
    def test_board(self):
        board = root / "examples/frdm-mcxn947"
        self.example("frdm-mcxn947/model.alloy")
        with tempfile.TemporaryDirectory() as tmp:
            output = subprocess.check_output([board / "blink.sh", compiler, tmp],
                                             text=True, timeout=20)
            symbols = {name: int(address, 16) for address, _, name in
                       (line.split() for line in output.splitlines())}
            elf = Path(tmp) / "blink.elf"
            self.assertEqual(subprocess.check_output(["llvm-nm", "-u", elf]), b"")
            image = (Path(tmp) / "blink.bin").read_bytes()
            vectors = [int.from_bytes(image[n:n+4], "little") for n in range(0, 172*4, 4)]
            self.assertEqual(symbols["__vectors"], 0x30000000)
            self.assertEqual(vectors[0], 0x30008000)
            self.assertEqual(vectors[1], symbols["Reset_Handler"] | 1)
            self.assertEqual(vectors[15], symbols["SysTick_Handler"] | 1)
            self.assertEqual(symbols["alloy.handler.15"], symbols["SysTick_Handler"])
            for slot in [*range(2, 15), *range(16, 172)]:
                self.assertEqual(vectors[slot], symbols["Default_Handler"] | 1)
            self.assertLessEqual(len(image), symbols["__bss_start"] - 0x30000000)
            self.assertLessEqual(symbols["__bss_start"], symbols["alloy.shared.milliseconds"])
            self.assertLess(symbols["alloy_status"], symbols["__bss_end"])
            self.assertLessEqual(symbols["__bss_end"], 0x30007000)
            self.assertIn(b"Alloy ready", image)

    def test_dma_receive(self):
        module = root / "examples/frdm-mcxn947/uart_rx.alloy"
        self.example("frdm-mcxn947/uart_rx.alloy")
        good = "f :: (b: UartBuffer) -> Result(UartBuffer, UartRxError) { t := uart_rx_start(b, 4); return uart_rx_stop(t); }"
        for source, error in [
            (good, None),
            ("f :: (b: UartBuffer) { t := uart_rx_start(b, 4); uart_rx_count(&b); }", "moved value"),
            ("f :: (b: UartBuffer) { t := uart_rx_start(b, 4); u := uart_rx_start(b, 4); }", "moved value"),
            ("f :: (t: UartTransfer) { a := uart_rx_stop(t); b := uart_rx_stop(t); }", "moved value"),
            ("f :: (t: UartTransfer) -> u32 { return uart_rx_count(&t); }", "expected &UartBuffer"),
            ("f :: (b: UartBuffer) -> u32 { p := &b; t := uart_rx_start(b, 4); return uart_rx_count(p); }", "active borrow"),
            ("f :: () { b := UartBuffer.{4, 0}; }", "opaque outside"),
            ("f :: () { t := UartTransfer.{4, 0}; }", "opaque outside"),
            ("f :: () { rx_arm(0x30000000, 4); }", "requires #unsafe"),
            ("f :: (b: UartBuffer) { t := rx_begin(b, 4, 0x30000000); }", "requires #unsafe"),
            ("f :: (t: UartTransfer) { b := rx_end(t); }", "requires #unsafe"),
            ("f :: () { rx_configure(); }", "requires #unsafe"),
        ]:
            with self.subTest(source=source):
                result = subprocess.run([compiler, "check", "--target=" + m33, "-"], text=True, timeout=15,
                                        input=f'#import "{module.as_posix()}";\n' + source, capture_output=True)
                self.assertEqual(result.returncode != 0, error is not None, result.stderr)
                self.assertIn(error or "", result.stderr)

    def test_interrupt_slots(self):
        board = root / "examples/frdm-mcxn947"
        flags = ["--target=" + m33]
        arm = ["clang", *flags, "-mcpu=cortex-m33", "-mfloat-abi=soft", "-c"]
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            def link(source, start, script, error=None):
                (tmp / "app.alloy").write_text("#export firmware :: (status: &mut u32) {}\n" + source)
                subprocess.run([compiler, "object", *flags, tmp / "app.alloy", tmp / "app.o"],
                               check=True, timeout=15)
                subprocess.run([*arm, board / start, "-o", tmp / "start.o"], check=True, timeout=15)
                result = subprocess.run([LLD, "-T", board / script, "--gc-sections",
                                         "--no-undefined", tmp / "start.o", tmp / "app.o",
                                         "-o", tmp / "app.elf"], capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode != 0, error is not None, result.stderr)
                if error:
                    self.assertIn(error, result.stderr)
                    return
                subprocess.run(["llvm-objcopy", "-O", "binary", tmp / "app.elf", tmp / "app.bin"], check=True)
                names = {n: int(v, 16) for v, _, n in map(str.split, subprocess.check_output(
                    ["llvm-nm", tmp / "app.elf"], text=True).splitlines())}
                image = (tmp / "app.bin").read_bytes()
                return names, [int.from_bytes(image[n:n+4], "little") for n in range(0, 172*4, 4)]
            slots = [15, 16, 17, 99, 100, 171]
            source = "#shared hits: u32 = 0;\n" + "\n".join(
                f"#interrupt({n}) irq_{n} :: () {{ atomic_add(hits, {n}); }}" for n in slots)
            for start, script in [("blink_start.S", "blink.ld"), ("flash_start.S", "flash.ld")]:
                with self.subTest(script=script):
                    names, vectors = link(source, start, script)
                    for n in range(15, 172):
                        want = f"irq_{n}" if n in slots else "Default_Handler"
                        self.assertEqual(vectors[n], names[want] | 1, n)
                    for n in (172, 180, 200, 255):
                        link(f"#interrupt({n}) high :: () {{}}", start, script, "beyond MCXN947 table")
            link("#interrupt(16) low :: () {}", "startup.S", "ram.ld", "does not support interrupts")

    def test_standard_library(self):
        self.example("standard.alloy")
        with tempfile.TemporaryDirectory() as tmp:
            for target in [m33, "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi", "riscv32-unknown-elf"]:
                obj = Path(tmp) / "standard.o"
                # Unoptimized, the private functions of the library stay in the object.
                subprocess.run([compiler, "object", "-O0", "--target=" + target,
                                root / "examples/standard.alloy", obj], check=True, timeout=15)
                # Only runtime helpers, such as division on the Cortex-M0+, are left to the linker.
                undefined = subprocess.check_output(["llvm-nm", "-u", obj], text=True).split()[1::2]
                self.assertTrue(all(name.startswith("__aeabi_") for name in undefined), undefined)
                self.assertEqual(bool(undefined), target == "thumbv6m-none-eabi")
        for t, error in [("int", "cannot keep negative values"), ("u64", "without narrowing"), ("bool", "requires integers")]:
            self.compile("f :: (v:" + t + ") { widen(u32,v); }", error=error)

    def test_interrupt(self):
        source = self.example("interrupts.alloy")
        ir = self.compile(source, "ir")
        self.assertIn('section ".alloy.vector.15"', ir)
        self.assertIn("atomicrmw add", ir)
        self.assertIn("atomicrmw xchg", ir)
        self.assertIn("seq_cst", ir)
        with tempfile.TemporaryDirectory() as tmp:
            for target in [m33, "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv6m-none-eabi"]:
                obj = Path(tmp) / "irq.o"
                subprocess.run([compiler, "object", "--target=" + target, "-", obj],
                               text=True, input=source, check=True, timeout=15)
                self.assertIn(b".alloy.vector.15", obj.read_bytes())
                self.assertEqual(subprocess.check_output(["llvm-nm", "-u", obj]), b"")
        self.compile(source, target="riscv32-unknown-elf", error="lacks atomic")
        for extra, error in [
            ("#interrupt(15) other :: () {}", "duplicate interrupt"),
            ("#interrupt(1) other :: () {}", "vector 15"),
            ("#interrupt(17) other :: (x:int) {}", "zero-argument"),
            ("#interrupt(16) other :: () -> int { return 0; }", "void handler"),
            ("f :: () { SysTick_Handler(); }", "cannot call"),
            ("f :: () { pending = 0; }", "atomic access"),
            ("f :: () { p := &pending; }", "atomic access"),
            ("f :: () { atomic_store(pending, true); }", "expected u32"),
            ("f :: () { x := 0; atomic_load(x); }", "shared word"),
            ("#shared bad: u16 = 1;", "u32 literal"),
            ("f :: () { x := #run atomic_load(pending); }", "unsafe #run")]:
            self.compile(source + extra, error=error)

    def test_registers(self):
        source = self.example("registers.alloy")
        ir = self.compile(source, "ir")
        self.assertIn("load volatile i32, ptr inttoptr (i32 1073745920", ir)
        self.assertIn("store volatile i16 7", ir)
        self.compile(source, "ir", None, "embedded target")
        for decl, error in [("(rw, 3) R:u32;", "aligned"),
                            ("(rw, 0x100000000) R:u8;", "32-bit"),
                            ("(bad, 4) R:u8;", "ro, wo"),
                            ("(ro, 4) R:f32;", "u8, u16")]:
            self.compile("#register" + decl, error=error)
        for body, error in [
            ("reg_load(STATUS);", "requires #unsafe"),
            ("#unsafe reg_load(COMMAND);", "write-only"),
            ("#unsafe reg_store(STATUS, 1);", "read-only"),
            ("#unsafe reg_store(COMMAND, 65536);", "out of range"),
            ("#unsafe reg_load();", "argument count"),
            ("#unsafe reg_load(1);", "register name"),
            ("r := &CONTROL;", "use reg_load"),
            ("#unsafe { r := #run reg_load(STATUS); }", "unsafe #run")]:
            self.compile(source + "f :: () {" + body + "}", error=error)


if __name__ == "__main__":
    unittest.main()
