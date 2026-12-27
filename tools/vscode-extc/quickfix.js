'use strict';

const { toServerPath, pathToUri } = require('./paths');

/** Map only verified, single-document edits for this exact buffer version. */
async function quickFixes(vscode, client, doc, range, context, token) {
    const uri = doc.uri.toString();
    const version = doc.version;
    if (client.timers.has(uri) || !context.diagnostics.some(d => d.source === 'extc')) return [];
    const target = pathToUri(toServerPath(uri));
    const pos = p => ({ line: p.line, character: p.character });
    const actions = await client.request('textDocument/codeAction', {
        textDocument: { uri: target },
        range: { start: pos(range.start), end: pos(range.end) },
        context: { diagnostics: [], only: ['quickfix'] },
    });
    if (token.isCancellationRequested || doc.isClosed || doc.version !== version) return [];
    const result = [];
    for (const action of actions || []) {
        const changes = action.edit?.documentChanges;
        if (changes?.length !== 1) continue;
        const change = changes[0];
        if (change.textDocument?.uri !== target || change.textDocument.version !== version) continue;
        const fix = new vscode.CodeAction(action.title, vscode.CodeActionKind.QuickFix);
        fix.edit = new vscode.WorkspaceEdit();
        for (const edit of change.edits) {
            const { start, end } = edit.range;
            const span = new vscode.Range(start.line, start.character, end.line, end.character);
            fix.edit.replace(doc.uri, span, edit.newText);
        }
        result.push(fix);
    }
    return result;
}

module.exports = { quickFixes };
