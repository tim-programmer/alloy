"""CMSIS-SVD register generation against independently specified values."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = Path(sys.argv.pop(1)).resolve()
repo = Path(__file__).resolve().parents[1]
m33 = "thumbv8m.main-none-eabi"
library = f'#import "{repo.as_posix()}/std/svd.alloy";\n'


def declarations(tree):
    """Registers and constants of an expanded module, in source order."""
    out = {}
    for name, access, address, width in re.findall(
            r"\(register (\w+) \(access (\w+)\) \(literal (\w+)\) \(type u(\d+)\)\)", tree):
        out[name] = (access, int(address, 16), int(width))
    for name, width, value in re.findall(r"\(constant (\w+) \(type u(\d+)\) \(literal (\d+)\)\)", tree):
        assert int(value) < 1 << int(width), name
        out[name] = int(value)
    return out


class Svd(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def invoke(self, calls, svd=None, mode="check", error=None, target=None, code=""):
        """Run svd_registers for each argument string over a description."""
        entry = self.root / "main.alloy"
        (self.root / "device.svd").write_text(svd or (repo / "tests/svd/subset.svd").read_text())
        inserts = "".join(f"#insert svd_registers(device, {c});\n" for c in calls)
        entry.write_text(library + '#run { device := read_xml("device.svd");\n' + inserts + "}\n" + code)
        args = [compiler, mode, *(["--target=" + target] if target else []), entry]
        result = subprocess.run(args, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, int(error is not None), result)
        if error:
            self.assertIn(error, result.stderr)
        return result.stderr if error else result.stdout

    def device(self, registers, peripheral="", extra="", properties="<size>32</size><access>read-write</access>"):
        return (f"<device><addressUnitBits>8</addressUnitBits>\n{properties}<peripherals>\n<peripheral><name>P</name>"
                f"<baseAddress>0x40000000</baseAddress>{peripheral}<registers>\n{registers}\n</registers></peripheral>"
                f"\n{extra}</peripherals></device>")

    def register(self, body="", name="R", offset="0"):
        return f"<register><name>{name}</name><addressOffset>{offset}</addressOffset>{body}</register>\n"

    def field(self, name, low, width, body=""):
        return (f"<field><name>{name}</name><bitOffset>{low}</bitOffset>"
                f"<bitWidth>{width}</bitWidth>{body}</field>\n")

    def test_subset(self):
        expected = {}
        for line in (repo / "tests/svd/subset.expected").read_text().splitlines():
            if not line.startswith("#"):
                name, *rest = line.split()
                expected[name] = int(rest[0], 0) if len(rest) == 1 else (rest[0], int(rest[1], 0), int(rest[2]))
        calls = ['"BASE", [], 0',
                 '"Early", ["flags", "SHARED:write-only"], 0x10000000',
                 '"OTHER", ["REMOTE", "MIXED:read-only", "DEEP"], 0']
        for target in [None, m33]:
            actual = declarations(self.invoke(calls, mode="expand", target=target))
            self.assertEqual(actual, expected)
            self.invoke(calls, target=target)

    def test_access(self):
        # The register declarations carry the access, so misuse does not compile.
        calls = ['"BASE", ["WIDE", "FLAGS", "SETTER", "Inherit"], 0']
        for body, error in [
            ("reg_store(BASE_FLAGS_CLEAR, BASE_FLAGS_IRQ1_MASK);", None),
            ("reg_store(BASE_INHERIT, reg_load(BASE_INHERIT) | BASE_INHERIT_LOW_MASK);", None),
            ("reg_store(BASE_FLAGS, 1);", "read-only register"),
            ("reg_store(BASE_FLAGS_CLEAR, reg_load(BASE_FLAGS_CLEAR) | 1);", "write-only register"),
            ("x := reg_load(BASE_SETTER_SET);", "write-only register"),
            ("x := reg_load(BASE_WIDE);", "write-only register"),
            ("reg_store(BASE_INHERIT, BASE_WIDE_ALL_MASK);", "expected u16")]:
            with self.subTest(body=body):
                self.invoke(calls, code="f :: () { #unsafe { " + body + " } }", error=error, target=m33)

    def test_code(self):
        code = """
