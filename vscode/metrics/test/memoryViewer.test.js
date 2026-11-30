'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const fixture = require('./fixtures/memoryWindow.json');
const { LIMITS } = require('../memoryProfile');
const { readMemoryProfile, createMemoryProfileController, memoryProfileHtml } = require('../memoryViewer');

function harness() {
    const commands = new Map();
    const panels = [];
    const errors = [];
    const context = { subscriptions: [], extensionUri: { path: '/extension' } };
    const uri = { path: '/fixture.json' };
    const bytes = Buffer.from(JSON.stringify(fixture));
    const vscode = {
        Uri: { isUri: value => !!value && typeof value.path === 'string', joinPath: (base, ...parts) => ({ path: [base.path, ...parts].join('/') }) },
        ViewColumn: { Active: 1 },
        workspace: { fs: { async stat() { return { size: bytes.length }; }, async readFile() { return bytes; } } },
        commands: { registerCommand(name, callback) { commands.set(name, callback); return { dispose() { commands.delete(name); } }; } },
        window: {
            async showOpenDialog() { return [uri]; },
            async showErrorMessage(message) { errors.push(message); },
            createWebviewPanel(viewType, title, column, options) {
                const messageListeners = new Set();
                const disposalListeners = new Set();
                const panel = { options, sent: [], disposed: false,
                    webview: { cspSource: 'vscode-webview:',
                        asWebviewUri: resource => resource.path,
                        postMessage(message) { panel.sent.push(message); return Promise.resolve(true); },
                        onDidReceiveMessage(callback) { messageListeners.add(callback); return { dispose() { messageListeners.delete(callback); } }; }
                    },
                    onDidDispose(callback) { disposalListeners.add(callback); return { dispose() { disposalListeners.delete(callback); } }; },
                    dispose() { if (this.disposed) return; this.disposed = true; for (const callback of [...disposalListeners]) callback(); },
                    receive(message) { for (const callback of messageListeners) callback(message); }
                };
                panels.push(panel);
                return panel;
            }
        }
    };
    const controller = createMemoryProfileController(context, vscode);
    const tick = () => new Promise(resolve => setImmediate(resolve));
    function acknowledge(panel) {
        panel.receive({ type: 'ready' });
        const message = panel.sent[0];
        panel.receive({ type: 'rendered', requestId: message.requestId, total: 150, nodes: 4, rects: 4, samples: 3, mode: 'window' });
    }
    return { context, vscode, commands, panels, errors, uri, controller, tick, acknowledge };
}

function cancellation() {
    let allowed = true;
    const listeners = new Set();
    return { listeners, options: { isCurrent: () => allowed,
        onCancellationRequested(callback) { listeners.add(callback); return { dispose() { listeners.delete(callback); } }; } },
        cancel() { allowed = false; for (const callback of [...listeners]) callback(); }, disallow() { allowed = false; } };
}

test('external cancellation during a paused read creates no panel or stale error and releases its listener', async () => {
    for (const reject of [false, true]) {
        const state = harness(); const lifetime = cancellation();
        let release;
        state.vscode.workspace.fs.readFile = () => new Promise((resolve, fail) => { release = reject ? fail : resolve; });
        const pending = state.controller.open(state.uri, lifetime.options);
        await state.tick();
        lifetime.cancel();
        release(reject ? new Error('late read failure') : Buffer.from(JSON.stringify(fixture)));
        await state.tick();
        try {
            assert.equal(state.panels.length, 0);
            assert.equal(await pending, undefined);
            assert.equal(state.errors.length, 0);
            assert.equal(lifetime.listeners.size, 0);
        } finally { state.controller.dispose(); await pending; }
    }
});

test('external cancellation before ready or render acknowledgement settles only its pending panel', async () => {
    for (const ready of [false, true]) {
        const state = harness(); const lifetime = cancellation();
        const pending = state.controller.open(state.uri, lifetime.options);
        await state.tick();
        const panel = state.panels[0];
        if (ready) panel.receive({ type: 'ready' });
        lifetime.cancel();
        await state.tick();
        try {
            assert.equal(panel.disposed, true);
            assert.equal(await pending, undefined);
            assert.equal(panel.sent.length, ready ? 1 : 0);
            assert.equal(state.errors.length, 0);
            assert.equal(lifetime.listeners.size, 0);
        } finally { state.controller.dispose(); await pending; }
    }
});

test('external predicate gates reads, ready and render publication without affecting unrelated viewers', async () => {
    const state = harness();
    let reads = 0;
    const read = state.vscode.workspace.fs.readFile;
    state.vscode.workspace.fs.readFile = async (...args) => { ++reads; return read(...args); };
    const denied = cancellation(); denied.disallow();
    const deniedOpen = state.controller.open(state.uri, denied.options);
    await state.tick();
    try { assert.equal(reads, 0); assert.equal(await deniedOpen, undefined); }
    finally { state.controller.dispose(); await deniedOpen; }
    for (const ready of [false, true]) {
        const viewer = harness(); const lifetime = cancellation();
        const pending = viewer.controller.open(viewer.uri, lifetime.options);
        await viewer.tick();
        const panel = viewer.panels[0];
        if (ready) panel.receive({ type: 'ready' });
        lifetime.disallow();
        if (ready) viewer.acknowledge(panel); else panel.receive({ type: 'ready' });
        await viewer.tick();
        try { assert.equal(panel.disposed, true); assert.equal(await pending, undefined); assert.equal(viewer.errors.length, 0); }
        finally { viewer.controller.dispose(); await pending; }
    }
});

