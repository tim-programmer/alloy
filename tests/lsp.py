"""Drive the stdio server with unsaved buffers and UTF-16 coordinates."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

server = subprocess.Popen([sys.argv[1], "lsp", "--target=thumbv8m.main-none-eabi", "-D", "LEVEL=3"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE)


def encode(**msg):
    data = json.dumps(dict(jsonrpc="2.0", **msg)).encode()
    return f"Content-Length: {len(data)}\r\n\r\n".encode() + data


def receive():
    line = server.stdout.readline()
    assert line.startswith(b"Content-Length:"), line
    length = int(line.split(b":")[1])
    assert server.stdout.readline() == b"\r\n"
    return json.loads(server.stdout.read(length))


def send(method, params, request=False, fails=False):
    msg = dict(method=method, params=params)
    if request:
        msg["id"] = "r1"
    server.stdin.write(encode(**msg))
    server.stdin.flush()
    if method in ("exit", "initialized"):
        return
    result = receive()
    if request:
        assert result["id"] == "r1", result
        if fails:
            return result["error"]["message"]
        return result["result"]
    assert result["method"] == "textDocument/publishDiagnostics"
    return result["params"]["diagnostics"]


try:
    with tempfile.TemporaryDirectory(prefix="alloy lsp ") as tmp:
        # The server names files by their real path.
        tmp = str(Path(tmp).resolve())
        caps = send("initialize", {"workspaceFolders": [{"uri": Path(tmp).as_uri(), "name": "t"}]}, True)["capabilities"]
        assert caps["textDocumentSync"] == 1
        send("initialized", {})
        lib = Path(tmp) / "lib.alloy"
        lib.write_text("broken")
        assert not send("textDocument/didOpen", {"textDocument": {
            "uri": lib.as_uri(), "text": "inc :: (a: i32) -> i32 { return a+1; }"}})
        doc = {"uri": (Path(tmp) / "app.alloy").as_uri()}
        src = '#import "lib.alloy";\nmain :: () -> i32 {\n    /* 🚀 */ x := inc(1);\n    return x;\n}'
        def query(kind, line=2, character=18):
            return send("textDocument/" + kind, dict(textDocument=doc,
                        position=dict(line=line, character=character)), True)
        def change(text):
            return send("textDocument/didChange", dict(textDocument=doc,
                        contentChanges=[dict(text=text)]))
        assert not send("textDocument/didOpen", {"textDocument": {**doc, "text": src}})
        assert query("definition")["uri"] == lib.as_uri()
        assert "inc :: (a: i32)" in query("hover")["contents"]["value"]
        assert query("definition", 3, 11)["range"]["start"] == {"line": 2, "character": 13}
        assert "i32" in query("hover", 3, 11)["contents"]["value"]
        assert [i["name"] for i in query("documentSymbol")] == ["main"]
        assert {"inc", "x", "mut"} <= {item["label"] for item in query("completion", 3, 11)}
        errors = change(src.replace("inc(1)", "bad"))
        assert errors[0]["range"]["start"] == {"line": 2, "character": 18}, errors
        assert change("main :: () { x := ")
        assert query("completion", 0, 17)
        assert not change(src)
        assert not change("#trait Port { read :: (x:&Self) -> u32; }")
        assert "Port" in {i["name"] for i in query("documentSymbol")}
        assert "Port" in {i["label"] for i in query("completion", 0, 4)}

        # A bar marks the cursor.
        def at(kind, text, clean=True):
            before, after = text.split("|")
            errors = [e for e in change(before + after) if e["severity"] == 1]
            assert clean is None or (not errors) == clean, errors
            return query(kind, before.count("\n"), len(before) - before.rfind("\n") - 1)
        def labels(text, clean=False):
            return [i["label"] for i in at("completion", text, clean)]
        types = """Point :: struct { x: i32; y: &u8; }
