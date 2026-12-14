// rivr - VSCode extension: build, run, JIT run and format .rv sources
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
'use strict';

const cp = require('child_process');
const fs = require('fs');
const path = require('path');
const vscode = require('vscode');

// file:line:col: error|warning|note: message [-Wflag]
const DIAG = /^(.+?):(\d+):(\d+): (error|warning|note): (.*?)(?: \[-W[^\]]*\])?$/;

let channel;
let diagnostics;

function config() {
    return vscode.workspace.getConfiguration('rivr');
}

function compiler() {
    const set = config().get('compiler') || '';
    if (set)
        return set;
    const folders = vscode.workspace.workspaceFolders || [];
    for (const f of folders) {
        const p = path.join(f.uri.fsPath, 'build', 'rivr');
        if (fs.existsSync(p))
            return p;
    }
    return 'rivr';
}

function options() {
    const c = config();
    const args = [];
    const opt = c.get('optimization') || '';
    if (opt)
        args.push(opt);
    for (const [key, flag] of [['target', '--target'], ['cpu', '--cpu']]) {
        const v = (c.get(key) || '').trim();
        if (v)
            args.push(flag, v);
    }
    for (const f of c.get('flags') || [])
        if (f)
            args.push(f);
    return args;
}

function document(uri) {
    if (uri instanceof vscode.Uri) {
        for (const e of vscode.window.visibleTextEditors)
            if (e.document.uri.toString() === uri.toString())
                return e.document;
    }
    const e = vscode.window.activeTextEditor;
    return e ? e.document : undefined;
}

function outputPath(doc) {
    const base = path.basename(doc.uri.fsPath, '.rv');
    const dir = (config().get('outputDirectory') || '').trim();
    if (!dir)
        return path.join(path.dirname(doc.uri.fsPath), base);
    const folder = vscode.workspace.getWorkspaceFolder(doc.uri);
    const abs = path.isAbsolute(dir) || !folder
        ? path.resolve(dir)
        : path.join(folder.uri.fsPath, dir);
    fs.mkdirSync(abs, { recursive: true });
    return path.join(abs, base);
}

function quote(s) {
    return /[^\w@%+=:,./-]/.test(s) ? '"' + s.replace(/"/g, '\\"') + '"' : s;
}

function run(cmd, args, cwd) {
    return new Promise((resolve) => {
        let stderr = '';
        let p;
        try {
            p = cp.spawn(cmd, args, { cwd });
        } catch (e) {
            resolve({ code: -1, stderr: String(e) });
            return;
        }
        p.stderr.on('data', (d) => { stderr += d; });
        p.on('error', (e) => resolve({ code: -1, stderr: String(e) }));
        p.on('close', (code) => resolve({ code, stderr }));
    });
}

function publish(doc, text) {
    diagnostics.clear();
    const byFile = new Map();
    for (const line of (text || '').split(/\r?\n/)) {
        const m = DIAG.exec(line);
        if (!m)
            continue;
        const file = path.isAbsolute(m[1]) ? m[1] : path.resolve(path.dirname(doc.uri.fsPath), m[1]);
        const ln = Number(m[2]) - 1, col = Number(m[3]) - 1;
        const range = new vscode.Range(ln, col, ln, col + 1);
        const kind = m[4] === 'error' ? vscode.DiagnosticSeverity.Error
            : m[4] === 'warning' ? vscode.DiagnosticSeverity.Warning
                : vscode.DiagnosticSeverity.Information;
        const d = new vscode.Diagnostic(range, m[5], kind);
        d.source = 'rivr';
        if (!byFile.has(file))
            byFile.set(file, []);
        byFile.get(file).push(d);
    }
    for (const [file, list] of byFile)
        diagnostics.set(vscode.Uri.file(file), list);
}

async function buildFile(doc) {
    if (!doc) {
        vscode.window.showErrorMessage('rivr: no active .rv file');
        return undefined;
    }
    if (doc.isUntitled) {
        vscode.window.showErrorMessage('rivr: save the file first');
        return undefined;
    }
    if (doc.isDirty)
        await doc.save();

    const out = outputPath(doc);
    const args = [...options(), doc.uri.fsPath, '-o', out];
    channel.appendLine(`${quote(compiler())} ${args.map(quote).join(' ')}`);
    const res = await run(compiler(), args, path.dirname(doc.uri.fsPath));
    publish(doc, res.stderr);
    if (res.stderr)
        channel.append(res.stderr);
    if (res.code !== 0) {
        channel.show(true);
        vscode.window.showErrorMessage('rivr: build failed');
        return undefined;
    }
    channel.appendLine(`rivr: ${path.basename(doc.uri.fsPath)} -> ${out}`);
    return out;
}

function terminal(name) {
    for (const t of vscode.window.terminals)
        if (t.name === name)
            return t;
    return vscode.window.createTerminal(name);
}

function formatText(doc) {
    const res = cp.spawnSync(compiler(), ['--format', doc.uri.fsPath], {
        encoding: 'utf8',
        timeout: 20000,
        maxBuffer: 64 * 1024 * 1024
    });
    if (res.error) {
        vscode.window.showErrorMessage(`rivr: ${res.error.message}`);
        return undefined;
    }
    if (res.status !== 0) {
        publish(doc, res.stderr);
        channel.append(res.stderr || '');
        channel.show(true);
        vscode.window.showErrorMessage('rivr: format failed');
        return undefined;
    }
    diagnostics.clear();
    return res.stdout;
}

function activate(context) {
    channel = vscode.window.createOutputChannel('rivr');
    diagnostics = vscode.languages.createDiagnosticCollection('rivr');
    context.subscriptions.push(channel, diagnostics);

    context.subscriptions.push(
        vscode.commands.registerCommand('rivr.build', (uri) => buildFile(document(uri))),

        vscode.commands.registerCommand('rivr.run', async (uri) => {
            const doc = document(uri);
            const out = await buildFile(doc);
            if (!out)
                return;
            const t = terminal('rivr run');
            t.show(true);
            t.sendText(quote(out), true);
        }),

        vscode.commands.registerCommand('rivr.jit', async (uri) => {
            const doc = document(uri);
            if (!doc || doc.isUntitled) {
                vscode.window.showErrorMessage('rivr: save the file first');
                return;
            }
            if (doc.isDirty)
                await doc.save();
            const args = [...options(), '--jit', doc.uri.fsPath];
            const t = terminal('rivr run');
            t.show(true);
            t.sendText(`${quote(compiler())} ${args.map(quote).join(' ')}`, true);
        }),

        vscode.commands.registerCommand('rivr.formatDocument',
            () => vscode.commands.executeCommand('editor.action.formatDocument')),

        vscode.languages.registerDocumentFormattingEditProvider('rivr', {
            async provideDocumentFormattingEdits(doc) {
                if (doc.isUntitled)
                    return [];
                if (doc.isDirty)
                    await doc.save();
                const text = formatText(doc);
                if (text === undefined || text === doc.getText())
                    return [];
                const full = new vscode.Range(doc.positionAt(0), doc.positionAt(doc.getText().length));
                return [vscode.TextEdit.replace(full, text)];
            }
        })
    );
}

function deactivate() {
    diagnostics?.clear();
}

module.exports = { activate, deactivate };