test('opening cancellation listeners stop after success or supersession and command arguments cannot inject hooks', async () => {
    const state = harness(); const oldLifetime = cancellation(); const lifetime = cancellation();
    const old = state.controller.open(state.uri, oldLifetime.options);
    await state.tick();
    const latest = state.controller.open(state.uri, lifetime.options);
    await state.tick();
    assert.equal(await old, undefined);
    oldLifetime.cancel();
    const panel = state.panels[1];
    assert.equal(panel.disposed, false);
    state.acknowledge(panel);
    assert.equal((await latest).rendered, true);
    assert.equal(lifetime.listeners.size, 0);
    assert.equal(oldLifetime.listeners.size, 0);
    lifetime.cancel();
    assert.equal(panel.disposed, false);
    const command = state.commands.get('forgeMetrics.openMemoryProfile')(state.uri, {
        isCurrent() { assert.fail('Command must not accept internal hooks'); },
        onCancellationRequested() { assert.fail('Command must not register internal hooks'); }
    });
    await state.tick();
    state.acknowledge(state.panels[2]);
    assert.equal((await command).rendered, true);
    state.controller.dispose();
});

test('bounded reader stats before read, rejects ETL/malformed JSON and checks actual byte length', async () => {
    const state = harness();
    let reads = 0;
    state.vscode.workspace.fs.stat = async () => ({ size: LIMITS.reportBytes + 1 });
    state.vscode.workspace.fs.readFile = async () => { ++reads; return Buffer.from('{}'); };
    await assert.rejects(readMemoryProfile(state.vscode, state.uri), /size|limit/i);
    assert.equal(reads, 0);
    await assert.rejects(readMemoryProfile(state.vscode, { path: '/capture.etl' }), /ETL/);
    state.vscode.workspace.fs.stat = async () => ({ size: 2 });
    state.vscode.workspace.fs.readFile = async () => Buffer.alloc(LIMITS.reportBytes + 1);
    await assert.rejects(readMemoryProfile(state.vscode, state.uri), /size|limit/i);
    state.vscode.workspace.fs.readFile = async () => Buffer.from('{broken');
    await assert.rejects(readMemoryProfile(state.vscode, state.uri), /JSON/);
    state.controller.dispose();
});

test('controller sends only on narrow ready and resolves after a valid renderer acknowledgement', async () => {
    const state = harness();
    const pending = state.commands.get('forgeMetrics.openMemoryProfile')(state.uri);
    await state.tick();
    const panel = state.panels[0];
    assert.equal(panel.sent.length, 0);
    assert.equal(panel.options.localResourceRoots.length, 1);
    assert.match(panel.options.localResourceRoots[0].path, /\/media$/);
    panel.receive('ready');
    panel.receive({ type: 'ready', command: 'open', uri: 'evil' });
    panel.receive({ type: 'open', path: '/secret' });
    assert.equal(panel.sent.length, 0);
    panel.receive({ type: 'ready' });
    panel.receive({ type: 'ready' });
    assert.equal(panel.sent.length, 1);
    let resolved = false;
    pending.then(() => { resolved = true; });
    panel.receive({ type: 'rendered', requestId: panel.sent[0].requestId, total: 1777, nodes: 4, rects: 4, samples: 3, mode: 'window' });
    await state.tick();
    assert.equal(resolved, false);
    state.acknowledge(panel);
    const result = await pending;
    assert.deepEqual(result, { rendered: true, total: 150, nodes: 4, rects: 4, samples: 3, mode: 'window' });
    state.controller.dispose();
    assert.equal(panel.disposed, true);
});

test('cancelled picker and invalid reports create no half panel or asynchronous stale error', async () => {
    const state = harness();
    state.vscode.window.showOpenDialog = async () => undefined;
    assert.equal(await state.controller.open(), undefined);
    assert.equal(state.panels.length, 0);
    state.vscode.workspace.fs.readFile = async () => Buffer.from(JSON.stringify({ ...fixture, schemaVersion: 2 }));
    assert.equal(await state.controller.open(state.uri), undefined);
    assert.equal(state.panels.length, 0);
    assert.match(state.errors[0], /schemaVersion/);
    state.controller.dispose();
});

test('superseded reader, disposed controller and disposed-before-ready panel do not publish', async () => {
    const state = harness();
    let release;
    const oldReader = state.vscode.workspace.fs.readFile;
    state.vscode.workspace.fs.readFile = () => new Promise(resolve => { release = resolve; });
    const stale = state.controller.open(state.uri);
    await state.tick();
    state.vscode.workspace.fs.readFile = oldReader;
    const latest = state.controller.open(state.uri);
    await state.tick();
    release(Buffer.from('{broken'));
    assert.equal(await stale, undefined);
    assert.equal(state.panels.length, 1);
    const panel = state.panels[0];
    panel.dispose();
    assert.equal(await latest, undefined);
    panel.receive({ type: 'ready' });
    assert.equal(panel.sent.length, 0);
    assert.equal(state.errors.length, 0);
    state.controller.dispose();
    assert.equal(await state.controller.open(state.uri), undefined);
    assert.equal(state.panels.length, 1);
});

test('HTML has only local nonce-protected assets, no report embedding, and escaped attributes', () => {
    const html = memoryProfileHtml({ nonce: 'test123', cspSource: 'vscode-webview:', scriptUri: '/media/memoryProfile.js', styleUri: '/media/memoryProfile.css' });
    assert.match(html, /default-src 'none'/);
    assert.match(html, /script-src 'nonce-test123'/);
    assert.doesNotMatch(html, /unsafe-eval|https?:|iframe|allocateA|app\.exe/);
    assert.match(html, /\/media\/memoryProfile\.js/);
    const escaped = memoryProfileHtml({ nonce: 'abc', cspSource: 'local:', scriptUri: '" onload="bad', styleUri: '/local.css' });
    assert.ok(escaped.includes('&quot; onload=&quot;bad'));
});