Line :: struct { from: i32; ends: [2]i32; }
Color :: enum u8 { Red, Green = 4 }
Event :: union { Key(u8), Quit }
#opaque Sealed :: struct { inner: u8; }
#trait Port { read :: (p: &Self) -> u32; }
"""
        def body(code):
            return types + "f :: (p: &Point, l: Line, c: Color, e: Event, o: &dyn Port) {\n" + code + "\n}\n"
        for dot in ("a := p.|;", "a := p.|", "a := p.|\n b := 1;", "if (p.|) { }", "if (p.|",
                    "a := l.from + p.|", "a := p.x|;", "g(l.ends[0], p.|", "#unsafe { a := p.| }"):
            assert labels(body(dot), None) == ["x", "y"], dot
        # Errors elsewhere in the file do not matter.
        assert labels(body("a := p.|") + "g :: () { return 1 1; }") == ["x", "y"]
        assert [i["detail"] for i in at("completion", body("a := p.|;"), False)] == ["x: i32", "y: &u8"]
        assert [i["label"] for i in at("completion", "f :: (w: u32) { _ := w.|; }", False)] == ["u8", "u16", "bit", "bits"]
        assert labels(body("a := l.ends.|;")) == ["len"]
        assert labels(body("a := Color.|;")) == ["Red", "Green"]
        assert labels(body("a := Event.|;")) == ["Key", "Quit"]
        assert labels(body("a := o.|;")) == ["read"]
        assert labels(body("match (e) { .| }")) == ["Key", "Quit"]
        assert labels(types + "f :: () -> Color { return .|; }") == ["Red", "Green"]
        assert set(labels(types + "f :: () -> Option(u8) { return .|; }")) == {"None", "Some"}
        assert labels(types + "f :: (s: Sealed) -> u8 { return s.|; }") == ["inner"]
        assert labels(body("a := missing.|;")) == []
        # A range and a decimal point are not member access.
        assert "p" in labels(body("for (i in 0..|) { }"))
        assert not change(types)
        assert not send("textDocument/didChange", dict(textDocument={"uri": lib.as_uri()}, contentChanges=[dict(text=types)]))
        assert labels('#import "lib.alloy";\nf :: (s: &Sealed) -> u8 { return s.|; }') == []

        def target(text, clean=True):
            found = at("definition", text, clean)["range"]["start"]
            return found["line"], found["character"]
        use = body("a := p.x; b := Color.Green; h := o.read(); match (e) { .Key(k) => { }, .Quit => { } }")
        assert target(use.replace("p.x", "p.x|")) == (0, 18)
        assert target(use.replace("Color.Green", "Color.|Green")) == (2, 24)
        assert target(use.replace("Color.Green", "Co|lor.Green")) == (2, 0)
        assert target(use.replace("o.read", "o.re|ad")) == (5, 14)
        assert target(use.replace("=> { } }", "=> { } }").replace(".Key(k)", ".Ke|y(k)")) == (3, 17)
        assert target(use.replace("l: Line", "l: Li|ne")) == (1, 0)
        assert "x: i32" == at("hover", use.replace("p.x", "p.x|"))["contents"]["value"]
        assert "Green = 4" == at("hover", use.replace(".Green", ".Green|"))["contents"]["value"]
        assert "p: &Point" == at("hover", use.replace("p: &P", "p|: &P"))["contents"]["value"]
        generic = """#generic(T: type) Pair :: struct { first: T; second: T; }
#generic(T: type) front :: (p: &Pair(T)) -> T { return p.first; }
g :: () -> u8 { q := Pair(u8).{1, 2}; return front(&q) + q.second; }
"""
        assert target(generic.replace("p.first", "p.first|")) == (0, 35)
        assert target(generic.replace("q.second", "q.|second")) == (0, 45)
        assert target(generic.replace("front(&", "fro|nt(&")) == (1, 18)
        assert target(generic.replace(":= Pair", ":= Pa|ir")) == (0, 18)
        assert labels(generic.replace("q.second", "q.|")) == ["first", "second"]
        # Generic code without an instance only has its declarations to go by.
        library = """#trait Source { type Item; poll :: (s: &mut Self) -> u32; twice :: (s: &mut Self) -> u32 { return Self.poll(s); } }
