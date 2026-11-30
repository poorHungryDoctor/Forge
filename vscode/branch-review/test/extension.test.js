'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { activate } = require('../extension');

function harness(repositories = [{ rootUri: { scheme: 'file', fsPath: '/repo' } }], services = {}) {
    const commands = new Map();
    const calls = [];
    const messages = [];
    const events = {};
    const subscriptions = { open: 0, close: 0 };
    const stored = new Map();
    const view = { dispose() {}, async reveal() {} };
    class EventEmitter {
        event = callback => { this.listener = callback; return { dispose() {} }; };
        fire() { this.listener?.(); }
        dispose() { this.disposed = true; }
    }
    const api = {
        git: { path: 'git' }, repositories,
        onDidOpenRepository(callback) { subscriptions.open++; events.open = callback; return { dispose() {} }; },
        onDidCloseRepository(callback) { subscriptions.close++; events.close = callback; return { dispose() {} }; }
    };
    const vscode = {
        EventEmitter, TreeItemCollapsibleState: { None: 0 }, ViewColumn: { Active: 1 }, ProgressLocation: { Notification: 15 },
        CancellationTokenSource: class { token = {}; cancel() { this.token.isCancellationRequested = true; } dispose() {} },
        ConfigurationTarget: { Global: 1 },
        ThemeIcon: class { constructor(id) { this.id = id; } },
        ThemeColor: class { constructor(id) { this.id = id; } },
        TreeItem: class { constructor(label) { this.label = label; } },
        Uri: { from(fields) { return { ...fields, toString() { return JSON.stringify(fields); } }; } },
        extensions: { getExtension() { return { async activate() { return { enabled: true, getAPI() {
            return { ...api, repositories: api.repositories.map(repo => ({ rootUri: { ...repo.rootUri } })) };
        } }; } }; } },
        workspace: {
            registerTextDocumentContentProvider(scheme, provider) {
                if (scheme === 'forge-review') events.content = provider;
                return { dispose() {} };
            },
            async openTextDocument(uri) { return { uri, getText: () => '' }; },
            getConfiguration() { return { get(name, fallback) { return fallback; }, inspect() { return undefined; } }; }
        },
        window: {
            createTreeView(name, options) {
                if (name === 'forgeReview.files') { events.provider = options.treeDataProvider; return view; }
                return { dispose() {} };
            },
            async showQuickPick(items) { return items[0]; },
            async showInputBox() { return undefined; },
            async withProgress(options, task) {
                return task({ report() {} }, { onCancellationRequested(callback) {
                    events.cancel = callback;
                    return { dispose() {} };
                } });
            },
            async showErrorMessage(message) { messages.push(message); },
            async showInformationMessage(message) { messages.push(message); }
        },
        commands: {
            registerCommand(name, callback) { commands.set(name, callback); return { dispose() {} }; },
            async executeCommand(...args) { calls.push(args); }
        }
    };
    const context = { subscriptions: [], workspaceState: {
        get(key) { return stored.get(key); }, async update(key, value) { stored.set(key, value); }
    } };
    return { vscode, context, api, commands, view, events, stored, calls, messages, services, subscriptions };
}

function result(baseRef = 'main') {
    return { root: '/repo', baseRef, base: 'b'.repeat(40), head: 'h'.repeat(40), mergeBase: 'm'.repeat(40), headName: 'feature',
        files: [{ path: 'dir/new # %.txt', oldPath: 'old.txt', status: 'R', binary: false,
            old: { oid: 'a'.repeat(40), mode: '100644' }, new: { oid: 'c'.repeat(40), mode: '100644' } }] };
}

test('scans only on demand with the resolved base and opens existing then changed pinned ranges', async () => {
    const setup = harness();
    const pinned = { ...result(), base: 'b'.repeat(40), head: 'a'.repeat(40), mergeBase: 'c'.repeat(40) };
    const existing = { file: 'helper.cpp', first: 3, last: 6 };
    const changed = { file: pinned.files[0].path, first: 15, last: 19 };
    const scans = [];
    const reads = [];
    let response = { head: pinned.head, base: pinned.base, mergeBase: pinned.mergeBase,
        groups: [{ bits: 132, tokens: 28, here: [changed], occurrences: [existing] }] };
    const controller = await activate(setup.context, setup.vscode, {
        compare: async () => pinned, listRefs: async () => [],
        runSimilar: async (executable, root, args) => { scans.push([root, args]); return response; },
        forgeExecutable: async () => 'forge',
        readCommittedRange: async (gitPath, root, head, range) => { reads.push([root, head, range]); return range.file; }
    });
    await controller.selectBase('main');
    await controller.refresh();
    assert.deepEqual(scans, []);
    const baseCommand = setup.commands.get('forgeReview.similarBase');
    assert.ok(baseCommand, 'Branch clone scan is an explicit native command');
    await baseCommand();
    assert.deepEqual(scans, [['/repo', ['--base', pinned.base]]]);
    const [finding] = controller.findingsProvider.getChildren();
    const item = controller.findingsProvider.getTreeItem(finding);
    assert.match(item.tooltip, /132 bits.*28 matched tokens/s);
    await setup.commands.get(item.command.command)(...item.command.arguments);
    assert.deepEqual(reads, [['/repo', pinned.head, existing], ['/repo', pinned.head, changed]]);
    const diff = setup.calls.find(call => call[0] === 'vscode.diff');
    assert.equal(diff[1].path, `/${existing.file}`);
    assert.equal(diff[2].path, `/${changed.file}`);
    for (const key of ['head', 'base', 'mergeBase']) {
        response = { ...response, [key]: 'd'.repeat(40) };
        await baseCommand();
        assert.deepEqual(controller.findingsProvider.getChildren(), []);
        assert.match(setup.messages.at(-1), /refresh.*comparison|comparison.*refresh/i);
        response = { ...response, [key]: pinned[key] };
    }
    await setup.commands.get(item.command.command)(...item.command.arguments);
    assert.equal(setup.calls.filter(call => call[0] === 'vscode.diff').length, 1, 'Stale tree actions cannot reopen a diff');
});

