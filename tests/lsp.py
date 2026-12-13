"""Drive the stdio server with unsaved buffers and UTF-16 coordinates."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

server = subprocess.Popen([sys.argv[1], "lsp", "--target=thumbv8m.main-none-eabi"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE)


def send(method, params, request=False):
    msg = dict(jsonrpc="2.0", method=method, params=params)
    if request:
        msg["id"] = "r1"
    data = json.dumps(msg).encode()
    server.stdin.write(f"Content-Length: {len(data)}\r\n\r\n".encode() + data)
    server.stdin.flush()
    if method in ("exit", "initialized"):
        return
    line = server.stdout.readline()
    assert line.startswith(b"Content-Length:"), line
    length = int(line.split(b":")[1])
    assert server.stdout.readline() == b"\r\n"
    result = json.loads(server.stdout.read(length))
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
        assert not send("textDocument/didClose", {"textDocument": doc})
    send("shutdown", {}, True)
    send("exit", {})
    assert server.wait(timeout=5) == 0
finally:
    server.kill()
    server.wait()
