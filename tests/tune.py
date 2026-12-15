"""Checks in optimized code for Cortex-M: what they cost, and that they still work.

Runs the machine code of small functions in an interpreter for the few
instructions that they use, and compares with exact arithmetic."""
import itertools
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

compiler = Path(sys.argv.pop(1)).resolve()
M0, M23, M3, M33 = "thumbv6m-none-eabi", "thumbv8m.base-none-eabi", "thumbv7m-none-eabi", "thumbv8m.main-none-eabi"
MASK = 0xFFFFFFFF
conditions = {
    "eq": lambda f: f["z"], "ne": lambda f: not f["z"], "hs": lambda f: f["c"], "lo": lambda f: not f["c"],
    "mi": lambda f: f["n"], "pl": lambda f: not f["n"], "vs": lambda f: f["v"], "vc": lambda f: not f["v"],
    "hi": lambda f: f["c"] and not f["z"], "ls": lambda f: not f["c"] or f["z"],
    "ge": lambda f: f["n"] == f["v"], "lt": lambda f: f["n"] != f["v"],
    "gt": lambda f: not f["z"] and f["n"] == f["v"], "le": lambda f: f["z"] or f["n"] != f["v"],
}
conditions["cs"], conditions["cc"] = conditions["hs"], conditions["lo"]
bases = ("mov movw movt mvn add adc sub sbc rsb cmp cmn tst teq and orr eor bic lsl lsr asr mul umull smull umlal smlal "
         "mla ldm stm ldr str ldrd strd push pop b bx cbz cbnz uxtb uxth sxtb sxth nop trap").split()
shape = re.compile("(" + "|".join(sorted(bases, key=len, reverse=True)) + ")(s?)(" + "|".join(conditions) + ")?")


def disassemble(obj):
    """The instructions of each function by address, and its constants."""
    text = subprocess.check_output(["llvm-objdump", "-d", "--no-show-raw-insn", obj], text=True)
    functions = {}
    for line in text.splitlines():
        if m := re.match(r"[0-9a-f]+ <(.*)>:", line):
            code = functions[m[1]] = {}
        elif m := re.match(r"\s*([0-9a-f]+):(?: [0-9a-f]{2})*\s+\.word\s+0x([0-9a-f]+)", line):
            code[int(m[1], 16)] = int(m[2], 16)
        elif m := re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)", line):
            code[int(m[1], 16)] = (m[2].removesuffix(".w").removesuffix(".n"), m[3].split("@")[0].strip(), m[3])
    return functions


class Trap(Exception):
    pass


def signed(x):
    return x - (1 << 32) if x >> 31 else x


