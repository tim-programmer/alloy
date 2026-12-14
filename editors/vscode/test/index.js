// Runs inside VS Code. See the test script in package.json.
const assert = require("node:assert");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const vscode = require("vscode");

async function until(check) {
    for (let i = 0; i < 100; ++i) {
        const result = await check();
        if (result) return result;
        await new Promise((resolve) => setTimeout(resolve, 100));
    }
    assert.fail(`timed out: ${check}`);
}

exports.run = async () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "alloy-"));
    try {
        const file = path.join(dir, "a.alloy");
        fs.writeFileSync(file, "Point :: struct { x: i32; }\nf :: (p: &Point) -> i32 { return p.y; }\n");
        const compiler = path.resolve(__dirname, "../../../build/alloyc");
        await vscode.workspace.getConfiguration("alloy").update("compiler", compiler, true);
        const document = await vscode.workspace.openTextDocument(file);
        await vscode.window.showTextDocument(document);
        assert.equal(document.languageId, "alloy");
        const [error] = await until(() => {
            const all = vscode.languages.getDiagnostics(document.uri);
            return all.length && all;
        });
        assert.match(error.message, /unknown field 'y'/);
        const at = new vscode.Position(1, 35);
        const list = await vscode.commands.executeCommand("vscode.executeCompletionItemProvider", document.uri, at, ".");
        assert.deepEqual(list.items.map((item) => item.label), ["x"]);
        await vscode.commands.executeCommand("alloy.restart");
        await until(() => vscode.languages.getDiagnostics(document.uri).length);
        console.log("extension test passed");
    } finally {
        fs.rmSync(dir, { recursive: true });
    }
};