acknowledge :: () { #unsafe reg_store(EARLY_FLAGS_CLEAR, EARLY_FLAGS_IRQ2_MASK); }
read :: () -> u16 { return #unsafe reg_load(EARLY_INHERIT) & EARLY_INHERIT_MID_MASK; }
#test storage :: () {
    #unsafe {
        reg_store(EARLY_INHERIT, 0xFFFF);
        #assert(read() == 0xFF0);
        acknowledge();
        #assert(reg_load(EARLY_FLAGS) == 0x10);
    }
}
"""
        calls = ['"Early", ["FLAGS", "Inherit"], 0']
        self.assertIn("PASS storage", self.invoke(calls, mode="test", code=code))
        ir = self.invoke(calls, mode="ir", target=m33, code=code)
        self.assertEqual(ir.count("volatile"), 2)
        self.assertIn(f"store volatile i8 16, ptr inttoptr (i32 {0x50000008} to ptr)", ir)
        self.assertIn(f"load volatile i16, ptr inttoptr (i32 {0x50000000} to ptr)", ir)
        obj = self.root / "main.o"
        subprocess.run([compiler, "object", "--target=" + m33, self.root / "main.alloy", obj],
                       check=True, timeout=15)
        self.assertEqual(subprocess.check_output(["llvm-nm", "-u", obj]), b"")
        data = obj.read_bytes()
        for word in [b"svd", b"derivedFrom", b"Fictional", b"IRQ2"]:
            self.assertNotIn(word, data)

    def test_selection(self):
        for call, error in [
            ('"P", [], 0', "unknown peripheral P"),
            ('"BASE", ["NONE"], 0', "unknown register NONE"),
            ('"BASE", ["FLAGS:rw"], 0', "unknown register view"),
            ('"BASE", ["FLAGS:"], 0', "invalid register selection"),
            ('"BASE", ["FLAGS:write-only"], 0', "write-only view needs ordinary writes"),
            ('"BASE", ["WIDE:read-only"], 0', "cannot read write-only"),
            ('"OTHER", ["DEEP:write-only"], 0', "cannot write read-only"),
            ('"OTHER", [], 0x1000', "exceeds 32 bits"),
            ('"OTHER", ["MIXED"], 0', "write-only fields in a readable register")]:
            with self.subTest(call=call):
                self.invoke([call], error=error)

    def test_special_writes(self):
        def special(effect, body=""):
            return self.field("F", 0, 1, f"<modifiedWriteValues>{effect}</modifiedWriteValues>" + body)
        plain = self.field("G", 1, 1)
        for fields, reason in [
            (special("oneToClear") + plain, "ordinary and clear writes together"),
            (special("oneToClear") + special("oneToSet").replace("F", "H").replace(">0<", ">2<"),
             "different write effects"),
            (special("zeroToClear"), "zeroToClear writes"),
            (special("clear"), "clear writes"),
            (special("bogus"), "bogus writes"),
            (special("zeroToSet") + self.field("G", 1, 1, "<access>write-only</access>"), "unsupported"),
            (self.field("F", 0, 1, "<access>read-writeOnce</access>"), "write-once access"),
            ("", None)]:
            svd = self.device(self.register(f"<fields>{fields}</fields>" if fields else ""))
            with self.subTest(fields=fields):
                if reason is None:
                    self.invoke(['"P", [], 0'], svd)
                    continue
                error = self.invoke(['"P", [], 0'], svd, error=reason)
                self.assertIn("P_R", error)
                for view, want in [("read-only", None), ("write-only", "ordinary writes")]:
                    self.invoke([f'"P", ["R:{view}"], 0'], svd, error=want)
        for where in ["<readAction>clear</readAction>",
                      f"<fields>{self.field('F', 0, 1, '<readAction>clear</readAction>')}</fields>"]:
            self.invoke(['"P", ["R:read-only"], 0'], self.device(self.register(where)), error="readAction")
        once = self.device(self.register("<access>read-writeOnce</access>"))
        self.invoke(['"P", [], 0'], once, error="write-once access")
        self.invoke(['"P", ["R:read-only"], 0'], once)
        # A register whose fields are all read-only has nothing to write.
        svd = self.device(self.register(f"<fields>{self.field('F', 0, 1, '<access>read-only</access>')}</fields>"))
        self.assertEqual(declarations(self.invoke(['"P", [], 0'], svd, "expand"))["P_R"][0], "ro")

    def test_malformed(self):
        def fields(*parts):
            return self.register("<fields>" + "".join(parts) + "</fields>")
        array = "<dim>2</dim><dimIncrement>4</dimIncrement>"
        for registers, error in [
            (fields(self.field("A", 0, 4), self.field("B", 3, 2)), "overlapping fields B and A"),
            (fields(self.field("A", 31, 2)), "outside its register A"),
            (self.register("<access>read-only</access><fields>" + self.field(
                "A", 0, 1, "<access>read-write</access>") + "</fields>"), "exceeds its register for A"),
            (fields(self.field("A", 0, 0)), "outside its register A"),
            (fields(self.field("A", 99999, 1)), "outside its register A"),
            (fields("<field><name>A</name></field>"), "one bit position for field A"),
            (fields("<field><name>A</name><lsb>4</lsb><msb>3</msb></field>"), "reversed bit range"),
            (fields("<field><name>A</name><bitRange>[3]</bitRange></field>"), "invalid bitRange"),
            (fields("<field><name>A</name><lsb>4</lsb></field>"), "missing msb for A"),
            (fields(self.field("a-b", 0, 1)), "invalid generated identifier 'P_R_A-B_MASK'"),
            (self.register("<size>64</size>"), "unsupported register width"),
            (self.register("<size>12</size>"), "unsupported register width"),
            (self.register(offset="2"), "misaligned register P_R"),
            (self.register(offset="0xFFFFFFFF"), "exceeds 32 bits"),
            (self.register(offset="0xC0000000"), "exceeds 32 bits"),
            (self.register(offset="0xFFFFFFFFFFFFFFFF"), "generator integer overflow"),
            (self.register(offset="0x1FFFFFFFFFFFFFFFF"), "out-of-range generator integer"),
            (self.register(offset="4k"), "generator integer"),
            (self.register(offset="#12"), "unsupported number #12"),
            (self.register("<resetValue>0x100000000</resetValue>"), "reset value too wide"),
            (self.register("<access>execute</access>"), "unsupported access execute"),
            (self.register(array), "array name needs %s R"),
            (self.register(name="R%s"), "array name without dim"),
            (self.register(array + "<dimIndex>A</dimIndex>", "R%s"), "dimIndex does not match"),
            (self.register(array + "<dimIndex>5-8</dimIndex>", "R%s"), "dimIndex does not match"),
            (self.register(array + "<dimIndex>8-5</dimIndex>", "R%s"), "dimIndex does not match"),
            (self.register(array.replace("4", "2"), "R%s"), "overlapping array elements"),
            (self.register(array.replace("<dim>2", "<dim>0"), "R%s"), "unsupported dim"),
            ("<register><name>R</name></register>", "missing addressOffset for R"),
            ("<register><addressOffset>0</addressOffset></register>", "exactly one XML child named name"),
            ("<cluster><name>C</name><addressOffset>0</addressOffset></cluster>", "empty cluster C"),
            (self.register().replace("<register>", '<register derivedFrom="Q">'), "unknown register Q"),
            (self.register().replace("<register>", '<register derivedFrom="Q.R">'), "unknown peripheral Q"),
            (self.register().replace("<register>", '<register derivedFrom="R">'), "derivedFrom cycle"),
            (self.register(name="A").replace("<register>", '<register derivedFrom="B">') +
             self.register(name="B").replace("<register>", '<register derivedFrom="A">'), "derivedFrom cycle"),
            (self.register(array, "A%s") + self.register(name="B", offset="32").replace(
                "<register>", '<register derivedFrom="A%s">'), "derivation from an array"),
            (fields(self.field("F", 0, 1)) + fields(self.field("G", 0, 1)).replace(
                "<register><name>R", '<register derivedFrom="R"><name>S'), "override of inherited fields")]:
            with self.subTest(registers=registers):
                self.invoke(['"P", [], 0'], self.device(registers), error=error)
        self.invoke(['"P", [], 0'], self.device(self.register(), properties=""), error="missing size for R")
        self.invoke(['"P", [], 0'], self.device(self.register(), properties="<size>32</size>"),
                    error="missing access for register P_R")
        self.invoke(['"P", [], 0'], self.device(self.register(), "<dim>2</dim>"), error="peripheral array")
        self.invoke(['"P", [], 0'], self.device(self.register()).replace("Bits>8", "Bits>16"),
                    error="byte addressing")
        loop = '<peripheral derivedFrom="B"><name>A</name><baseAddress>0</baseAddress></peripheral>'
        loop += loop.replace('"B"', '"A"').replace(">A<", ">B<")
        self.invoke(['"A", [], 0'], self.device("", extra=loop), error="derivedFrom cycle")
        both = ('<peripheral derivedFrom="P"><name>Q</name><baseAddress>0</baseAddress><registers>'
                + self.register() + "</registers></peripheral>")
        self.invoke(['"Q", [], 0'], self.device(self.register(), extra=both), error="override of inherited registers")

    def test_locations(self):
        # Names that differ only in case collide after normalization.
        svd = self.device(self.register(name="Ctrl") + self.register(name="CTRL", offset="4"))
        error = self.invoke(['"P", [], 0'], svd, error="duplicate declaration of 'P_CTRL'")
        self.assertIn("previous declaration is here", error)
        lines = svd.splitlines()
        for text in ["Ctrl", "CTRL"]:
            line = next(i for i, l in enumerate(lines, 1) if f">{text}<" in l)
            column = lines[line - 1].index(text) + 1
            self.assertIn(f"{self.root / 'device.svd'}:{line}:{column}: note: generated from this input", error)
        self.assertIn(f"{self.root / 'main.alloy'}:3:9: note: called from here", error)
        error = self.invoke(['"BASE", ["FLAGS", "FLAGS"], 0'], error="duplicate declaration")
        self.assertIn("previous declaration is here", error)
        # Both fields are shown for an overlap.
        svd = self.device(self.register("<fields>" + self.field("LOW", 0, 4) + self.field("HIGH", 3, 2) + "</fields>"))
        error = self.invoke(['"P", [], 0'], svd, error="overlapping fields HIGH and LOW")
        self.assertEqual(error.count("note: input is here"), 2)

    def test_board_description(self):
        # board.alloy was checked against NXP's headers, independently of the SVD.
        board = repo / "examples/frdm-mcxn947"
        known = {name: (access, int(address, 16), 32) for access, address, name in re.findall(
            r"^#register\((\w+), (0x\w+)\) (\w+): u32;", (board / "board.alloy").read_text(), re.M)}
        calls = {
            "SYSCON0": {"AHBCLKCTRLSET0": "CLOCK_SET0", "AHBCLKCTRLSET1": "CLOCK_SET1",
                        "AHBCLKCTRLSET2": "CLOCK_SET2", "PRESETCTRLCLR0": "RESET_CLEAR0",
                        "PRESETCTRLCLR1": "RESET_CLEAR1", "AHBCLKDIV": "AHB_DIV",
                        "FCCLKSEL4": "FC4_CLOCK", "FLEXCOMMCLKDIV4": "FC4_DIV"},
            "SCG0": {"RCCR": "CLOCK_SELECT", "CSR": "CLOCK_STATUS"},
            "PORT0": {"PCR10": "PORT0_10"},
            "PORT1": {"PCR8": "PORT1_8", "PCR9": "PORT1_9"},
            # NXP describes the set and toggle registers as readable.
            "GPIO0": {"PSOR:write-only": "GPIO_SET", "PTOR:write-only": "GPIO_TOGGLE",
                      "PDDR": "GPIO_DIRECTION"},
            "LP_FLEXCOMM4": {"PSELID": "FC4_MODE"},
            "LPUART4": {"BAUD": "UART_BAUD", "STAT:read-only": "UART_STATUS", "CTRL": "UART_CONTROL",
                        "DATA:write-only": "UART_DATA"}}
        source = (board / "mcxn947.svd").read_text()
        found = declarations(self.invoke(
            [f'"{p}", [{", ".join(f"{chr(34)}{r}{chr(34)}" for r in regs)}], 0x10000000'
             for p, regs in calls.items()], source, "expand", target=m33))
        for peripheral, registers in calls.items():
            for register, name in registers.items():
                with self.subTest(register=register):
                    self.assertEqual(found[f"{peripheral}_{register.split(':')[0]}"], known[name])
        self.invoke(['"LPUART4", ["STAT"], 0'], source, error="ordinary and clear writes together in LPUART4_STAT")

    def test_large_description(self):
        # Vendor files are far larger than other generator input.
        noise = "".join(f"<peripheral><name>N{i}</name><baseAddress>{i}</baseAddress><registers>"
                        f"{self.register(f'<!--{chr(46) * 4000}-->' * 10)}</registers></peripheral>\n"
                        for i in range(300))
        fields = "<fields>" + "".join(self.field(f"F{i}", i, 1) for i in range(32)) + "</fields>"
        registers = "".join(self.register(fields, f"R{i}", str(4 * i)) for i in range(100))
        svd = self.device(registers, extra=noise)
        self.assertGreater(len(svd), 10 << 20)
        found = declarations(self.invoke(['"P", [], 0'], svd, "expand"))
        self.assertEqual(len(found), 100 * 65)
        self.assertEqual(found["P_R99_F31_MASK"], 1 << 31)
        self.assertEqual(found["P_R99"], ("rw", 0x4000018C, 32))


if __name__ == "__main__":
    unittest.main()
