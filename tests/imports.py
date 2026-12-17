from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

compiler = sys.argv.pop(1)
windows = sys.platform == "win32"


def trapped(code):
    """Whether a program stopped at a trap: by a signal, or on Windows by an exception."""
    return code < 0 or code >= 0xC0000000
example = Path(__file__).resolve().parents[1] / "examples/interop"
shared = Path(__file__).resolve().parents[1] / "examples/shared-state"
targets = ("thumbv6m-none-eabi", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi",
           "thumbv8m.main-none-eabi", "riscv32-unknown-elf")
# Structs of the kinds that C headers share, beside those of the example.
LAYOUTS = """
#include <stdbool.h>
#include <stdint.h>
struct node;
typedef void (*handler_t)(struct node *, uint32_t);
struct node {
    bool ready;
    uint64_t stamp;
    int8_t level;
    double gain;
    struct node *next;
    const uint16_t *table;
    handler_t handler;
    float scale;
};
typedef struct grid {
    uint8_t cells[3][5];
    struct node nodes[2];
    int16_t tail;
} grid_t;
union bytes { uint8_t raw[5]; char letter; };
union halves { uint16_t part[3]; uint8_t raw[5]; };
typedef union { double gain; void *next; uint8_t raw[13]; } mixed_t;
typedef union { unsigned flag : 3; uint32_t word; } word_t;
union tight { uint8_t a; uint32_t b; } __attribute__((packed));
typedef struct {
    uint8_t tag;
    mixed_t mixed;
    union { uint16_t x; uint8_t y[3]; } part;
    union bytes bytes;
    word_t words[2];
    union tight tight;
    uint8_t end;
} holder_t;
// Attributes that leave the layout as it is.
typedef struct { uint32_t a[3]; } __attribute__((packed, aligned(4))) snug_t;
typedef struct { uint8_t a; uint8_t b[2]; } __attribute__((packed)) small_t;
typedef uint32_t word32_t __attribute__((aligned(4)));
struct spaced { uint8_t a; word32_t b; uint32_t c __attribute__((aligned(8))); uint64_t d; snug_t snug[2]; small_t small; };
"""