def run(code, args, memory=None):
    """Calls a function and returns r0 and r1, and the checks' branches taken."""
    regs = {f"r{i}": 0xDEAD0000 + i for i in range(13)} | {"sp": 0x20001000, "lr": 0xFFFFFFFE}
    regs.update({f"r{i}": x & MASK for i, x in enumerate(args)})
    memory = dict(memory or {})
    saved = {r: regs[r] for r in ("r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "sp")}
    flags = dict.fromkeys("nzcv", False)
    order = sorted(code)
    after = dict(zip(order, order[1:]))
    pc, block = order[0], []

    def value(x):
        x = x.strip()
        if x.startswith("#"):
            return int(x[1:], 0) & MASK
        return regs[x]

    def add(x, y, carry, store):
        total = x + y + carry
        if store:
            flags.update(n=bool(total >> 31 & 1), z=not total & MASK, c=total > MASK,
                         v=not -(1 << 31) <= signed(x) + signed(y) + carry < 1 << 31)
        return total & MASK

    def shift(kind, x, by):
        by &= 0xFF
        if not by:
            return x, flags["c"]
        if kind == "lsl":
            return x << by & MASK, bool(x << by >> 32 & 1)
        wide = signed(x) if kind == "asr" else x
        return wide >> by & MASK, bool(wide >> by - 1 & 1)

    for _ in range(100000):
        op, text, full = code[pc]
        here, pc = pc, after.get(pc)
        if re.fullmatch("it[te]*", op):
            first = conditions[text]
            block = [first if c == "t" else (lambda f, first=first: not first(f)) for c in "t" + op[2:]]
            continue
        # A comparison in the block changes the condition of those after it.
        skip = bool(block) and not block.pop(0)(flags)
        m = shape.fullmatch(op)
        if not m:
            raise NotImplementedError(op + " " + text)
        name, s, condition = m[1], bool(m[2]), m[3]
        if skip:
            continue
        if name == "b":
            if not condition or conditions[condition](flags):
                pc = int(re.search(r"0x([0-9a-f]+) <", full)[1], 16)
            continue
        if name == "trap":
            raise Trap
        if name == "nop":
            continue
        listed = re.findall(r"r\d+|lr|pc", text) if name in ("push", "pop") else []
        if name == "push":
            for r in reversed(listed):
                regs["sp"] -= 4
                memory[regs["sp"]] = regs[r]
            continue
        if name == "pop":
            for r in listed:
                regs[r] = memory[regs["sp"]]
                regs["sp"] += 4
        if name == "bx" or "pc" in listed:
            if {r: regs[r] for r in saved} != saved or regs["lr" if name == "bx" else "pc"] != 0xFFFFFFFE:
                raise AssertionError("broken calling convention")
            return regs["r0"], regs["r1"]
        if listed:
            continue
        if name in ("ldm", "stm"):
            base, update, listed = re.fullmatch(r"(\w+)(!?), \{(.*)\}", text).groups()
            at = regs[base]
            listed = listed.split(", ")
            for i, r in enumerate(listed):
                if name == "ldm":
                    regs[r] = memory[at + 4 * i]
                else:
                    memory[at + 4 * i] = regs[r]
            if update:
                regs[base] = at + 4 * len(listed)
            continue
        if name in ("ldr", "str", "ldrd", "strd"):
            if name == "ldr" and "[pc" in text:
                regs[text.split(",")[0]] = code[int(re.search(r"@ 0x([0-9a-f]+)", full)[1], 16)]
                continue
            m = re.fullmatch(r"(\w+), (?:(\w+), )?\[(\w+)(?:, #(-?\w+))?\](!?)(?:, #(-?\w+))?", text)
            if not m:
                raise NotImplementedError(op + " " + text)
            at = regs[m[3]] + int(m[4] or "0", 0)
            for i, r in enumerate(filter(None, (m[1], m[2]))):
                if name.startswith("ldr"):
                    regs[r] = memory[at + 4 * i]
                else:
                    memory[at + 4 * i] = regs[r]
            if m[5] or m[6]:
                regs[m[3]] = at + int(m[6] or "0", 0)
            continue
        part = [p.strip() for p in text.split(",")]
        if name in ("cbz", "cbnz"):
            if (regs[part[0]] == 0) == (name == "cbz"):
                pc = int(re.search(r"0x([0-9a-f]+) <", full)[1], 16)
            continue
        carry = flags["c"]
        # A last operand such as "r1, lsl #2".
        if m := re.fullmatch(r"(lsl|lsr|asr) (#\w+)", part[-1]):
            last, carry = shift(m[1], regs[part[-2]], value(m[2]))
            part = part[:-2]
        else:
            last = value(part.pop())
        if name in ("cmp", "cmn", "tst", "teq"):
            if name[0] == "t":
                both = regs[part[0]] & last if name == "tst" else regs[part[0]] ^ last
                flags.update(n=bool(both >> 31), z=not both)
            else:
                add(regs[part[0]], last if name == "cmn" else last ^ MASK, name == "cmp", True)
            continue
        if name in ("umull", "smull", "umlal", "smlal"):
            x = regs[part[2]]
            total = signed(x) * signed(last) if name[0] == "s" else x * last
            if name.endswith("lal"):
                total += regs[part[1]] << 32 | regs[part[0]]
            regs[part[0]], regs[part[1]] = total & MASK, total >> 32 & MASK
            continue
        to = part[0]
        left = regs[part[-1]]
        if name in ("add", "adc"):
            regs[to] = add(left, last, name == "adc" and flags["c"], s)
        elif name in ("sub", "sbc"):
            regs[to] = add(left, last ^ MASK, name == "sub" or flags["c"], s)
        elif name == "rsb":
            regs[to] = add(left ^ MASK, last, True, s)
        else:
            if name in ("lsl", "lsr", "asr"):
                result, carry = shift(name, left, last)
            elif name == "movt":
                result = left & 0xFFFF | last << 16
            elif name == "mla":
                result = regs[part[1]] * regs[part[2]] + last
            elif name[1:] in ("xtb", "xth"):
                bits = 8 if name[3] == "b" else 16
                result = last & (1 << bits) - 1
                if name[0] == "s" and result >> bits - 1:
                    result -= 1 << bits
            else:
                result = {"mov": last, "movw": last, "mvn": ~last, "and": left & last, "orr": left | last,
                          "eor": left ^ last, "bic": left & ~last, "mul": left * last}[name]
            regs[to] = result & MASK
            if s:
                flags.update(n=bool(regs[to] >> 31), z=not regs[to], c=carry)
    raise AssertionError("endless loop")


# Parameter types, result type, body and what it computes exactly. A result
# that does not fit its type has to trap, and so does None.
def limit(x, low, high):
    return max(low, min(high, x))


def nested(a, b):
    x = a
    for _ in range(2):
        if x & 63 < 6:
            x += (8 if b > 2 else 0) + a
    return x


def steps(*values):
    """The last of several results, if each fits."""
    for value, bits, sign in values:
        if not (-(1 << bits - 1) <= value < 1 << bits - 1 if sign else 0 <= value < 1 << bits):
            return None
    return values[-1][0]


functions = {
    "nested": ("u32 u32", "u32", "mut x: u32 = a & 127; for (_ in 0..2) { if ((x & 63) < 6) { if (b > 2) { x += 8; } x += a & 127; } } return x;",
               lambda a, b: nested(a & 127, b)),
    "before": ("u32", "u32", "mut b := a; if (b == 0) { b = 3; } b -= 1; return b;", lambda a: (a or 3) - 1),
    "before_signed": ("i32", "i32", "mut b := a; if (b <= 0) { b = 3; } b -= 1; return b;", lambda a: (a if a > 0 else 3) - 1),
    "difference": ("u32 u32", "u32", "mut h := a; mut l := b; if (a < b) { h = b; l = a; } return h - l;", lambda a, b: abs(a - b)),
    "wrap": ("u32 u32", "u32", "mut x := a; if (x == 0) { x = b; } x -= 1; return x;", lambda a, b: (a or b) - 1),
    "clamped": ("i32", "i32", "mut x := a; if (x > 100) { x = 100; } if (x < -100) { x = -100; } return x * 3 + 7;",
                lambda a: limit(a, -100, 100) * 3 + 7),
    "use_both": ("u32 u32", "u32", "c := a - b; if (c > 9) { return c; } return a - b + 1;",
                 lambda a, b: None if a < b else a - b if a - b > 9 else a - b + 1),
    "three": ("i64 i64", "i64", "c := a + b; return c - 5;", lambda a, b: steps((a + b, 64, True), (a + b - 5, 64, True))),
    "chain": ("u64 u64", "u64", "return (a - b) + a;", lambda a, b: steps((a - b, 64, False), (2 * a - b, 64, False))),
    "products": ("i32 i32 i32 i32", "i64", "return widen(i64, a) * widen(i64, b) + widen(i64, c) * widen(i64, d);",
                 lambda a, b, c, d: a * b + c * d),
    "early": ("i64 i64", "i32", "return narrow(i32, a + b);", lambda a, b: steps((a + b, 64, True), (a + b, 32, True))),
    "either": ("i64 i64", "i64", "if (a > b) { return a - b; } return b - a;", lambda a, b: abs(a - b)),
    "picked": ("u64 u64", "u64", "mut x := a; if (b > 5) { x = a + b; } return x;", lambda a, b: a + b if b > 5 else a),
}
for kind, bits in (("i32", 32), ("u32", 32), ("i64", 64), ("u64", 64), ("i16", 16), ("u8", 8)):
    functions[f"add_{kind}"] = (f"{kind} {kind}", kind, "return a + b;", lambda a, b: a + b)
    functions[f"sub_{kind}"] = (f"{kind} {kind}", kind, "return a - b;", lambda a, b: a - b)
    for by in (1, 2, 100):
        functions[f"add{by}_{kind}"] = (kind, kind, f"return a + {by};", lambda a, by=by: a + by)
        functions[f"sub{by}_{kind}"] = (kind, kind, f"return a - {by};", lambda a, by=by: a - by)
        functions[f"from{by}_{kind}"] = (kind, kind, f"return {by} - a;", lambda a, by=by: by - a)
    if kind[0] == "i":
        functions[f"less_{kind}"] = (kind, kind, "return a + -3;", lambda a: a - 3)
        functions[f"more_{kind}"] = (kind, kind, "return a - -3;", lambda a: a + 3)


def edges(kind, few=False):
    bits = int(kind[1:])
    low, high = (-(1 << bits - 1), (1 << bits - 1) - 1) if kind[0] == "i" else (0, (1 << bits) - 1)
    values = {low, low + 1, 0, 1, high - 1, high} | (set() if few else {low + 2, low + 3, 2, 3, 5, 6, 99, 100, 101, high - 100, high - 99, high - 2})
    if kind[0] == "i":
        values |= {-1} | (set() if few else {-2, -3, -100, -101})
    if bits == 64:
        values |= {1 << 32, (1 << 32) - 1, 1 << 31} | (set() if few else {1 << 63 - (kind[0] == "i"), (1 << 33) + 7})
    return sorted(v for v in values if low <= v <= high)


def fits(value, kind):
    bits = int(kind[1:])
    return value is not None and (-(1 << bits - 1) <= value < 1 << bits - 1 if kind[0] == "i" else 0 <= value < 1 << bits)


class Tune(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="alloy tune ")
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def build(self, source, target, *args):
        path = self.root / "main.alloy"
        path.write_text(source)
        obj = self.root / "main.o"
        result = subprocess.run([compiler, "object", "--target=" + target, *args, path, obj], text=True,
                                capture_output=True, timeout=60)
        self.assertEqual((result.returncode, result.stderr), (0, ""), source)
        return disassemble(obj)

    def test_values(self):
        source = ""
        for name, (params, result, body, _) in functions.items():
            listed = ", ".join(f"{n}: {t}" for n, t in zip("abcd", params.split()))
            source += f"#export {name} :: ({listed}) -> {result} {{ {body} }}\n"
        ran = 0
        for target, level in itertools.product((M0, M23, M3, M33), ("-O2", "-Os")):
            found = self.build(source, target, level)
            for name, (params, result, _, exact) in functions.items():
                kinds = params.split()
                # The multiplication of a Cortex-M0+ is a function of the runtime.
                if any(isinstance(i, tuple) and i[0] == "bl" for i in found[name].values()):
                    self.assertEqual(name, "products")
                    continue
                for values in itertools.product(*(edges(k, len(kinds) > 2) for k in kinds)):
                    words = []
                    for value, kind in zip(values, kinds):
                        # A 64-bit argument starts at an even register.
                        words += [value, value >> 32] if kind.endswith("64") else [value]
                    try:
                        low, high = run(found[name], words)
                        actual = low | high << 32 if result.endswith("64") else low
                    except Trap:
                        actual = None
                    wanted = exact(*values)
                    wanted = wanted & (1 << (64 if result.endswith("64") else 32)) - 1 if fits(wanted, result) else None
                    self.assertEqual(actual, wanted, (target, level, name, values))
                    ran += 1
        self.assertGreater(ran, 50000)

    def count(self, code, pattern="."):
        return sum(isinstance(i, tuple) and bool(re.match(pattern, i[0])) for i in code.values())

    def test_cost(self):
        source = """
#export before :: (a: u32) -> u32 { mut b := a; if (b == 0) { b = 3; } b -= 1; return b; }
#export signed :: (a: i32) -> i32 { mut b := a; if (b <= 0) { b = 3; } b -= 1; return b; }
#export add :: (a: i64, b: i64) -> i64 { return a + b; }
#export take :: (a: u64, b: u64) -> u64 { return a - b; }
#export less :: (a: u32, b: u32) -> u32 { return a - b; }
#export products :: (a: i32, b: i32, c: i32, d: i32) -> i64 { return widen(i64, a) * widen(i64, b) + widen(i64, c) * widen(i64, d); }
"""
        for target in (M0, M23, M3, M33):
            found = self.build(source, target)
            with self.subTest(target=target):
                # The condition rules out that the subtraction overflows.
                self.assertEqual(self.count(found["before"], "trap"), 0)
                self.assertEqual(self.count(found["signed"], "trap"), 0)
                # Two instructions, a branch on the flag, the return and the trap.
                self.assertEqual(self.count(found["add"]), 5, found["add"])
                self.assertEqual(self.count(found["take"]), 5, found["take"])
                self.assertEqual(self.count(found["less"]), 4, found["less"])
                if target in (M3, M33):
                    self.assertLessEqual(self.count(found["products"]), 9, found["products"])

    def many(self, count, inner="", loop=False):
        body = "".join(f"s += x[{i}] ^ 5; " for i in range(count))
        if loop:
            body = "for (_ in 0..n) { " + body + "} "
        return f"#export many :: (x: &[{count}]i32, n: u32) -> i32 {{ mut s: i32 = 0; {body}return s; }}\n"

    def test_far_traps(self):
        for target, loop in itertools.product((M0, M23), (False, True)):
            code = self.build(self.many(120, loop=loop), target)["many"]
            traps = {at for at, i in code.items() if isinstance(i, tuple) and i[0] == "trap"}
            ahead = dict(zip(sorted(code), sorted(code)[1:]))
            # A branch behind a trap never runs.
            idle = {ahead.get(at) for at in traps}
            far = [at for at, i in code.items() if isinstance(i, tuple) and i[0] == "b" and at not in idle
                   and int(re.search(r"0x([0-9a-f]+) <", i[2])[1], 16) in traps]
            with self.subTest(target=target, loop=loop):
                self.assertGreater(len(traps), 2)
                self.assertLess(len(traps), 12)
                # With a single trap it is most of the 120.
                self.assertLess(len(far), 20)
            # It adds up, and each of the checks works.
            values = [(i * 7919) % 1000 - 500 for i in range(120)]
            def call(values, n=2 if loop else 1):
                memory = {0x1000 + 4 * i: v & MASK for i, v in enumerate(values)}
                return signed(run(code, [0x1000, n], memory)[0])
            self.assertEqual(call(values), sum(v ^ 5 for v in values) * (2 if loop else 1))
            for i in range(0, 120):
                # Reaches the largest value at this element and then exceeds it.
                for edge in ((1 << 31) - 1, -(1 << 31)):
                    given = [5] * 120
                    given[i] = edge ^ 5
                    self.assertEqual(call(given, 1), edge)
                    if i + 1 < 120:
                        given[i + 1] = (1 if edge > 0 else -1) ^ 5
                        with self.assertRaises(Trap):
                            call(given, 1)
        # Short functions and other cores have a single trap.
        for target, count in ((M0, 8), (M33, 120)):
            self.assertEqual(self.count(self.build(self.many(count), target)["many"], "trap"), 1)

    def test_order(self):
        """What comes before a check happens before its trap."""
        source = """
#export before :: (p: &mut u32, a: i64, b: i64) -> i32 {
    c := a + b;
    #unsafe volatile_store(&mut *p, 7);
    return narrow(i32, c >> 32);
}
#export after :: (p: &mut u32, a: i64, b: i64) -> i64 {
    #unsafe volatile_store(&mut *p, 7);
    c := a + b;
    #unsafe volatile_store(&mut *p, 8);
    return c;
}
"""
        for target in (M0, M33):
            found = self.build(source, target)
            for name in ("before", "after"):
                code = [i for at, i in sorted(found[name].items()) if isinstance(i, tuple)]
                adds = next(i for i, c in enumerate(code) if c[0].startswith("adc"))
                stores = [i for i, c in enumerate(code) if c[0] == "str" and "[sp" not in c[1]]
                self.assertEqual([s > adds for s in stores], [True] if name == "before" else [False, True], (target, code))

    def test_levels(self):
        source = self.many(60) + "#export add :: (a: i64, b: i64) -> i64 { return a + b; }\n"
        for target in (M0, M3, M33):
            # Without optimization the code stays as it was written.
            self.assertGreater(self.count(self.build(source, target, "-O0")["add"]), 10)
            self.assertGreater(self.count(self.build(source, target, "-g")["add"]), 10)
            for args in (["-O1"], ["-O3"], ["-Oz"], ["-g", "-O2"]):
                with self.subTest(target=target, args=args):
                    self.assertLessEqual(self.count(self.build(source, target, *args)["add"]), 6)


unittest.main()
