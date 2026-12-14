"""Drive the stdio server with unsaved buffers and UTF-16 coordinates."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

server = subprocess.Popen([sys.argv[1], "lsp", "--target=thumbv8m.main-none-eabi"],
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


def send(method, params, request=False):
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
        return result["result"]
    assert result["method"] == "textDocument/publishDiagnostics"
    return result["params"]["diagnostics"]


try:
    caps = send("initialize", {}, True)["capabilities"]
    assert caps["textDocumentSync"] == 1
    send("initialized", {})
    with tempfile.TemporaryDirectory(prefix="alloy lsp ") as tmp:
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

        def target(text):
            found = at("definition", text)["range"]["start"]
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
        assert not send("textDocument/didClose", {"textDocument": doc})
    send("shutdown", {}, True)
    send("exit", {})
    assert server.wait(timeout=5) == 0
finally:
    server.kill()
    server.wait()