class Imports(unittest.TestCase):
    def invoke(self, *args, status=0):
        result = subprocess.run([compiler, *args], text=True, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, status, result)
        return result.stdout if not status else result.stderr

    def test_c(self):
        main = example / "main.alloy"
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "test"
            self.invoke("build", main, out, example / "sensor.c")
            subprocess.run([out], timeout=5, check=True)
            for target in ("thumbv6m-none-eabi", "thumbv7em-none-eabi", "thumbv7m-none-eabi", "thumbv8m.base-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                self.invoke("object", "--target=" + target, main, out)
                self.assertIn(b"calibrate", out.read_bytes())
            self.assertIn("i16 signext", self.invoke("ir", main))
            self.assertIn("PASS computed", self.invoke("test", main))

    def test_shared_state(self):
        """C code owns structs from a header, and calls Alloy definitions that take them."""
        headers = ["-I", str(shared / "include"), "-D", "HISTORY_LENGTH=8"]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            obj, program, deps = root / "filters.o", root / "meter", root / "filters.d"
            self.invoke("object", *headers, f"--depfile={deps}", shared / "filters.alloy", obj)
            dependencies = deps.read_text()
            self.assertIn("filters.h", dependencies)
            self.assertIn("sample.h", dependencies)
            subprocess.run(["clang", "-I", shared / "include", "-DHISTORY_LENGTH=8", shared / "meter.c", obj,
                            "-o", program], check=True, timeout=30)
            self.assertEqual(subprocess.run([program], capture_output=True, text=True, timeout=5).stdout, "ok\n")
            # build compiles C drivers with the same options.
            (root / "main.alloy").write_text('#c_import "filters.h";\n'
                                             'main :: () -> i32 { mut h: history_t = history_t.{0, [0; 8]};\n'
                                             '#unsafe history_push(&mut h, 3); return h.values[0]; }\n')
            (root / "filters.h").write_text((shared / "filters.h").read_text())
            (root / "push.c").write_text('#include "filters.h"\n'
                                         "void history_push(history_t *h, int32_t v) { h->values[HISTORY_LENGTH - 8] = v; }\n")
            self.invoke("build", *headers, root / "main.alloy", program, root / "push.c")
            self.assertEqual(subprocess.run([program], timeout=5).returncode, 3)
            for target in targets:
                self.invoke("object", "--target=" + target, *headers, shared / "filters.alloy", obj)
                self.assertIn(b"channel_update", obj.read_bytes())
            self.assertIn("'sample.h' file not found", self.invoke("check", shared / "filters.alloy", status=1))
            self.assertIn("HISTORY_LENGTH is not defined",
                          self.invoke("check", "-I", shared / "include", shared / "filters.alloy", status=1))
            result = subprocess.run([compiler, "check", "-I"], capture_output=True, text=True, timeout=15)
            self.assertIn("expected -I DIRECTORY", result.stderr)

    def test_struct_layouts(self):
        """Every imported struct has the size, alignment and offsets that C gives it, on every target."""
        structs = {
            "halfband_state_t": ["eighth_shifts", "shift_phase", "t", "re_im"],
            "history_t": ["count", "values"],
            "tally_t": ["flag", "total"],
            "channel_t": ["last", "tally", "history"],
            "sample_t": ["re", "im"],
            "node": ["ready", "stamp", "level", "gain", "next", "table", "handler", "scale"],
            "grid_t": ["cells", "nodes", "tail"],
            "bytes": [], "halves": [], "mixed_t": [], "word_t": [], "tight": [],
            "holder_t": ["tag", "mixed", "part", "bytes", "words", "tight", "end"],
            "snug_t": ["a"], "small_t": ["a", "b"], "spaced": ["a", "b", "c", "d", "snug", "small"],
        }
        queries = []
        for name, fields in structs.items():
            queries += [f"size_of({name})", f"align_of({name})"]
            queries += [f"offset_of({name}, {field})" for field in fields]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "filters.h").write_text((shared / "filters.h").read_text())
            (root / "layouts.h").write_text('#include "filters.h"\n' + LAYOUTS)
            c = "#include <stddef.h>\n#include \"layouts.h\"\n#define size_of sizeof\n#define align_of _Alignof\n"
            c += "#define offset_of offsetof\ntypedef struct node node;\n"
            c += "typedef union bytes bytes;\ntypedef union halves halves;\ntypedef union tight tight;\ntypedef struct spaced spaced;\n"
            c += "unsigned long long layout[] = {" + ", ".join(queries) + "};\n"
            (root / "layout.c").write_text(c)
            options = ["-I", str(shared / "include"), "-D", "HISTORY_LENGTH=5"]
            for target in (None, *targets):
                chosen = [f"--target={target}"] if target else []
                ir = subprocess.run(["clang", *chosen, "-ffreestanding", *options, "-S", "-emit-llvm", "-o", "-",
                                     root / "layout.c"], check=True, capture_output=True, text=True, timeout=30).stdout
                values = re.findall(r"i64 (\d+)", re.search(r"@layout = .*", ir).group(0))
                self.assertEqual(len(values), len(queries))
                program = '#c_import "filters.h";\n#c_import "layouts.h";\n' + "".join(
                    f"#assert({q} == {v});\n" for q, v in zip(queries, values))
                (root / "main.alloy").write_text(program)
                self.invoke("check", *chosen, *options, root / "main.alloy")
            # The numbers do differ between targets.
            self.assertNotEqual(values, re.findall(r"i64 (\d+)", re.search(r"@layout = .*", subprocess.run(
                ["clang", "-ffreestanding", *options, "-S", "-emit-llvm", "-o", "-", root / "layout.c"],
                check=True, capture_output=True, text=True, timeout=30).stdout).group(0)))

    def test_struct_errors(self):
        """What Alloy cannot lay out as C does is an error where it is used, and definitions match prototypes."""
        header = """
#include <stdint.h>
struct bits { uint8_t flag : 1; };
struct flexible { uint32_t count; int32_t data[]; };
struct packed { uint8_t a; uint32_t b; } __attribute__((packed));
struct aligned { uint32_t a __attribute__((aligned(8))); };
struct late { uint8_t a; uint32_t b __attribute__((packed)); };
struct lone { uint16_t a; } __attribute__((packed));
struct loose { uint8_t a; struct lone b; };
typedef uint32_t high_t __attribute__((aligned(8)));
typedef uint64_t low_t __attribute__((aligned(4)));
struct raised { high_t a; };
struct lowered { uint32_t a; low_t b; };
typedef struct { uint32_t a; } moved_t __attribute__((aligned(16)));
typedef union { uint32_t a; } joined_t __attribute__((aligned(8)));
struct moving_in { moved_t a; };
struct twice { uint8_t a; high_t b __attribute__((aligned(4))); };
struct plain { uint32_t a; };
typedef struct plain wide_plain_t __attribute__((aligned(16)));
int32_t take_plain(struct plain *p);
int32_t take_wide(wide_plain_t *p);
#pragma pack(push, 2)
struct pushed { uint8_t a; uint32_t b; };
#pragma pack(pop)
union wide { _Alignas(16) uint8_t raw[16]; };
struct holder { union wide value; };
struct unnamed { union { _Alignas(16) uint8_t raw[16]; } value; };
union none {};
typedef union { int32_t i; float f; } either_t;
typedef either_t wide_either_t __attribute__((aligned(8)));
struct nameless { uint8_t a; union { uint8_t b; }; uint32_t c; };
union later;
union moving { volatile uint32_t word; };
union inside { uint8_t a; struct { volatile uint8_t b[2]; } c; };
union u8 { int32_t i; };
union shared { int32_t i; };
typedef struct { int32_t x; int32_t y; } shared;
union match { int32_t i; };
enum mode { OFF, ON };
struct moded { enum mode mode; };
struct shaky { volatile uint32_t status; };
struct outer { struct bits inner; };
struct pointing { struct bits *inner; };
struct incomplete;
typedef struct { int32_t v; } fine_t;
void take_value(fine_t value);
void take_union(either_t value);
void take_later(union later *p);
void take_u8(union u8 *p);
void take_shared(union shared *p);
void take_match(union match *p);
void take_nameless(union { int32_t i; } *p);
void take_incomplete(struct incomplete *p);
void take_bits(struct bits *p);
int32_t scale(fine_t *state, int16_t sample, const int16_t *table);
"""
        uses = {
            "bits": "field 'flag' is a bitfield",
            "flexible": "field 'data' is a flexible array member",
            "packed": "it is packed or aligned by an attribute",
            "aligned": "field 'a' is packed or aligned by an attribute",
            "late": "field 'b' is packed or aligned by an attribute",
            "lone": "it is packed or aligned by an attribute",
            "loose": "since struct lone cannot: it is packed or aligned by an attribute",
            "raised": "its size or alignment differs from natural alignment",
            "moved_t": "its typedef changes its alignment",
            "joined_t": "its typedef changes its alignment",
            "moving_in": "field 'a' is a struct whose typedef changes its alignment",
            "twice": "field 'b' is not where natural alignment puts it",
            "wide_plain_t": "C typedef wide_plain_t cannot be imported: it changes the alignment of struct plain",
            "wide_either_t": "C typedef wide_either_t cannot be imported: it changes the alignment of union either_t",
            "pushed": "field 'b' is not where natural alignment puts it",
            "wide": "C union wide cannot be imported: it is aligned to 16 bytes",
            "holder": "C struct holder cannot be imported, since union wide cannot: it is aligned to 16 bytes",
            "unnamed": "field 'value' is a union that is aligned to 16 bytes",
            "moving": "C union moving cannot be imported: it has a volatile member",
            "inside": "C union inside cannot be imported: it has a volatile member",
            "nameless": "it has an anonymous member",
            "moded": "field 'mode' is an enum",
            "shaky": "field 'status' is a volatile value",
            "outer": "C struct outer cannot be imported, since struct bits cannot: field 'flag' is a bitfield",
            "pointing": "since struct bits cannot",
        }
        # Clang gives an empty union four bytes on Windows, as Microsoft's compiler does.
        if sys.platform != "win32":
            uses["none"] = "C union none cannot be imported: it has no fields"
            # Windows ignores a typedef with a lower alignment, so there the layout is the natural one.
            uses["lowered"] = "field 'b' is not where natural alignment puts it"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text(header)
            main = root / "main.alloy"
            main.write_text('#c_import "api.h";\nf :: (p: *mut fine_t) -> i32 { return #unsafe (*p).v; }\n')
            self.invoke("check", main)
            for name, message in uses.items():
                main.write_text(f'#c_import "api.h";\nf :: (p: *{name}) {{}}\n')
                error = self.invoke("check", main, status=1)
                self.assertIn("main.alloy:2:", error)
                self.assertIn(message, error)
            for call, message in (("take_value", "parameter 1 is a struct by value"),
                                  ("take_union", "parameter 1 is a union by value"),
                                  ("take_u8", "parameter 1 points to a union without a name that Alloy can use"),
                                  ("take_match", "parameter 1 points to a union without a name that Alloy can use"),
                                  ("take_shared", "since union shared cannot: a typedef of another type has the same name"),
                                  ("take_later", "since union later cannot: it has no definition here"),
                                  ("take_nameless", "parameter 1 points to a union without a name"),
                                  ("take_incomplete", "since struct incomplete cannot: it has no definition here"),
                                  ("take_wide", "parameter 1 points to a struct whose typedef changes its alignment"),
                                  ("take_bits", "since struct bits cannot")):
                main.write_text(f'#c_import "api.h";\nf :: () {{ #unsafe {call}(null); }}\n')
                self.assertIn(f"C function {call} cannot be imported", self.invoke("check", main, status=1))
                self.assertIn(message, self.invoke("check", main, status=1))
            main.write_text('#c_import "api.h";\nf :: () -> i32 { p := shared.{1, 2}; return p.y; }\n')
            self.invoke("check", main)
            # The tag still works if only a typedef changes the alignment.
            main.write_text('#c_import "api.h";\nf :: () -> i32 { mut p := plain.{1}; return #unsafe take_plain(&mut p); }\n')
            self.invoke("check", main)
            # A definition replaces the prototype if they agree.
            good = "(state: *mut fine_t, sample: i16, table: *i16) -> i32 { return widen(i32, sample); }"
            main.write_text(f'#c_import "api.h";\n#export #unsafe scale :: {good}\n')
            self.invoke("check", main)
            self.assertIn("define i32 @scale(", self.invoke("ir", main))
            for definition, message in (
                    (f"scale :: {good}", "scale needs #export, since a C header declares it"),
                    ("#export scale :: (state: *mut fine_t, sample: i16) -> i32 { return 0; }",
                     "scale takes 2 parameters, but its C prototype 3"),
                    ("#export scale :: (state: *mut fine_t, sample: i32, table: *i16) -> i32 { return 0; }",
                     "parameter 2 of scale is i32, but in its C prototype i16"),
                    ("#export scale :: (state: *fine_t, sample: i16, table: *i16) -> i32 { return 0; }",
                     "parameter 1 of scale is *fine_t, but in its C prototype *mut fine_t"),
                    ("#export scale :: (state: *mut fine_t, sample: i16, table: *mut i16) -> i32 { return 0; }",
                     "parameter 3 of scale is *mut i16, but in its C prototype *i16"),
                    ("#export scale :: (state: *mut fine_t, sample: i16, table: *i16) -> i16 { return 0; }",
                     "scale returns i16, but its C prototype i32"),
                    ("#export scale :: (state: *mut fine_t, sample: i16, table: *i16) { }",
                     "scale returns void, but its C prototype i32"),
                    ("#export take_bits :: (p: *mut void) {}", "cannot check take_bits against its C prototype"),
                    ("fine_t :: struct { v: i32; }", "duplicate declaration of 'fine_t'")):
                main.write_text(f'#c_import "api.h";\n{definition}\n')
                error = self.invoke("check", main, status=1)
                self.assertIn(message, error)
                self.assertIn("main.alloy:2:", error)

    def test_header_folders(self):
        """#c_import looks next to the file first and then in the -I folders, in their order."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for folder in ("one", "two", "src"):
                (root / folder / "sub").mkdir(parents=True)
            (root / "two/inner.h").write_text("typedef struct { int a; } inner_t;\nint inner_function(inner_t *p);\n")
            (root / "src/outer.h").write_text('#include "inner.h"\nint outer_function(inner_t *p);\n')
            main = root / "src/main.alloy"
            options = ["-I", str(root / "one"), "-I", str(root / "two")]
            # Both headers, as an included one does not bring in its functions.
            main.write_text('#c_import "outer.h";\n#c_import "inner.h";\n'
                            "f :: (p: *mut inner_t) -> i32 { return #unsafe (inner_function(p) + outer_function(p)); }\n")
            for target in (None, *targets):
                self.invoke("check", *([f"--target={target}"] if target else []), *options, main)
            main.write_text('#c_import "missing.h";\n')
            self.assertIn("main.alloy:1:1: error: cannot read import missing.h",
                          self.invoke("check", *options, main, status=1))
            main.write_text('#c_import "sub/size.h";\n#export SIZE: i32 : 2;\n')
            (root / "two/sub/size.h").write_text("#define SIZE 2\n")
            self.invoke("check", *options, main)
            # A folder with the name of the header is none.
            (root / "one/sub/size.h").mkdir()
            self.invoke("check", *options, main)
            (root / "one/sub/size.h").rmdir()
            (root / "one/sub/size.h").write_text("#define SIZE 1\n")
            self.assertIn("SIZE is 2, but its C macro is 1", self.invoke("check", *options, main, status=1))
            (root / "src/sub/size.h").write_text("#define SIZE 3\n")
            self.assertIn("SIZE is 2, but its C macro is 3", self.invoke("check", *options, main, status=1))
            # Only headers are looked for there.
            (root / "two/part.alloy").write_text("X :: 1;\n")
            main.write_text('#import "part.alloy";\n')
            self.assertIn("cannot read import part.alloy", self.invoke("check", *options, main, status=1))

    def test_enums(self):
        """C functions take and return enums by value, as the integer that Clang gives them."""
        header = """