test('abort and invalidate Similar Code scans on cancel, refresh, superseding work, repo close, and disposal', async () => {
    const setup = harness();
    const pending = [];
    const paths = [];
    setup.vscode.workspace.getConfiguration = () => ({
        inspect: () => ({ globalValue: 'user forge', workspaceValue: 'workspace forge', workspaceFolderValue: 'folder forge' }),
        get: (name, fallback) => fallback
    });
    const controller = await activate(setup.context, setup.vscode, {
        compare: async () => result(), forgeExecutable: async configured => { paths.push(configured); return configured; },
        runSimilar: (exe, root, args, signal) => new Promise(resolve => pending.push({ args, signal, resolve }))
    });
    const start = async () => {
        const done = setup.commands.get('forgeReview.similarAll')();
        await new Promise(resolve => setImmediate(resolve));
        return { done, run: pending.at(-1) };
    };
    await controller.selectBase('main');
    const fixture = { groups: [{ bits: 80, tokens: 25, occurrences: [
        { file: 'a.cpp', first: 1, last: 2 }, { file: 'b.cpp', first: 6, last: 7 }, { file: '../bad', first: 1, last: 1 }
    ] }] };
    const checkAbort = async ({ done, run }) => {
        assert.equal(run.signal.aborted, true);
        run.resolve(fixture);
        await done;
        assert.deepEqual(controller.findingsProvider.getChildren(), []);
    };
    const canceled = await start();
    setup.events.cancel();
    await checkAbort(canceled);
    const superseded = await start();
    const refreshed = await start();
    await checkAbort(superseded);
    await controller.refresh();
    await checkAbort(refreshed);
    const closed = await start();
    setup.events.close({ rootUri: { fsPath: '/repo' } });
    await checkAbort(closed);
    const disposed = await start();
    for (const subscription of setup.context.subscriptions) subscription.dispose();
    await checkAbort(disposed);
    assert.deepEqual(paths, Array(pending.length).fill('user forge'));
    assert.deepEqual(setup.messages, []);
});

