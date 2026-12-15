const vscode = require("vscode");
const { LanguageClient } = require("vscode-languageclient/node");

let client;
// Starting and stopping take time. One runs after the other.
let queue = Promise.resolve();

async function stop() {
    const old = client;
    client = undefined;
    if (old) await old.dispose().catch(() => {});
}

async function start() {
    await stop();
    // The server runs generators found in the project.
    if (!vscode.workspace.isTrusted) return;
    const settings = vscode.workspace.getConfiguration("alloy");
    const folder = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath ?? "";
    const command = settings.get("compiler").replaceAll("${workspaceFolder}", folder);
    const target = settings.get("target");
    const args = ["lsp"];
    if (target !== "host") args.push(`--target=${target}`);
    const cpu = settings.get("cpu");
    if (target !== "host" && cpu) args.push(`--cpu=${cpu}`);
    if (target !== "host" && settings.get("floatAbi") === "hard") args.push("--float-abi=hard");
    args.push(...settings.get("headerOptions").map((option) => option.replaceAll("${workspaceFolder}", folder)));
    const next = new LanguageClient(
        "alloy",
        "Alloy",
        // Without a transport this uses stdio. Asking for it adds --stdio, which
        // alloyc does not know.
        { command, args, options: folder ? { cwd: folder } : {} },
        { documentSelector: [{ scheme: "file", language: "alloy" }] },
    );
    client = next;
    try {
        await next.start();
    } catch (error) {
        client = undefined;
        const open = "Open Settings";
        vscode.window
            .showErrorMessage(`Cannot start the Alloy language server "${command}". ${error.message ?? error}`, open)
            .then((choice) => {
                if (choice === open) vscode.commands.executeCommand("workbench.action.openSettings", "alloy.compiler");
            });
    }
}

function restart() {
    queue = queue.then(start);
    return queue;
}

exports.activate = (context) => {
    context.subscriptions.push(
        vscode.commands.registerCommand("alloy.restart", restart),
        vscode.workspace.onDidGrantWorkspaceTrust(restart),
        vscode.workspace.onDidChangeConfiguration((event) => {
            if (event.affectsConfiguration("alloy")) restart();
        }),
    );
    return restart();
};

exports.deactivate = () => {
    queue = queue.then(stop);
    return queue;
};