#include <stdint.h>
typedef enum { OK_STATUS = 0, BAD_STATUS = -1 } status_t;
enum colour { RED, GREEN };
enum large { LOW_PART, HIGH_PART = 1LL << 40 };
typedef status_t (*handler_t)(enum colour c);
struct hooks { handler_t handler; };
status_t give_status(int32_t x);
int32_t take_colour(enum colour c, status_t s);
enum large give_large(enum large x);
status_t run_hook(const struct hooks *h, enum colour c);
status_t from_alloy(status_t s);
void fill_status(status_t *s);
enum colour *find_colour(void);
enum later;
void take_later(enum later *x);
void pass_later(enum later x);
enum early;
enum early give_early(enum early x);
enum early { EARLIEST = -2 };
"""
        driver = """
#include "api.h"
status_t give_status(int32_t x) { return x ? BAD_STATUS : OK_STATUS; }
int32_t take_colour(enum colour c, status_t s) { return c == GREEN && s == BAD_STATUS ? 5 : 0; }
enum early give_early(enum early x) { return x == EARLIEST ? 0 : EARLIEST; }
enum large give_large(enum large x) { return x == HIGH_PART ? LOW_PART : HIGH_PART; }
status_t run_hook(const struct hooks *h, enum colour c) { return from_alloy(h->handler(c)); }
"""
        # Every enum is an int on Windows, which cuts off the large member as well.
        source = """#c_import "api.h";
#run { if (PLAIN) { #insert "colour :: (x: i32) -> i32 { return x; }"; } else { #insert "colour :: (x: i32) -> u32 { return wrap(u32, x); }"; } }
hook :: (c: KIND) -> i32 { if (c == 1) { return -1; } return 0; }
#export from_alloy :: (s: i32) -> i32 { return s * 1; }
main :: () -> i32 {
    h := hooks.{&hook};
    #unsafe {
        if (give_status(1) != -1 || give_status(0) != 0) { return 1; }
        if (take_colour(colour(1), -1) != 5) { return 2; }
        if (wrap(i64, give_large(0)) != HIGH) { return 3; }
        if (give_early(-2) != 0 || give_early(0) != -2) { return 5; }
        if (run_hook(&h, 1) != -1 || run_hook(&h, 0) != 0) { return 4; }
    }
    return 0;
}
"""
        windows = sys.platform == "win32"
        source = source.replace("PLAIN", str(windows).lower()).replace("KIND", "i32" if windows else "u32")
        source = source.replace("HIGH", "0" if windows else "1 << 40")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text(header)
            (root / "api.c").write_text(driver)
            main = root / "main.alloy"
            main.write_text(source)
            self.invoke("build", main, root / "program", root / "api.c")
            self.assertEqual(subprocess.run([root / "program"], timeout=30).returncode, 0)
            main.write_text(source.replace(str(windows).lower(), "false").replace("c: i32", "c: u32"))
            for target in targets:
                self.invoke("object", "--target=" + target, main, root / "main.o")
            for code, message in (
                    ("f :: () { #unsafe fill_status(null); }", "parameter 1 points to an enum"),
                    ("f :: () { _ := #unsafe find_colour(); }", "its result points to an enum"),
                    ("f :: () { #unsafe take_later(null); }", "parameter 1 points to an enum"),
                    ("f :: () { #unsafe pass_later(0); }", "parameter 1 is an enum without a definition here"),
                    ("#export from_alloy :: (s: u8) -> i32 { return 0; }",
                     "parameter 1 of from_alloy is u8, but in its C prototype i32")):
                main.write_text('#c_import "api.h";\n' + code + "\n")
                with self.subTest(code=code):
                    self.assertIn(message, self.invoke("check", main, status=1))

    def test_generated_exports(self):
        """A generated function replaces the C prototype like a written one, and is compared with it."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text("#include <stdint.h>\nint32_t twice(int32_t x);\nint32_t other(int32_t x);\n"
                                        "int32_t vary(int32_t x, ...);\n")
            (root / "system.h").write_text("#include <stdlib.h>\n")
            (root / "api.c").write_text('#include "api.h"\nint32_t other(int32_t x) { return twice(x) + 1; }\n')
            main = root / "main.alloy"
            good = '#insert syntax("#export twice :: (x: i32) -> i32 { return x * 2; }");'
            main.write_text('#c_import "api.h";\n#run { if (c_defined("INT32_MAX")) { ' + good + " } }\n"
                            "main :: () -> i32 { return twice(1) + #unsafe other(2); }\n")
            self.invoke("build", main, root / "program", root / "api.c")
            self.assertEqual(subprocess.run([root / "program"], timeout=30).returncode, 7)
            for target in targets:
                self.invoke("object", "--target=" + target, main, root / "main.o")
                self.assertIn(b"twice", (root / "main.o").read_bytes())
            # Generators still see the prototype, also after it has been replaced.
            main.write_text('#c_import "api.h";\n#run { ' + good + ' }\n#run { #assert(decl("twice").kind == "prototype"); }\n')
            self.invoke("check", main)
            # The system gives way to other names, as it does to written ones.
            main.write_text('#c_import "system.h";\n#run { #insert "labs :: (x: u8) -> u8 { return x; } abs: u8 : 3;"; }\n'
                            "f :: () -> u8 { return labs(abs); }\n")
            self.invoke("check", main)
            # A module that is imported by name keeps its function in its own object.
            (root / "part.alloy").write_text('#c_import "api.h";\n#run { ' + good + " }\n")
            main.write_text('#import part;\n#c_import "api.h";\nf :: () -> i32 { return part.twice(1); }\n')
            self.invoke("check", main)
            # Two objects cannot both have it.
            for other in ("#run { " + good + " }", "#export twice :: (x: i32) -> i32 { return x; }"):
                (root / "second.alloy").write_text('#c_import "api.h";\n' + other + "\n")
                for imports in ("#import part; #import second;", "#import second; #import part;"):
                    main.write_text(imports + "\nf :: () -> i32 { return part.twice(1) + second.twice(1); }\n")
                    self.assertIn("duplicate declaration of 'twice', which another module exports as well",
                                  self.invoke("check", main, status=1))
            for header, code, message in (
                    ("api.h", "#export twice :: (x: i32) -> i64 { return 1; }", "twice returns i64, but its C prototype i32"),
                    ("api.h", "#export twice :: () -> i32 { return 1; }", "twice takes 0 parameters, but its C prototype 1"),
                    ("api.h", "twice :: (x: i32) -> i32 { return x; }", "twice needs #export, since a C header declares it"),
                    ("api.h", "#export vary :: (x: i32) -> i32 { return x; }",
                     "cannot check vary against its C prototype. C function vary cannot be imported: it is variadic"),
                    ("system.h", "#export abs :: (x: u8) -> i32 { return 1; }", "parameter 1 of abs is u8, but in its C prototype i32")):
                main.write_text(f'#c_import "{header}";\n#run {{ #insert syntax("{code}"); }}\n')
                with self.subTest(code=code):
                    error = self.invoke("check", main, status=1)
                    self.assertIn(message, error)
                    self.assertIn("main.alloy:2:", error)
            main.write_text('#c_import "api.h";\n#run { ' + good + " }\n#export twice :: (x: i32) -> i32 { return x; }\n")
            self.assertIn("duplicate declaration of 'twice'", self.invoke("check", main, status=1))

    def test_unions(self):
        """Alloy keeps C unions, and C and raw pointers get at their members."""
        header = """
#include <stdint.h>
typedef union { float f; uint32_t u; uint8_t raw[6]; } word_t;
struct message { uint8_t kind; word_t word; union { uint16_t code; uint8_t raw[2]; } extra; };
void set(word_t *word, float value);
uint32_t sum(const struct message *m);
"""
        driver = """#include "api.h"
void set(word_t *word, float value) { word->f = value; }
uint32_t sum(const struct message *m) { return m->kind + m->word.u + m->extra.code; }
"""
        program = """#c_import "api.h";
mut shared: word_t = word_t.{[0; 2]};
main :: () -> i32 {
    mut m := message.{1, word_t.{[7, 0]}, [300]};
    if (#unsafe sum(&m) != 308) { return 1; }
    #unsafe set(&mut m.word, 1.0f);
    if (m.word.storage[0] != 0x3F800000 || #unsafe *cast(*f32, &m.word) != 1.0f) { return 2; }
    #unsafe { *cast(*mut u32, &mut m.word) = 2; set(&mut shared, 2.0f); }
    if (#unsafe sum(&m) != 303 || #unsafe shared.storage[0] != 0x40000000) { return 3; }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text(header)
            (root / "driver.c").write_text(driver)
            (root / "main.alloy").write_text(program)
            for level in ("-O0", "-O2"):
                self.invoke("build", level, root / "main.alloy", root / "main", root / "driver.c")
                subprocess.run([root / "main"], timeout=5, check=True)
            for target in targets:
                self.invoke("object", "--target=" + target, root / "main.alloy", root / "main.o")
            if sys.platform != "linux":
                return
            # A mutex of the system, in a struct that four threads share.
            (root / "api.h").write_text("#include <pthread.h>\n")
            (root / "main.alloy").write_text("""#c_import "api.h";