test('registers native tree, restores base, opens pinned rename snapshots through vscode.diff, and reports binary', async () => {
    const setup = harness();
    const controller = await activate(setup.context, setup.vscode, {
        compare: async (gitPath, root, base) => result(base), listRefs: async () => [], readSnapshot: async () => 'text'
    });
    await controller.selectBase('main');
    const [file] = controller.provider.getChildren();
    const item = controller.provider.getTreeItem(file);
    assert.equal(item.label, 'new # %.txt');
    assert.match(item.description, /Renamed.*dir/);
    assert.match(item.tooltip, /old.txt.*dir\/new # %.txt/s);
    await setup.commands.get('forgeReview.openFile')(file);
    const diff = setup.calls.find(call => call[0] === 'vscode.diff');
    assert.ok(diff);
    assert.equal(diff[1].scheme, 'forge-review');
    assert.equal(diff[1].path, '/old.txt');
    assert.equal(diff[2].path, '/dir/new # %.txt');
    assert.equal(JSON.parse(diff[1].query).oid, 'a'.repeat(40));
    assert.equal(JSON.parse(diff[2].query).oid, 'c'.repeat(40));
    assert.match(diff[3], /merge-base.*feature/);
    assert.equal(diff[4].preview, true);
    const stored = [...setup.stored.values()];
    assert.ok(stored.includes('main'));
    await controller.openFile({ ...file, binary: true });
    assert.match(setup.messages.at(-1), /Binary.*text diff/i);
    assert.equal(setup.calls.filter(call => call[0] === 'vscode.diff').length, 1);
    assert.equal(await setup.events.content.provideTextDocumentContent(diff[1]), 'text');
    await controller.selectBase('HEAD');
    assert.equal(await setup.events.content.provideTextDocumentContent(diff[1]), 'text');
    assert.deepEqual(setup.subscriptions, { open: 1, close: 1 });
    for (const root of ['/outside', '//server/share']) {
        const forged = setup.vscode.Uri.from({ ...diff[1], query: JSON.stringify({ root, oid: 'a'.repeat(40) }) });
        await assert.rejects(setup.events.content.provideTextDocumentContent(forged), /Unknown review snapshot/);
    }
});

test('canceling base selection preserves review; failed refresh clears stale files and shows errors', async () => {
    const setup = harness();
    let fail = false;
    const controller = await activate(setup.context, setup.vscode, {
        compare: async () => { if (fail) throw new Error('Base ref missing; fetch explicitly.'); return result(); },
        listRefs: async () => [], readSnapshot: async () => ''
    });
    await controller.selectBase('main');
    setup.vscode.window.showQuickPick = async () => undefined;
    await controller.selectBase();
    assert.equal(controller.provider.getChildren().length, 1);
    fail = true;
    await controller.refresh();
    assert.equal(controller.provider.getChildren().length, 0);
    assert.match(setup.view.message, /Base ref missing/);
    assert.equal(setup.view.badge, undefined);
});

test('ignores outdated comparisons and clears review when a selected repository closes', async () => {
    const setup = harness();
    let finish;
    const controller = await activate(setup.context, setup.vscode, {
        compare: async (gitPath, root, base) => base === 'slow' ? new Promise(resolve => { finish = resolve; }) : result(base),
        listRefs: async () => [], readSnapshot: async () => ''
    });
    const slow = controller.selectBase('slow');
    await new Promise(resolve => setImmediate(resolve));
    await controller.selectBase('fast');
    finish(result('slow'));
    await slow;
    assert.match(setup.view.description, /fast/);
    setup.api.repositories = [];
    setup.events.close({ rootUri: { scheme: 'file', fsPath: '/repo' } });
    assert.equal(controller.provider.getChildren().length, 0);
    assert.match(setup.view.message, /repository/i);
});

test('switches repositories without reusing another repository base and explains absent Git', async () => {
    const repos = ['/first', '/second'].map(fsPath => ({ rootUri: { scheme: 'file', fsPath } }));
    const setup = harness(repos);
    const roots = [];
    const controller = await activate(setup.context, setup.vscode, {
        compare: async (gitPath, root, base) => { roots.push(root); return { ...result(base), root }; },
        listRefs: async () => [], readSnapshot: async () => ''
    });
    await controller.selectRepository(repos[0]);
    await controller.selectBase('main');
    setup.api.repositories = repos.map(repo => ({ rootUri: { ...repo.rootUri } }));
    await controller.refresh();
    assert.equal(controller.provider.getChildren().length, 1);
    await controller.selectRepository(repos[1]);
    assert.equal(controller.provider.getChildren().length, 0);
    await controller.selectBase('other');
    await controller.selectRepository(repos[0]);
    assert.equal(roots.at(-1), '/first');
    assert.match(setup.view.description, /main/);
    const missing = harness([]);
    missing.vscode.extensions.getExtension = () => undefined;
    const unavailable = await activate(missing.context, missing.vscode);
    await unavailable.refresh();
    assert.match(missing.view.message, /built-in Git/i);
});

test('ignores an older base picker and rejects a repository closed while its picker is open', async () => {
    const setup = harness();
    let finishRefs;
    const controller = await activate(setup.context, setup.vscode, {
        compare: async (gitPath, root, base) => result(base),
        listRefs: async () => new Promise(resolve => { finishRefs = resolve; }), readSnapshot: async () => ''
    });
    setup.vscode.window.showQuickPick = async () => ({ ref: 'old' });
    const oldPicker = controller.selectBase();
    await new Promise(resolve => setImmediate(resolve));
    await controller.selectBase('new');
    finishRefs([]);
    await oldPicker;
    assert.match(setup.view.description, /new/);
    const repos = ['/first', '/second'].map(fsPath => ({ rootUri: { scheme: 'file', fsPath } }));
    const multiple = harness(repos);
    const other = await activate(multiple.context, multiple.vscode);
    let chooseRepo;
    multiple.vscode.window.showQuickPick = async () => new Promise(resolve => { chooseRepo = resolve; });
    const pending = other.selectRepository();
    await new Promise(resolve => setImmediate(resolve));
    multiple.api.repositories = [repos[1]];
    chooseRepo({ repo: repos[0] });
    await assert.rejects(pending, /no longer open/);
    assert.equal(multiple.stored.get('repository'), undefined);
});

test('enables side-by-side only with consent and never changes workspace settings', async () => {
    const setup = harness();
    const updates = [];
    let consent;
    setup.vscode.workspace.getConfiguration = () => ({ get() { return false; },
        async update(...args) { updates.push(args); } });
    setup.vscode.window.showInformationMessage = async () => consent;
    const controller = await activate(setup.context, setup.vscode, {
        compare: async () => result(), listRefs: async () => [], readSnapshot: async () => ''
    });
    await controller.selectBase('main');
    const [file] = controller.provider.getChildren();
    await controller.openFile(file);
    assert.equal(updates.length, 0);
    consent = 'Enable Side by Side';
    await controller.openFile(file);
    assert.deepEqual(updates, [['renderSideBySide', true, setup.vscode.ConfigurationTarget.Global]]);
});