// Starts `evoxc lsp` and connects VS Code to it.

const fs = require('fs');
const path = require('path');
const vscode = require('vscode');
const { LanguageClient } = require('vscode-languageclient/node');

let client;

function workspaceRoot() {
	const folder = vscode.workspace.workspaceFolders?.[0];
	return folder ? folder.uri.fsPath : '';
}

function findCompiler(context) {
	const root = workspaceRoot();
	const configured = vscode.workspace.getConfiguration('evox').get('compilerPath');
	if (configured) return path.resolve(root, configured);
	const inWorkspace = path.join(root, 'external', 'evox', 'bin', 'evoxc.exe');
	if (root && fs.existsSync(inWorkspace)) return inWorkspace;
	// the extension is in <evox>/editors/vscode
	return path.resolve(fs.realpathSync(context.extensionPath), '..', '..', 'bin', 'evoxc.exe');
}

// The server runs from a copy, so that building the compiler can replace the original.
function copyCompiler(context, compiler) {
	const directory = context.globalStorageUri.fsPath;
	fs.mkdirSync(directory, { recursive: true });
	for (const name of fs.readdirSync(directory)) {
		// copies of servers that still run can't be deleted
		try { fs.unlinkSync(path.join(directory, name)); } catch {}
	}
	const copy = path.join(directory, `evoxc-lsp-${process.pid}-${Date.now()}.exe`);
	fs.copyFileSync(compiler, copy);
	return copy;
}

function directories(compiler) {
	const root = workspaceRoot();
	const config = vscode.workspace.getConfiguration('evox');
	const resolve = value => value ? path.resolve(root, value) : '';
	let coreDir = resolve(config.get('coreDir'));
	const lumixScripts = path.join(root, 'data', 'scripts');
	if (!coreDir && root && fs.existsSync(path.join(lumixScripts, 'core'))) coreDir = lumixScripts;
	return {
		importDir: resolve(config.get('importDir')),
		coreDir,
		pluginsDir: resolve(config.get('pluginsDir')),
		stdDir: path.resolve(compiler, '..', '..', 'std'),
	};
}

async function start(context) {
	const compiler = findCompiler(context);
	if (!fs.existsSync(compiler)) {
		vscode.window.showErrorMessage(`Evox: ${compiler} not found, set evox.compilerPath.`);
		return;
	}
	const server = { command: copyCompiler(context, compiler), args: ['lsp'] };
	client = new LanguageClient('evox', 'Evox', server, {
		documentSelector: [{ scheme: 'file', language: 'evox' }],
		initializationOptions: directories(compiler),
	});
	await client.start();
}

async function stop() {
	const running = client;
	client = undefined;
	// a server that crashed too often can't be stopped
	try { await running?.stop(); } catch {}
}

async function restart(context) {
	await stop();
	await start(context);
}

exports.activate = async context => {
	context.subscriptions.push(
		vscode.commands.registerCommand('evox.restartServer', () => restart(context)),
		vscode.workspace.onDidChangeConfiguration(event => {
			if (event.affectsConfiguration('evox')) return restart(context);
		}));
	await start(context);
};

exports.deactivate = stop;