Counter :: struct { lock: pthread_mutex_t; count: u32; }
#run { t := type_info(pthread_mutex_t); #insert "COUNT: usize : " + str(t.size / t.alignment) + ";"; }
work :: (arg: *mut void) -> *mut void {
    c := #unsafe cast(*mut Counter, arg);
    for (_i in 0..50000) {
        #unsafe { pthread_mutex_lock(&mut (*c).lock); (*c).count += 1; pthread_mutex_unlock(&mut (*c).lock); }
    }
    return null;
}
main :: () -> i32 {
    mut c := Counter.{pthread_mutex_t.{[0; COUNT]}, 0};
    mut ids: [4]u64 = [0; 4];
    #unsafe pthread_mutex_init(&mut c.lock, null);
    for (i in 0..4) { if (#unsafe pthread_create(&mut ids[i], null, &work, &mut c) != 0) { return 1; } }
    for (i in 0..4) { #unsafe pthread_join(ids[i], null); }
    return narrow(i32, c.count / 5000);
}
""")
            self.invoke("build", "-O2", root / "main.alloy", root / "main")
            self.assertEqual(subprocess.run([root / "main"], timeout=20).returncode, 40)

    def test_unnamed_structs(self):
        """A struct without a name gets one from the field that has its type."""
        header = """
#include <stdint.h>
#define PAIR struct { int32_t a; } p; struct { uint8_t b; } q
struct track {
    struct { int32_t step_sin; int32_t step_cos; } ref;
    struct { uint8_t tag; struct { uint8_t x; uint64_t y; } deep; } accu[2][3];
    const struct { uint16_t gain; } *table;
    struct { int8_t v; } one, two;
    PAIR;
};
typedef struct { struct { float f; } in; } plain_t;
struct bits { struct { uint8_t flag : 1; } flags; };
struct member { struct { struct { int32_t p; }; int32_t q; } in; };
struct tagged { struct { int32_t a; } ref; };
struct tagged_ref { uint8_t z; };
struct aliased { struct { int32_t a; } ref; };
typedef struct { uint8_t z; } aliased_ref;
struct called { struct { int32_t a; } ref; };
int32_t called_ref(void);
struct twice { struct { struct { int32_t a; } b; } a; struct { int8_t c; } a_b; };
int32_t advance(struct track *t);
int32_t take_bits(struct bits *b);
"""
        driver = """#include "api.h"
int32_t advance(struct track *t) {
    t->ref.step_sin += t->table->gain;
    t->accu[1][2].deep.y = 1u << 20;
    return t->ref.step_cos + t->accu[1][2].tag + t->two.v + t->p.a + t->q.b;
}
int32_t called_ref(void) { return 5; }
"""
        program = """#c_import "api.h";
fill :: (tag: u8) -> track_accu { return track_accu.{tag, track_accu_deep.{0, 0}}; }
main :: () -> i32 {
    gain := track_table.{40};
    mut t := track.{track_ref.{2, 3}, [[fill(0), fill(0), fill(0)], [fill(0), fill(0), fill(9)]],
        #unsafe cast(*track_table, &gain),
        track_one.{1}, track_one.{20}, track_p.{100}, track_q.{200}};
    if (#unsafe advance(&mut t) != 332) { return 1; }
    if (t.ref.step_sin != 42 || t.accu[1][2].deep.y != 1 << 20) { return 2; }
    named := tagged_ref.{1};
    other := aliased_ref.{1};
    if (#unsafe called_ref() != 5 || named.z != other.z) { return 3; }
    x := plain_t.{plain_t_in.{1.5}};
    return cast_int(x.in.f);
}
cast_int :: (f: f32) -> i32 { if (f == 1.5) { return 0; } return 4; }
"""
        taken = "its name in Alloy would be {}, which something else has"
        errors = {
            "bits": "C struct bits cannot be imported, since the struct of field 'flags' in bits cannot: field 'flag' is a bitfield",
            "member": "since the struct of field 'in' in member cannot: it has an anonymous member",
            "tagged": "since the struct of field 'ref' in tagged cannot: " + taken.format("tagged_ref"),
            "aliased": taken.format("aliased_ref"),
            "called": taken.format("called_ref"),
            "twice": taken.format("twice_a_b"),
        }
        sizes = {"track": "struct track", "track_ref": "((struct track *)0)->ref",
                 "track_accu": "((struct track *)0)->accu[0][0]",
                 "track_accu_deep": "((struct track *)0)->accu[0][0].deep",
                 "track_table": "*((struct track *)0)->table", "track_one": "((struct track *)0)->two",
                 "track_p": "((struct track *)0)->p", "track_q": "((struct track *)0)->q"}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text(header)
            (root / "driver.c").write_text(driver)
            main = root / "main.alloy"
            main.write_text(program)
            for level in ("-O0", "-O2"):
                self.invoke("build", level, main, root / "main", root / "driver.c")
                self.assertEqual(subprocess.run([root / "main"], timeout=5).returncode, 0)
            for target in targets:
                self.invoke("object", "--target=" + target, main, root / "main.o")
                (root / "sizes.c").write_text('#include "api.h"\nunsigned long long sizes[] = {' + ", ".join(
                    f"sizeof({c})" for c in sizes.values()) + "};\n")
                ir = subprocess.run(["clang", "--target=" + target, "-ffreestanding", "-S", "-emit-llvm", "-o", "-",
                                     root / "sizes.c"], check=True, capture_output=True, text=True, timeout=30).stdout
                values = re.findall(r"i64 (\d+)", re.search(r"@sizes = .*", ir).group(0))
                (root / "sizes.alloy").write_text('#c_import "api.h";\n' + "".join(
                    f"#assert(size_of({name}) == {value});\n" for name, value in zip(sizes, values, strict=True)))
                self.invoke("check", "--target=" + target, root / "sizes.alloy")
            for name, message in errors.items():
                main.write_text(f'#c_import "api.h";\nf :: (p: *{name}) {{}}\n')
                self.assertIn(message, self.invoke("check", main, status=1))
            main.write_text('#c_import "api.h";\nf :: (p: *mut bits) { #unsafe take_bits(p); }\n')
            self.assertIn("C function take_bits cannot be imported, since the struct of field 'flags' in bits cannot",
                          self.invoke("check", main, status=1))
            # All other names in the program come first as well, in any order, and the rest still works.
            rest = "f :: (p: *plain_t) -> i32 { return #unsafe called_ref(); }\n"
            users = ("g :: (t: *mut track) {}", "g :: (t: *mut user_t) {}", "g :: () { #unsafe advance(null); }",
                     "#export #unsafe advance :: (t: *mut void) -> i32 { return 0; }")
            (root / "user.h").write_text('#include "api.h"\ntypedef struct user { struct track *t; } user_t;\n')
            for i, other in enumerate(("struct track_ref { char other; };", "int32_t track_ref(int32_t x);",
                                       "struct track_ref { int32_t step_sin; int32_t step_cos; };",
                                       "typedef struct far { int32_t x; } track_ref;", None)):
                (root / f"other{i}.h").write_text(f"#include <stdint.h>\n{other or ''}\nstruct there {{ int8_t x; }};\n")
                own = "" if other else "track_ref :: struct { x: i32; }\n"
                for headers in (("api", "user", f"other{i}"), (f"other{i}", "api", "user")):
                    start = "".join(f'#c_import "{name}.h";\n' for name in headers) + own + rest
                    with self.subTest(start=start):
                        main.write_text(start)
                        self.invoke("check", main)
                        for use in users:
                            main.write_text(start + use + "\n")
                            self.assertIn("since the struct of field 'ref' in track cannot: " + taken.format("track_ref"),
                                          self.invoke("check", main, status=1))
            # Headers that include the same one agree on its names.
            (root / "again.h").write_text('#include "api.h"\nvoid again(struct track *t);\n')
            main.write_text('#c_import "api.h";\n#c_import "again.h";\nf :: (t: &mut track) { #unsafe again(t); }\n')
            self.invoke("check", main)

    def test_optional_file(self):
        """A generator can insert a whole file, or leave it out."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "config.h").write_text("#ifndef TRACKING\n#define TRACKING 0\n#endif\n")
            (root / "filter.alloy").write_text("smooth :: (x: i32) -> i32 { return x / 2; }\n")
            (root / "tracking.inc").write_text("#export track :: (x: i32) -> i32 { return smooth(x); }\n")
            main = root / "tracking.alloy"
            main.write_text('#c_import "config.h";\n#import "filter.alloy";\n'
                            '#run { if (c_macro("TRACKING") != 0) { #insert read_file("tracking.inc"); } }\n')
            self.assertNotIn("@track(", self.invoke("ir", main))
            self.assertIn("@track(", self.invoke("ir", "-D", "TRACKING=1", main))

    def test_generator_reflection(self):
        """Generators see imported structs by tag and typedef, also beside function pointers."""
        header = """
#include <stdint.h>
typedef void (*result_fn)(uint32_t value);
struct filter_state { int32_t sum; int16_t input[15]; };
typedef struct filter_state filter_state_t;
struct filter { uint8_t bandwidth; result_fn result_cb; filter_state_t state; };
typedef struct filter filter_t;
struct test { _Bool (*ready)(const int32_t *, uint8_t); };
typedef struct { uint8_t flag : 1; } bits_t;
void filter_step(filter_t *f, int16_t sample);
void take_bits(bits_t *bits);
"""
        source = """#c_import "filter.h";
#run {
    for name in ["filter_state", "filter_state_t"] {
        #assert(fields(name)[1].name == "input" && decl(name).name == "filter_state");
        #assert(type_info(name) == type_info(filter_state_t) && type_info(name).size == 36);
    }
    #assert(fields(filter_t).len == 3 && type_info(filter_t).name == "filter");
    call := type_info(filter_t).fields[1];
    #assert(call.offset == pointer_bits() / 8 && call.type.kind == "pointer");
    #assert(call.type.size == pointer_bits() / 8 && call.type.element.kind == "function");
    // Copies a struct with the spelled types and with the descriptors.
    mut spelled := [];
    for f in fields(test) { spelled += [[f.name, f.type]]; }
    #insert struct_decl("Spelled", spelled);
    mut typed := [];
    for f in type_info(test).fields { typed += [[f.name, f.type]]; }
    #insert struct_decl("Typed", typed);
}
ready :: (p: *i32, n: u8) -> bool { return n == 1; }
make :: () { a := Spelled.{&ready}; b := Typed.{a.ready}; }
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "filter.h").write_text(header)
            main = root / "main.alloy"
            main.write_text(source)
            self.invoke("check", main)
            for target in targets:
                self.invoke("object", "--target=" + target, main, root / "main.o")
            for use, message in (("fields(bits_t)", "field 'flag' is a bitfield"),
                                 ('fields("bits_t")', "field 'flag' is a bitfield"),
                                 ("type_info(bits_t)", "field 'flag' is a bitfield"),
                                 ('params("take_bits")', "C function take_bits cannot be imported"),
                                 ('fields("missing")', "unknown reflected declaration"),
                                 ("type_info(missing)", "expected a declared type")):
                main.write_text(f'#c_import "filter.h";\n#run {{ x := {use}; }}\n')
                error = self.invoke("check", main, status=1)
                self.assertIn(message, error)
                self.assertIn("main.alloy:2:", error)

    def test_macros(self):
        """Generators and exported constants see macros as Clang does, with the options of the build."""
        header = """
#include <stdint.h>
#include "limits_of_meter.h"
#define DECIMATION 15
#define SHIFT_BITS 24
#define OFFSET (-5)
#define GAIN 1.5
#define NAME "meter"
#define EMPTY
#define SCALE(x) ((x) * 2)
#define PAIR(x, y) x
#define NOTHING() 1
#define SELF SELF
#define ALLOY_TEXT 5
#define HIGH 0xFFFFFFFFFFFFFFFFull
#define BYTE ((uint8_t)300)
#define STATE_SIZE sizeof(struct filter_state)
#define GONE 1
#undef GONE
enum { FIRST = 7 };
#define FIRST FIRST
typedef enum { LOWEST = -3, MIDDLE = 4, WIDE = DECIMATION * 2 } step_t;
static const int32_t variable = 5;
int32_t function(void);
struct filter_state { void *next; int16_t input[DECIMATION]; };
"""
        checks = """#c_import "filter.h";
#run {
    #assert(c_macro("DECIMATION") == 15 && c_macro("SLOTS") == 3 && c_macro("FIRST") == 7 && c_macro("ALLOY_TEXT") == 5);
    #assert(c_macro("HIGH") == 0xFFFFFFFFFFFFFFFF && c_macro("BYTE") == 44);
    #assert(c_macro("STATE_SIZE") == type_info("filter_state").size);
    #assert(c_macro("OFFSET") == -5 && c_macro("OFFSET") + 6 == 1);
    #assert(c_macro("LOWEST") == -3 && c_macro("WIDE") == 30 && !c_defined("LOWEST") && !c_defined("WIDE") && c_defined("FIRST"));
    #insert constant_decl("STEP", "i8", c_macro("LOWEST"));
    #assert(c_defined("SCALE") && c_defined("GAIN") && !c_defined("GONE") && !c_defined("METER_B"));
    mut table := "SLOW";
    if (c_defined("METER_A") && c_macro("METER_A") == 1) { table = "FAST"; }
    #insert syntax("limit :: () -> u32 { return " + table + "; }");
    #insert syntax("#export SLOTS: u8 : 3;");
}
SLOW: u32 : 10;
FAST: u32 : 20;
PER_SLOT: usize : 5;
#export DECIMATION: usize : PER_SLOT * 3;
#export SHIFT_BITS: i32 : 24;
#export OFFSET: i8 : -5;
#export LOWEST: i32 : -3;
#export MIDDLE: u8 : 4;
#assert(STEP == -3);
#export HIGH: u64 : 0xFFFFFFFFFFFFFFFF;
#test chosen :: () { #assert(limit() == LIMIT); }
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "filter.h").write_text(header)
            (root / "limits_of_meter.h").write_text("#define SLOTS 3\n")
            main = root / "main.alloy"
            for limit, options in ((10, []), (10, ["-DMETER_A=0"]), (20, ["-D", "METER_A"])):
                main.write_text(checks.replace("LIMIT", str(limit)))
                self.assertIn("PASS chosen", self.invoke("test", *options, main))
            for target in targets:
                self.invoke("object", "--target=" + target, main, root / "main.o")
                self.assertNotIn(b"SHIFT_BITS", (root / "main.o").read_bytes())
            main.write_text('#c_import "filter.h";\n#run { #print(str(c_macro("__ARM_ARCH"))); }\n')
            for target, arch in (("thumbv6m-none-eabi", "6"), ("thumbv8m.main-none-eabi", "8")):
                result = subprocess.run([compiler, "check", "--target=" + target, main], text=True, capture_output=True)
                self.assertEqual((result.stdout + result.stderr).strip(), arch)

            (root / "other.h").write_text("#define DECIMATION 10\n#define GAIN 2\n#define SHIFT_BITS 24\n"
                                          "#define MIDDLE 9\n#define WIDE 30\n")
            (root / "user.alloy").write_text('#c_import "filter.h";\n')
            one, two = '#c_import "filter.h";', '#c_import "filter.h"; #c_import "other.h";'
            main.write_text(two + '\n#export SHIFT_BITS :: 24;\n#run { #assert(c_macro("SHIFT_BITS") == 24); }\n'
                            '#run { #assert(c_macro("WIDE") == 30 && c_defined("WIDE")); }\n')
            self.invoke("check", main)
            for imports, code, message in (
                    (one, '#run { x := c_macro("MISSING"); }', "C macro MISSING is not defined here. Test it with c_defined"),
                    (one, '#run { x := c_macro("GONE"); }', "C macro GONE is not defined here"),
                    (one, '#run { x := c_macro("SCALE"); }', "C macro SCALE takes arguments"),
                    (one, '#run { x := c_macro("PAIR"); }', "C macro PAIR takes arguments"),
                    (one, '#run { x := c_macro("NOTHING"); }', "C macro NOTHING takes arguments"),
                    (one, '#run { x := c_macro("SELF"); }', "C macro SELF is not an integer constant"),
                    (one, '#run { x := c_macro("GAIN"); }', "C macro GAIN is not an integer constant"),
                    (one, '#run { x := c_macro("NAME"); }', "C macro NAME is not an integer constant"),
                    (one, '#run { x := c_macro("EMPTY"); }', "C macro EMPTY is not an integer constant"),
                    (one, '#run { x := c_macro("variable"); }', "C macro variable is not defined here"),
                    (one, '#run { x := c_macro("function"); }', "C macro function is not defined here"),
                    (one, '#run { x := c_macro("step_t"); }', "C macro step_t is not defined here"),
                    (one, '#run { x := c_macro("int"); }', "C macro int is not defined here"),
                    (two, '#run { x := c_macro("MIDDLE"); }', "C macro MIDDLE is 4 in filter.h but 9 in other.h"),
                    (one, "#export LOWEST: i32 : 3;", "LOWEST is 3, but its C enum member is -3"),
                    (one, '#run { x := c_macro("A) + (1"); }', "expected the name of a C macro"),
                    (two, '#run { x := c_macro("DECIMATION"); }', "C macro DECIMATION is 15 in filter.h but 10 in other.h"),
                    (two, '#run { x := c_macro("GAIN"); }', "C macro GAIN is no integer constant in filter.h but 2 in other.h"),
                    ("", '#run { x := c_macro("SLOTS"); }', "c_macro needs a #c_import in this module"),
                    # The headers of an imported module are its own.
                    ('#import "user.alloy";', '#run { x := c_defined("SLOTS"); }', "c_defined needs a #c_import in this module"),
                    (one, "#export SHIFT_BITS: i32 : 16;", "SHIFT_BITS is 16, but its C macro is 24"),
                    (one, "#export OFFSET: u8 : 251;", "OFFSET is 251, but its C macro is -5"),
                    (one, "#export HIGH: i64 : -1;", "HIGH is -1, but its C macro is 18446744073709551615"),
                    (one, "#export MISSING :: 1;", "no imported header defines a macro MISSING"),
                    ("", "#export SHIFT_BITS :: 24;", "no imported header defines a macro SHIFT_BITS"),
                    (one, "#export SCALE :: 2;", "C macro SCALE takes arguments"),
                    (one, "#export GAIN :: 1;", "C macro GAIN is not an integer constant"),
                    (one, "#export GAIN: f32 : 1.5;", "#export compares integer constants only"),
                    (one, "#export SHIFT_BITS: bool : true;", "#export compares integer constants only"),
                    (two, "#export DECIMATION :: 15;", "C macro DECIMATION is 15 in filter.h but 10 in other.h"),
                    (one, "#export SHIFT_BITS: i32 = 24;", "#export requires a function or a constant"),
                    (one, "#export State :: struct { x: u8; }", "#export requires a function or a constant")):
                with self.subTest(code=code):
                    main.write_text(f"{imports}\n{code}\n")
                    error = self.invoke("check", main, status=1)
                    self.assertIn(message, error)
                    self.assertIn("main.alloy:2:", error)

    def test_pointer_calls(self):
        """Alloy calls the functions that C stores in structs."""
        header = """
#include <stdbool.h>
#include <stdint.h>
typedef void (*result_fn)(uint32_t value);
struct filter { uint8_t bandwidth; result_fn result_cb; int8_t (*scale)(int8_t, uint16_t, const int32_t *); };
typedef struct filter filter_t;
void filter_init(filter_t *f);
uint32_t filter_seen(void);
"""
        driver = """
#include "filter.h"
static uint32_t seen;
static void result(uint32_t value) { seen = value; }
static int8_t scale(int8_t x, uint16_t n, const int32_t *by) { return (int8_t)(x * *by + (n == 65535)); }
void filter_init(filter_t *f) { f->result_cb = result; f->scale = scale; }
uint32_t filter_seen(void) { return seen; }
"""
        emit = """#c_import "filter.h";
#export emit :: (f: *filter_t, value: u32) { #unsafe (*f).result_cb(value); }
#export scaled :: (f: *filter_t, x: i8, n: u16) -> i8 { by: i32 = -3; return #unsafe (*f).scale(x, n, &by); }
"""
        body = """
call :: (f: &filter_t, value: u32) { #unsafe f.result_cb(value); }
main :: () -> i32 {
    mut f := filter_t.{0, null, null};
    #unsafe filter_init(&mut f);
    if (f.result_cb != null) { call(&f, 77); }
    by: i32 = -3;
    if (#unsafe f.scale(-4, 65535, &by) != 13) { return 1; }
    if (#unsafe filter_seen() != 77) { return 2; }
    BREAK
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "filter.h").write_text(header)
            (root / "driver.c").write_text(driver)
            main = root / "main.alloy"
            main.write_text(emit + body.replace("BREAK", ""))
            for level in ("-O0", "-O2"):
                self.invoke("build", level, main, root / "main", root / "driver.c")
                self.assertEqual(subprocess.run([root / "main"], timeout=5).returncode, 0)
            main.write_text(emit + body.replace("BREAK", "f.result_cb = null; call(&f, 1);"))
            self.invoke("build", main, root / "main", root / "driver.c")
            self.assertTrue(trapped(subprocess.run([root / "main"], timeout=30, capture_output=True).returncode))
            main.write_text(emit)
            self.assertRegex(self.invoke("ir", main), r"call signext i8 %\d+\(i8 signext %\w+, i16 zeroext %\w+, ptr %\w+\)")
            for target in targets:
                self.invoke("object", "--target=" + target, main, root / "main.o")
            for code, message in (
                    ("f.result_cb(1);", "call requires #unsafe"),
                    ("#unsafe f.result_cb();", "expected 1 argument, found 0"),
                    ("#unsafe f.result_cb(true);", "expected u32, found bool"),
                    ("#unsafe f.bandwidth(1);", "value is not callable"),
                    ("#unsafe f.missing(1);", "unknown field 'missing'"),
                    ("x: u32 = 1; x(1);", "value is not callable"),
                    ("defer #unsafe f.result_cb(1);", "defer requires")):
                with self.subTest(code=code):
                    main.write_text(f'#c_import "filter.h";\nuse :: (f: &filter_t) {{\n{code} }}\n')
                    error = self.invoke("check", main, status=1)
                    self.assertIn(message, error)
                    self.assertIn("main.alloy:3:", error)
            main.write_text("f :: (x: u32) -> u32 { return x; }\nP: *(u32) -> u32 : &f;\ng :: () -> u32 { return #unsafe P(1); }\n"
                            "X: u32 : #run g();\n")
            self.assertIn("unsupported or unsafe #run expression", self.invoke("check", main, status=1))
            main.write_text("#test null_call :: () { p: *(u32) = null; #unsafe p(1); }\n")
            self.assertIn("call of a null function pointer", self.invoke("test", main, status=1))

    def test_pointer_arguments(self):
        """Alloy functions pass raw pointers on, and unsafe ones take references as pointers."""
        program = """
Window :: struct { start: *u8; length: usize; }
first :: (p: *u8) -> u8 { return #unsafe *p; }
view :: (p: *mut u8) -> *u8 { return p; }
#unsafe fill :: (p: *mut u8, n: usize, value: u8) {
    data := #unsafe p[mut 0..n];
    for (x in &mut data) { *x = value; }
}
#unsafe total :: (p: *u8, n: usize) -> u32 {
    data := #unsafe p[0..n];
    mut s: u32 = 0;
    for (x in &data) { s = s + widen(u32, *x); }
    return s;
}
#unsafe start :: (p: *mut u8) -> u8 {
    read: *u8 = p;
    w := Window.{p, 1};
    return first(read) + first(w.start) + first(view(p)) + first(p);
}
#test pointers :: () {
    mut buf: [4]u8 = [1, 2, 3, 4];
    #unsafe fill(&mut buf[1], 2, 9);
    #assert(buf[0] == 1 && buf[1] == 9 && buf[2] == 9 && buf[3] == 4);
    #assert(#unsafe total(&buf[0], 4) == 23);
    #assert(#unsafe total(&mut buf[0], 2) == 10);
    #assert(#unsafe start(&mut buf[3]) == 16);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.alloy"
            main.write_text(program)
            self.assertIn("PASS pointers", self.invoke("test", main))
            for target in ("thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                self.invoke("object", "--target=" + target, main, Path(tmp) / "main.o")
            for code, message in [
                    ("plain :: (p: *mut u8) {}\nf :: () { mut b: u8 = 0; plain(&mut b); }",
                     "a reference becomes a raw pointer only in a call to an unsafe function"),
                    ("#unsafe g :: (p: *mut u8) {}\nf :: () { b: u8 = 0; #unsafe g(&b); }",
                     "expected *mut u8, found &u8"),
                    ("#unsafe g :: (p: *mut u8) {}\nf :: (q: *u8) { #unsafe g(q); }",
                     "expected *mut u8, found *u8"),
                    ("f :: (q: *u8) { w: *mut u8 = q; }", "expected *mut u8, found *u8"),
                    ("f :: (q: *mut u16) { w: *u8 = q; }", "expected *u8, found *mut u16")]:
                with self.subTest(code=code):
                    main.write_text(code)
                    self.assertIn(message, self.invoke("check", main, status=1))

    def test_pointer_slices(self):
        """`#unsafe data[lo..hi]` views memory from C, checked against the length it is given."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "api.h").write_text(
                "#include <stdint.h>\nconst uint16_t *values(void);\nint32_t *space(void);\n"
                "const uint8_t *nothing(void);\nvoid *opaque(void);\nint32_t sum(void);\n")
            (root / "api.c").write_text(
                '#include "api.h"\nstatic const uint16_t v[] = {10, 20, 30, 40};\nstatic int32_t s[3];\n'
                "const uint16_t *values(void) { return v; }\nint32_t *space(void) { return s; }\n"
                "const uint8_t *nothing(void) { return 0; }\nvoid *opaque(void) { return 0; }\n"
                "int32_t sum(void) { return s[0] + s[1] + s[2]; }\n")
            main = root / "main.alloy"
            header = '#c_import "api.h";\nunknown :: (v: i32) -> i32 { x := v; return #unsafe volatile_load(&x); }\n'
            def program(body):
                main.write_text(header + "main :: () -> i32 {\n" + body + "\n}\n")
                return main
            program("""
                all := #unsafe values()[0..4];
                if (all.len != 4 || all[3] != 40) { return 1; }
                middle := #unsafe values()[1..unknown(3)];
                if (middle.len != 2 || middle[0] != 20) { return 2; }
                room := #unsafe space()[mut 0..3];
                for (i in 0..room.len) { room[i] = narrow(i32, i) * 7; }
                if ((#unsafe sum()) != 21) { return 3; }
                if ((#unsafe nothing()[0..0]).len != 0) { return 4; }
                return 0;""")
            out = root / "program"
            self.invoke("build", main, out, root / "api.c")
            self.assertEqual(subprocess.run([out], timeout=5).returncode, 0)
            # The checks that remain at run time stop the program.
            for bounds in ("0..unknown(-1)", "unknown(3)..2"):
                self.invoke("build", program(f"return narrow(i32, (#unsafe values()[{bounds}]).len);"), out, root / "api.c")
                self.assertTrue(trapped(subprocess.run([out], timeout=5).returncode), bounds)
            self.invoke("build", program("return narrow(i32, (#unsafe nothing()[0..unknown(1)]).len);"), out, root / "api.c")
            self.assertTrue(trapped(subprocess.run([out], timeout=5).returncode))
            for body, error in [("_ := values()[0..4];", "slicing a raw pointer requires #unsafe"),
                                ("_ := #unsafe values()[0..];", "slicing a raw pointer requires an end"),
                                ("_ := #unsafe values()[mut 0..4];", "mutable slice requires a writable pointer"),
                                ("_ := #unsafe opaque()[0..4];", "cannot slice a pointer to void"),
                                ("_ := #unsafe values()[3..1];", "slice range ends before it starts"),
                                ("_ := #unsafe values()[-1..1];", "negative slice bound")]:
                self.assertIn(error, self.invoke("check", program(body + " return 0;"), status=1))
            # A function without reference inputs can return such a slice, and only that.
            main.write_text(header + "all :: () -> []u16 { return #unsafe values()[0..4]; }\n"
                            "main :: () -> i32 { a := all(); b := all(); return widen(i32, a[0] + b[1]); }\n")
            self.invoke("check", main)
            main.write_text("local :: () -> []u8 { a: [2]u8 = [1, 2]; return a[0..1]; }\n")
            self.assertIn("reference return needs a reference input, immutable module data or memory from a raw pointer",
                          self.invoke("check", main, status=1))

    def test_host_object(self):
        """Host objects are position-independent, so a shared library can hold them."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "lib.alloy").write_text(
                "#shared calls: u32 = 0;\nLIMITS: [3]u32 = [10, 100, 1000];\n"
                "clamp :: (value: u32, limit: u32) -> u32 { if (value > limit) { return limit; } return value; }\n"
                "twice :: (value: u32, limit: u32) -> u32 { return clamp(value * 2, limit); }\n"
                "STEPS: [2]*(u32, u32) -> u32 = [&clamp, &twice];\n"
                "#export add_reading :: (value: u32, level: u32) -> u32 { atomic_add(calls, 1); return clamp(value, LIMITS[level]); }\n"
                "#export call_count :: () -> u32 { return atomic_load(calls); }\n"
                "#export step :: (index: u32) -> *(u32, u32) -> u32 { return STEPS[index]; }\n")
            (root / "use.c").write_text(
                "#include <stdint.h>\nuint32_t add_reading(uint32_t, uint32_t);\nuint32_t call_count(void);\n"
                "typedef uint32_t (*step_t)(uint32_t, uint32_t);\nstep_t step(uint32_t);\n"
                "int main(void) {\n  if (add_reading(5, 0) != 5 || add_reading(500, 1) != 100) return 1;\n"
                "  if (call_count() != 2) return 2;\n  return step(1)(30, 50) == 50 && step(0)(30, 50) == 30 ? 0 : 3;\n}\n")
            for options in ([], ["-O2"], ["-g"], [f"--cache-dir={root / 'cache'}"]):
                with self.subTest(options=options):
                    obj = root / "lib.o"
                    self.invoke("object", *options, root / "lib.alloy", obj)
                    program = root / "use"
                    if windows:
                        # A COFF object for x86-64, which a program links as it is.
                        self.assertEqual(obj.read_bytes()[:2], b"\x64\x86")
                        subprocess.run(["clang", root / "use.c", obj, "-o", program], check=True, timeout=30)
                    else:
                        self.assertEqual(obj.read_bytes()[16:18], b"\x01\x00")  # ET_REL
                        library = root / "libreading.so"
                        subprocess.run(["clang", "-shared", obj, "-o", library], check=True, timeout=30)
                        subprocess.run(["clang", root / "use.c", library, "-Wl,-rpath," + tmp, "-o", program],
                                       check=True, timeout=30)
                    self.assertEqual(subprocess.run([program], timeout=5).returncode, 0)
            # Also a program of its own, whose main C calls.
            (root / "main.alloy").write_text("main :: () -> i32 { return 3; }\n")
            self.invoke("object", root / "main.alloy", root / "main.o")
            subprocess.run(["clang", root / "main.o", "-o", root / "main"], check=True, timeout=30)
            self.assertEqual(subprocess.run([root / "main"], timeout=5).returncode, 3)

    def test_imports(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            main = root / "main.alloy"
            lib = root / "module.alloy"
            main.write_text('#import "module.alloy"; #import "./module.alloy";')
            lib.write_text('#test once :: () { #assert(true); }')
            self.assertEqual(self.invoke("test", main).count("PASS once"), 1)
            lib.write_text('#import "main.alloy";')
            self.assertIn("cyclic import", self.invoke("check", main, status=1))
            lib.write_text("bad :: () { missing; }")
            self.assertIn("module.alloy:1:", self.invoke("check", main, status=1))
            main.write_text('#c_import "api.h"; f :: () { bump(1); }')
            header = root / "api.h"
            header.write_text("int bump(int);")
            self.assertIn("requires #unsafe", self.invoke("check", main, status=1))
            header.write_text("int bump(int, ...);")
            self.assertIn("C function bump cannot be imported: it is variadic", self.invoke("check", main, status=1))
            header.write_text("void bump(int *p);")
            main.write_text('#c_import "api.h"; f :: () { x:=1; #unsafe bump(&x); }')
            self.assertIn("expected *mut", self.invoke("check", main, status=1))
            # Headers that come with Clang, for every target.
            header.write_text("#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n"
                              "bool known(uint8_t id, size_t size);")
            main.write_text('#c_import "api.h"; f :: () -> bool { return #unsafe known(1, 2); }')
            for target in ([], ["--target=thumbv8m.main-none-eabi"], ["--target=riscv32-unknown-elf"]):
                subprocess.run([compiler, "check", *target, main], check=True, timeout=10)
            # Pointers to functions, as C declares callbacks.
            header.write_text("#include <stdint.h>\ntypedef void (*task_t)(void *);\n"
                              "int start(task_t run, int32_t (*const *table)(const int32_t *));\n")
            main.write_text('#c_import "api.h";\nrun :: (_a: *mut void) {}\nget :: (p: *i32) -> i32 { return #unsafe *p; }\n'
                            'TABLE: [1]*(*i32) -> i32 = [&get];\n'
                            'f :: () -> i32 { return #unsafe start(&run, &TABLE[0]); }')
            ir = self.invoke("ir", main)
            self.assertIn("[1 x ptr] [ptr @get]", ir)
            self.assertIn("@start(ptr @run, ptr @alloy.data.TABLE)", ir)
            main.write_text('#c_import "api.h";\nrun :: (_a: *void) {}\nf :: () { _ := #unsafe start(&run, null); }')
            self.assertIn("expected *(*mut void), found *(*void)", self.invoke("check", main, status=1))
            # Only a use of what cannot be imported is an error.
            header.write_text("void log(int (*print)(const char *, ...));\nvoid start(void);")
            main.write_text('#c_import "api.h";\nf :: () { #unsafe start(); }')
            self.invoke("check", main)
            main.write_text('#c_import "api.h";\nf :: () { #unsafe log(null); }')
            self.assertIn("C function log cannot be imported: parameter 1 points to a variadic function",
                          self.invoke("check", main, status=1))

    def test_system_headers(self):
        """A header without declarations brings in those of the system headers that it includes."""
        use = '#c_import "api.h";\nmain :: () -> i32 { text: [5]i8 = [70, 111, 117, 114, 0]; return narrow(i32, #unsafe strlen(&text[0])) + #unsafe abs(-3); }'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            main, header, out = root / "main.alloy", root / "api.h", root / "main"

            def run(source, status):
                main.write_text(source)
                self.invoke("build", main, out)
                self.assertEqual(subprocess.run([out], timeout=5).returncode, status)
            header.write_text("#pragma once\n#define MODE 1\n#include <stdlib.h>\n#include <string.h>\n")
            run(use, 7)
            # Two such headers, and declarations in Alloy that come first.
            (root / "more.h").write_text("#include <string.h>\n")
            run('#c_import "more.h";\n' + use, 7)
            run('#foreign "C" { abs :: (x: i32) -> i32; }\n' + use, 7)
            run("abs :: (x: i32) -> i32 { return x; }\n" + use.replace("#unsafe abs", "abs"), 1)
            run('#c_import "api.h";\nstrlen :: struct { a: i32; }\nmut atoi: i32 = 2;\n'
                "main :: () -> i32 { abs := strlen.{3}; return abs.a + #unsafe atoi; }", 5)
            main.write_text(use + "\n#test atoi :: () { #assert(true); }")
            self.assertIn("PASS atoi", self.invoke("test", main))
            run("#generic(T: type) same :: (x: T) -> T { return x; }\n#insert same(i32) as abs;\n" + use.replace("#unsafe abs", "abs"), 1)
            # A module has its own names too.
            (root / "part.alloy").write_text('#c_import "api.h";\nabs :: (x: i32) -> i32 { return x + 1; }\n'
                                             "far :: (x: i32) -> i32 { return abs(x); }")
            main.write_text("#import part;\n" + use.replace("abs(-3)", "abs(-3) + part.far(1)"))
            self.invoke("object", root / "part.alloy", root / "part.o")
            self.invoke("build", main, out, root / "part.o")
            self.assertEqual(subprocess.run([out], timeout=5).returncode, 9)
            # What is exported still has to match, and is compared once.
            main.write_text('#c_import "more.h";\n' + use + "\n#export abs :: (x: i16) -> i32 { return 0; }")
            error = self.invoke("check", main, status=1)
            self.assertEqual(error.count("parameter 1 of abs is i16, but in its C prototype i32"), 1)
            # A header with declarations only gives those, and only system headers count.
            header.write_text("#include <string.h>\nint own(void);\n")
            (root / "more.h").write_text('#include "api.h"\n')
            for name, text in (("api.h", "strlen"), ("more.h", "own")):
                main.write_text(f'#c_import "{name}";\nf :: () {{ #unsafe {text}(null); }}')
                self.assertIn(f"unknown function '{text}'", self.invoke("check", main, status=1))
            header.write_text("#include <string.h>\n#define DECLARE int own(void);\nDECLARE\n")
            main.write_text('#c_import "api.h";\nf :: () { #unsafe strlen(null); }')
            self.assertIn("unknown function 'strlen'", self.invoke("check", main, status=1))
            # The same for a target, with a header that says that it belongs to the system.
            (root / "sys.h").write_text(
                "#pragma GCC system_header\n#include <stddef.h>\nint renamed(int);\nstruct tm { int hour; };\nstruct value;\n"
                "int timer(const struct tm *t, size_t n);\nint get(struct value *v);\nint print(const char *f, ...);\n"
                'int renamed(int x) __asm__("renamed_v2");\n')
            header.write_text('#define MODE 1\n#include "sys.h"\n')
            for target in ("thumbv6m-none-eabi", "thumbv8m.main-none-eabi", "riscv32-unknown-elf"):
                main.write_text('#c_import "api.h";\nf :: () -> i32 { t := tm.{3}; return #unsafe timer(&t, 1) + #unsafe renamed(2); }')
                ir = self.invoke("ir", "--target=" + target, main)
                self.assertIn("call i32 @timer(", ir)
                self.assertIn("call i32 @renamed_v2(i32 2)", ir)
                self.assertNotIn("@renamed(", ir)
            for source, error in (
                    ("tm :: struct { a: u8; }", "duplicate declaration of 'tm'"),
                    ("f :: () { #unsafe get(null); }", "C function get cannot be imported, since struct value cannot: it has no definition here"),
                    ("#export print :: (_f: *i8) -> i32 { return 0; }", "cannot check print against its C prototype")):
                with self.subTest(source=source):
                    main.write_text('#c_import "api.h";\n' + source)
                    self.assertIn(error, self.invoke("check", main, status=1))
            main.write_text('#c_import "api.h";\nprint :: (x: i32) -> i32 { return x; }\n'
                            '#foreign "C" { get :: (v: *mut void) -> i32; }\nf :: () -> i32 { return print(1) + #unsafe get(null); }')
            self.invoke("check", main)

    def test_standard_library(self):
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.alloy"
            main.write_text('#import "@std/vector.alloy";\n#insert vector_new(u32, 2) as new_pair;\n'
                            '#test pushes :: () { mut v := new_pair(); _ := vector_push(&mut v, 1); '
                            '#assert(vector_len(&v) == 1); }\n')
            self.assertIn("1 passed", self.invoke("test", main))
            for path, message in (("../build.alloy", "leaves the standard library"),
                                  ("missing.alloy", "cannot read import @std/missing.alloy")):
                main.write_text(f'#import "@std/{path}";\n')
                self.assertIn(message, self.invoke("check", main, status=1))
            # An installed compiler reads the library installed beside it.
            installed = Path(tmp) / "prefix"
            (installed / "bin").mkdir(parents=True)
            (installed / "share/alloy/std").mkdir(parents=True)
            copy = installed / "bin/alloyc"
            copy.write_bytes(Path(compiler).read_bytes())
            copy.chmod(0o755)
            (installed / "share/alloy/std/only.alloy").write_text("ONLY :: 1;\n")
            main.write_text('#import "@std/only.alloy";\n#assert(ONLY == 1);\n')
            subprocess.run([copy, "check", main], check=True, timeout=15)
            self.assertIn("cannot read import", self.invoke("check", main, status=1))

    def test_opaque(self):
        library = """
#opaque Token :: struct { id: u32; }
#opaque #reflect Both :: struct { id: u32; }
Plain :: struct { id: u32; }
make :: () -> Token { return Token.{7}; }
both :: () -> Both { return Both.{8}; }
read :: (t: &Token) -> u32 { return t.id; }
set :: (t: &mut Token, v: u32) { t.id = v; }
take :: (t: Token) -> u32 { return t.id; }
#generic(T: type) peek :: (t: &T) -> u32 { return t.id; }
#generic(T: type) zero :: () -> T { return T.{0}; }
#generic(T: type) #opaque Cell :: struct { item: T; }
#insert Cell(u32) as Word;
word :: () -> Word { return Word.{3}; }
#run { #insert "extra :: () -> Token { return Token.{9}; }"; }
#meta build :: () { return syntax("g :: () -> Token { return Token.{1}; }"); }
#test inside :: () { t := Token.{4}; #assert(t.id == 4); }
"""
        error = "is opaque outside its module"
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.alloy"
            (Path(tmp) / "lib.alloy").write_text(library)
            def run(source, mode="check", status=0):
                main.write_text('#import "lib.alloy";\n' + source)
                return self.invoke(mode, main, status=status)
            out = run("""
#insert peek(Token) as peek_token;
#insert zero(Token) as zero_token;
Holder :: struct { token: Token; n: u32; }
#reflect Open :: struct { id: u32; }
#assert(size_of(Token) == 4);
#test outside :: () {
    mut t := make();
    set(&mut t, 5);
    #assert(read(&t) == 5 && peek_token(&t) == 5);
    h := Holder.{t, 2};
    #assert(h.n == 2 && read(&h.token) == 5);
    t = extra();
    #assert(take(t) == 9 && take(zero_token()) == 0);
    p := Plain.{1};
    #assert(p.id == 1);
    many := [make(), make()];
    #assert(read(&many[1]) == 7);
}""", "test")
            self.assertIn("2 passed, 0 failed", out)
            for source in [
                "f :: () { t := Token.{1}; }",
                "f :: () { #unsafe { t := Token.{1}; } }",
                "f :: (t: Token) -> u32 { return t.id; }",
                "f :: (t: &Token) -> u32 { return t.id; }",
                "f :: (t: *Token) -> u32 { return #unsafe (*t).id; }",
                "f :: (t: &mut Token) { t.id = 1; }",
                "f :: (t: Token) { p := &t.id; }",
                "f :: (t: []Token) -> u32 { return t[0].id; }",
                "f :: (t: #soa [2]Token) -> u32 { return t[0].id; }",
                "H :: struct { t: Token; } f :: (h: H) -> u32 { return h.t.id; }",
                "H :: struct { t: Token; } f :: () { h := H.{Token.{1}}; }",
                "f :: () -> Option(Token) { return .Some(Token.{1}); }",
                "f :: (t: Token) -> u32 { return t.missing; }",
                "f :: (b: Both) -> u32 { return b.id; }",
                "f :: (b: &Both) { mut n: u32 = 0; #for x in type_info(Both).fields { n += b.[x]; } }",
                "#generic(T: type) mine :: () -> T { return T.{0}; } #insert mine(Token) as forge;",
                "#insert Cell(u16) as Half; f :: () { h := Half.{1}; }",
                "f :: (w: Word) -> u32 { return w.item; }",
                '#run { #insert "f :: () { t := Token.{1}; }"; }',
                "#run { #insert build(); }",
                "#test f :: () { t := Token.{1}; }",
            ]:
                with self.subTest(source=source):
                    self.assertIn(error, run(source, status=1))
            # Importing in the other direction gives the library no access.
            (Path(tmp) / "low.alloy").write_text("#opaque Low :: struct { id: u32; } low :: () -> Low { return Low.{1}; }")
            (Path(tmp) / "lib.alloy").write_text('#import "low.alloy"; bad :: () { x := Low.{1}; }')
            self.assertIn(error, run("", status=1))
            (Path(tmp) / "lib.alloy").write_text("")
            for source, message in [
                ("#opaque f :: () {}", "#opaque requires a struct"),
                ("#opaque E :: enum { a }", "#opaque requires a struct"),
                ("#opaque #opaque S :: struct { a: u32; }", "duplicate #opaque"),
                ("#reflect x := 1;", "#reflect requires a struct"),
            ]:
                with self.subTest(source=source):
                    self.assertIn(message, run(source, status=1))

    def test_opaque_example(self):
        main = example.parent / "opaque/main.alloy"
        self.assertIn("PASS receive", self.invoke("test", main))


if __name__ == "__main__":
    unittest.main()