Inner :: struct { deep: u32; }
#generic(T: type, N: usize) Ring :: struct { slots: [N]Option(T); inner: Inner; }
#generic(T: type, N: usize) ring_size :: (ring: &Ring(T, N)) -> usize { return ring.slots.len; }
#generic(S: Source) pull :: (from: &mut S) -> u32 { return S.poll(from); }
#generic(T: type, N: usize) deepest :: (ring: &Ring(T, N)) -> u32 { inner := ring.inner; return inner.deep; }
"""
        assert target(library.replace("ring.slots", "ring.slo|ts")) == (2, 45)
        assert target(library.replace("return ring", "return ri|ng")) == (3, 42)
        assert target(library.replace("inner.deep", "inner.de|ep")) == (1, 18)
        assert target(library.replace("return S.poll", "return S.po|ll")) == (0, 27)
        assert target(library.replace("Self.poll", "Self.po|ll")) == (0, 27)
        assert target(library.replace("&mut S)", "&mut S|)")) == (4, 9)
        assert target(library.replace("(S: Source", "(S: Sou|rce")) == (0, 7)
        assert labels(library.replace("ring.slots.len", "ring.|")) == ["slots", "inner"]
        assert labels(library.replace("slots.len", "slots.|")) == ["len"]
        assert labels(library.replace("return S.poll", "return S.|")) == ["poll", "twice"]
        assert {"Ring", "ring_size", "pull"} <= {i["name"] for i in query("documentSymbol")}
        assert at("hover", "f :: (a: [2]u8) -> usize { return a.le|n; }") is None
        # An analysis is kept, but not past a change of a file it read.
        disk, data = Path(tmp) / "disk.alloy", Path(tmp) / "name.txt"
        disk.write_text("value :: () -> u8 { return 1; }")
        data.write_text("first")
        (Path(tmp) / "app.alloy").touch()
        uses = '#import "disk.alloy";\n#run { #insert read_file("name.txt") + " :: 1;"; }\nf :: () -> u8 { return val|ue(); }'
        assert "u8" in at("hover", uses)["contents"]["value"]
        time.sleep(0.05)
        assert "u8" in query("hover", 2, 25)["contents"]["value"]
        assert "first" in {i["label"] for i in query("completion", 2, 16)}
        disk.write_text("value :: () -> u16 { return 1; }")
        assert "u16" in query("hover", 2, 25)["contents"]["value"]
        data.write_text("other")
        assert "other" in {i["label"] for i in query("completion", 2, 16)}
        assert not send("textDocument/didOpen", {"textDocument": {
            "uri": disk.as_uri(), "text": "value :: () -> i8 { return 1; }"}})
        assert "i8" in query("hover", 2, 25)["contents"]["value"]
        assert not send("textDocument/didClose", {"textDocument": {"uri": disk.as_uri()}})
        assert "u16" in query("hover", 2, 25)["contents"]["value"]
        # Only the last of several waiting edits is analyzed.
        server.stdin.write(b"".join(encode(method="textDocument/didChange", params=dict(
            textDocument=doc, contentChanges=[dict(text=t)])) for t in ("a", "b", types)))
        server.stdin.flush()
        assert receive()["params"]["diagnostics"] == []
        assert "Point" in {i["name"] for i in query("documentSymbol")}

        # Names stay known while some statement has a syntax error.
        broken = "Point :: struct { x: i32; }\nf :: (p: &Point) -> i32 { a := ; return p.x|; }"
        assert target(broken, False) == (0, 18)
        assert "f" in {i["name"] for i in query("documentSymbol")}

        def places(found):
            return sorted((r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in found)
        assert places(at("references", generic.replace("first;", "fir|st;", 1))) == [(0, 35), (1, 57)]
        # The inner `a` is another variable.
        assert places(at("references", "f :: (a: i32) -> i32 { b := a|; if (true) { a := 2; _ := a; } return b + a; }")) == [
            (0, 6), (0, 28), (0, 72)]
        shared = Path(tmp) / "shared.alloy"
        user = Path(tmp) / "nested" / "user.alloy"
        user.parent.mkdir()
        shared.write_text("Size :: struct { width: u32; }\narea :: (s: &Size) -> u32 { return s.width; }\n")
        user.write_text('#import "../shared.alloy";\nwidth :: 3;\ng :: () -> u32 { s := Size.{2}; return area(&s) + s.width; }\n')
        uses = '#import "shared.alloy";\nh :: (s: Size) -> u32 { return s.wid|th + area(&s); }'
        found = {}
        for r in at("references", uses):
            found.setdefault(r["uri"], []).append(r)
        assert {k: places(v) for k, v in found.items()} == {
            doc["uri"]: [(1, 33)], shared.as_uri(): [(0, 17), (1, 37)], user.as_uri(): [(2, 52)]}

        def rename(text, name):
            before, after = text.split("|")
            change(before + after)
            return dict(textDocument=doc, newName=name, position=dict(
                line=before.count("\n"), character=len(before) - before.rfind("\n") - 1))
        edits = send("textDocument/rename", rename(uses, "across"), True)["changes"]
        assert {k: places(v) for k, v in edits.items()} == {k: places(v) for k, v in found.items()}
        assert all(e["newText"] == "across" for v in edits.values() for e in v)
        def refused(text, name):
            return send("textDocument/rename", rename(text, name), True, True)
        assert "not an identifier" in refused(uses, "while")
        # Another file already has a declaration with this name.
        assert "error in user.alloy" in refused(uses.replace("wid|th", "width").replace("area(", "ar|ea("), "width")
        assert "b" in refused("f :: (a|: i32) -> i32 { b := 1; return a + b; }", "b")
        assert "something else" in refused("f :: (a: i32) -> i32 { if (true) { b| := 1; _ := a + b; } return a; }", "a")
        assert "C function" in refused('#foreign "C" { putc| :: (c: i32); }', "x")
        assert "entry point" in refused("main| :: () { }", "x")
        # Taking the address of a function is a use of its name.
        callback = ("twice :: (x: u32) -> u32 { return x; }\nP: *(u32) -> u32 : &twi|ce;\n"
                    "f :: () { p: *(u32) -> u32 = &twice; }")
        edits = send("textDocument/rename", rename(callback, "double"), True)["changes"]
        assert places(edits[doc["uri"]]) == [(0, 0), (1, 20), (2, 30)], edits
        assert target(callback) == (0, 0)
        assert "*(u32) -> u32" in at("hover", callback.replace("&twi|ce", "&twice").replace("p:", "p|:"))["contents"]["value"]
        # Files that import the name follow, but not the names they give it.
        (Path(tmp) / "tide.alloy").write_text("LEVEL: i32 : 9;\nhigh :: () -> i32 { return LEVEL; }\n")
        moon = Path(tmp) / "moon.alloy"
        moon.write_text("#import tide; #import tide.LEVEL; #import tide.LEVEL as TOP;\n"
                        "f :: () -> i32 { return tide.LEVEL + LEVEL + TOP; }\n")
        tide = dict(uri=(Path(tmp) / "tide.alloy").as_uri())
        text = (Path(tmp) / "tide.alloy").read_text()
        assert send("textDocument/didOpen", {"textDocument": dict(tide, text=text)}) == []
        edits = send("textDocument/rename", dict(textDocument=tide, newName="MARK", position=dict(line=0, character=1)), True)["changes"]
        assert {k: places(v) for k, v in edits.items()} == {
            tide["uri"]: [(0, 0), (1, 27)], moon.as_uri(): [(0, 27), (0, 47), (1, 29), (1, 37)]}, edits
        # Branches that this build drops have names, but no errors and nothing to rename.
        branches = "f :: (a: i32) -> i32 { #if (%s) { b := a; return b; } else { b := a.x; return nope(b); } }"
        assert change(branches % "true") == []
        assert len(change(branches % "false")) == 2
        assert target((branches % "true").replace("nope(b)", "nope(|b)")) == (0, (branches % "true").index("b := a.x"))
        edits = send("textDocument/rename", rename((branches % "true").replace("f :: (a:", "f :: (a|:"), "c"), True)["changes"]
        assert places(edits[doc["uri"]]) == [(0, 6), (0, 41), (0, 68)], edits
        # Each build has its own `b`, also after the #if.
        assert "in every build" in refused((branches % "true").replace("b := a;", "b| := a;"), "c")
        edits = send("textDocument/rename", rename("f :: (a|: i32) -> i32 { #if (true) { return a; } else { return 1; } }", "c"), True)["changes"]
        assert places(edits[doc["uri"]]) == [(0, 6), (0, 43)], edits
        # A generator may look names up by their text.
        assert "cannot tell" in refused('Old| :: struct { x: u8; }\n#run { _ := type_info(decl("Old")); }', "New")
        assert "cannot tell" in refused("Old| :: struct { x: u8; }\nf :: () { a := ; b := Old.{1} 2; }", "New")
        assert "generated" in refused('#run { #insert "made :: 1;"; }\nf :: () -> i32 { return ma|de; }', "x")
        assert target('#run { #insert "made :: 1;"; }\nf :: () -> i32 { return ma|de; }') == (0, 7)

        def signature(text):
            help = at("signatureHelp", text, None)
            return help and (help["signatures"][0]["label"], [help["signatures"][0]["label"][a:b] for a, b in (
                p["label"] for p in help["signatures"][0]["parameters"])], help["activeParameter"])
        add = "add :: (a: [2]u8,\n   b: &u8) -> u8 { return a[0]; }\n"
        expected = "add :: (a: [2]u8, b: &u8) -> u8", ["a: [2]u8", "b: &u8"]
        assert signature(add + "f :: () { x := add(|") == (*expected, 0)
        assert signature(add + "f :: () { x := add([1, 2], |); }") == (*expected, 1)
        assert signature(add + "f :: () { x := add([1, |2]); }") == (*expected, 0)
        assert signature(add + "f :: () { if (|) { } }") is None
        assert signature(add + "f :: () { add([1, 2], &x); |}") is None
        assert signature(body("a := o.read(|)"))[:2] == ("read :: (p: &Self) -> u32", ["p: &Self"])
        assert signature(body("a := Event.Key(|)"))[:2] == ("Key(u8)", ["u8"])

        legend = caps["semanticTokensProvider"]["legend"]
        def tokens(text):
            change(text)
            data = send("textDocument/semanticTokens/full", {"textDocument": doc}, True)["data"]
            line = column = 0
            for i in range(0, len(data), 5):
                down, right, size, kind, bits = data[i:i + 5]
                line, column = line + down, right if down else column + right
                yield (text.split("\n")[line][column:column + size], legend["tokenTypes"][kind],
                       [m for b, m in enumerate(legend["tokenModifiers"]) if bits >> b & 1])
        assert list(tokens("P :: struct { x: i32; }\nf :: (p: P, mut n: u8) {\n  mut y := p.x; f(p, n); }")) == [
            ("P", "struct", ["declaration"]), ("x", "property", ["declaration"]),
            ("f", "function", ["declaration"]), ("p", "parameter", ["declaration", "readonly"]), ("P", "struct", []),
            ("n", "parameter", ["declaration"]), ("y", "variable", ["declaration"]), ("p", "parameter", ["readonly"]),
            ("x", "property", []), ("f", "function", []), ("p", "parameter", ["readonly"]), ("n", "parameter", [])]
        assert query("completion", 0, 0) and at("completion", "// see a.|\nf :: () { }") == []

        # An error covers the text it is about, up to the end of the line.
        def marked(text):
            out = []
            for e in change(text):
                start, end = e["range"]["start"], e["range"]["end"]
                assert start["line"] == end["line"]
                line = text.split("\n")[start["line"]].encode("utf-16-le")
                out.append(line[start["character"] * 2:end["character"] * 2].decode("utf-16-le"))
            return out
        assert marked("f :: () -> u8 { /* 🚀 */ return missing + 1; }") == ["missing"]
        assert marked("f :: () -> u8 {\n    return g(1,\n        2);\n}\ng :: (a: u8) -> u8 { return a; }") == ["g(1,"]
        assert marked("f :: () { a := 1 2; }") == ["2"]
        assert marked("f :: () { ") == [""]
        assert marked('#run { #warning("careful"); }') == ["#warning"]
        shared.write_text("area :: () -> u32 { return missing; }")
        assert marked('f :: () { }\n#import "shared.alloy";') == ['#import "shared.alloy";']
        assert marked('f :: () { }\n#run { #insert "a :: () { b(); }"; }') == [
            '#insert "a :: () { b(); }"; }', "#insert"]
        # Names of a module that is imported by name.
        waves = Path(tmp) / "waves.alloy"
        waves.write_text("LIMIT: i32 : 9;\nPoint :: struct { x: i32; }\n#export sum :: (p: &Point) -> i32 { return p.x; }\n")
        named = "#import waves; #import waves.LIMIT as TOP;\nf :: (p: &waves.Point) -> i32 { return waves.sum(p) + waves.LIMIT + TOP; }\ng :: () -> i32 { return f(&P); } P: waves.Point = waves.Point.{1};"
        assert change(named) == []
        for where, line in (("waves.LI|MIT +", 0), ("&waves.Po|int", 1), ("waves.s|um", 2), ("waves.LIM|IT as", 0), ("+ TO|P", 0)):
            spot = at("definition", named.replace(where.replace("|", ""), where, 1))
            assert spot["uri"] == waves.as_uri() and spot["range"]["start"]["line"] == line, (where, spot)
        assert "LIMIT: i32" in at("hover", named.replace("waves.LIMIT +", "waves.LIM|IT +"))["contents"]["value"]
        assert sorted(labels("#import waves;\nf :: () -> i32 { return waves.|; }")) == ["LIMIT", "Point", "sum"]
        assert marked("#import waves;\nf :: () -> i32 { return waves.missing; }") == ["waves.missing"]
        assert marked("#import waves.missing;") == ["missing"]
        # Headers see the options of the command line.
        (Path(tmp) / "api.h").write_text("struct state { int values[LEVEL]; };\n")
        macro = '#c_import "api.h";\n#run { #assert(c_macro("LEVEL") == 3); }\n#export LEVEL :: %d;\nf :: (s: &state) { s.| }'
        assert at("completion", macro % 3, False)[0]["label"] == "values"
        assert change((macro % 3).replace("s.|", "")) == []
        assert "its C macro is 3" in change((macro % 4).replace("s.|", ""))[0]["message"]
        assert not send("textDocument/didClose", {"textDocument": doc})
    send("shutdown", {}, True)
    send("exit", {})
    assert server.wait(timeout=5) == 0
finally:
    server.kill()
    server.wait()
