"use strict";
// The module 'vscode' contains the VS Code extensibility API
// Import the module and reference it with the alias vscode in your code below

import * as vscode from "vscode";
import * as languageClient from "vscode-languageclient/node";
import * as path from "path";
import * as fs from "fs";

import * as OpenSelected from "./commands/open_selected";
import * as OpenRpt from "./commands/open_rpt";
import * as AlignEquals from "./commands/align_equals";


// Defines the search path of your language server DLL. (.NET Core)
const languageServerPaths = [
    "../../server/cmake-build-debug/sqfvm_language_server/sqfvm_language_server.exe",
    process.platform === 'win32'
    ? process.arch === 'x64'
        ?  "./bin/windows-x64/sqfvm_language_server.exe"
        :  "./bin/windows-x86/sqfvm_language_server.exe"
    : "./bin/linux/sqfvm_language_server"
]

function debugAdapterPaths(): string[] {
    return [
        "../../server/cmake-build-debug/sqfvm_debug_adapter/sqfvm_debug_adapter.exe",
        process.platform === "win32"
            ? process.arch === "x64"
                ? "./bin/windows-x64/sqfvm_debug_adapter.exe"
                : "./bin/windows-x86/sqfvm_debug_adapter.exe"
            : "./bin/linux/sqfvm_debug_adapter",
    ];
}

class SqfVmDebugAdapterDescriptorFactory implements vscode.DebugAdapterDescriptorFactory {
    constructor(private readonly context: vscode.ExtensionContext) {}

    async createDebugAdapterDescriptor(): Promise<vscode.DebugAdapterDescriptor> {
        for (const candidate of debugAdapterPaths()) {
            const executable = this.context.asAbsolutePath(candidate);
            try {
                await fs.promises.access(executable, fs.constants.X_OK);
                return new vscode.DebugAdapterExecutable(executable, [], {
                    cwd: path.dirname(executable),
                });
            } catch {
                // Try the next development or packaged location.
            }
        }
        throw new URIError("Cannot find the SQF-VM debug adapter executable for this platform.");
    }
}

let client: languageClient.LanguageClient | undefined;

async function activateLanguageServer(context: vscode.ExtensionContext) {
    // The server is implemented in an executable application.
    let serverModule: string | undefined;
    for (let p of languageServerPaths) {
        p = context.asAbsolutePath(p);
        console.log(p);
        try {
            await fs.promises.access(p);
            serverModule = p;
            break;
        } catch (err) {
            // Skip this path. 
        }
    }
    if (!serverModule) throw new URIError("Cannot find the language server module.");
    let workPath = path.dirname(serverModule);
    console.log(`Use ${serverModule} as server module.`);
    console.log(`Work path: ${workPath}.`);


    // If the extension is launched in debug mode then the debug server options are used
    // Otherwise the run options are used
    let serverOptions: languageClient.ServerOptions = {
        run: { command: serverModule, args: [], options: { cwd: workPath } },
        debug: { command: serverModule, args: ["--debug"], options: { cwd: workPath } }
    }
    // Options to control the language client
    let clientOptions: languageClient.LanguageClientOptions = {
        // Register the server for plain text documents
        documentSelector: [
            {language: "sqf"},
            {language: "sqc"},
            {language: "cppext"},
            // Include fragments are parsed in the context of their owning SQF or
            // Arma config translation unit. Forward their unsaved text without
            // assigning one standalone grammar/parser to every header.
            {scheme: "file", pattern: "**/*.{inc,h,hh,hpp}"},
        ],
        synchronize: {
            // Synchronize SQF-VM settings. File watching is dynamically registered by the server.
            configurationSection: "sqfVmLanguageServer",
        },
    }

    // Create the language client and start the client.
    client = new languageClient.LanguageClient("sqfVmLanguageServer", "SQF-VM Language Server", serverOptions, clientOptions);
    await client.start();

    // Push the disposable to the context's subscriptions so that the 
    // client can be deactivated on extension deactivation
    context.subscriptions.push(client);
    OpenSelected.activate(context);
    OpenRpt.activate(context);
    AlignEquals.activate(context);
}

// this method is called when your extension is activated
// your extension is activated the very first time the command is executed
export async function activate(context: vscode.ExtensionContext) {
    console.log("Activating SQF-VM Language Server extension...");
    context.subscriptions.push(vscode.debug.registerDebugAdapterDescriptorFactory(
        "sqfvm", new SqfVmDebugAdapterDescriptorFactory(context)));
    await activateLanguageServer(context);
    console.log("SQF-VM Language Server extension is now activated.");

    /*
    // The command has been defined in the package.json file
    let disposable = vscode.commands.registerCommand("extension.sayHello", () => {
        // The code you place here will be executed every time your command is executed

        // Display a message box to the user
        vscode.window.showInformationMessage("Hello World!");
    });
    context.subscriptions.push(disposable);
    */
}

// this method is called when your extension is deactivated
export async function deactivate(): Promise<void> {
    await client?.stop();
}
