'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { createCpuProfileController } = require('../cpuViewer');
const { CPU_LIMITS } = require('../cpuProfile');

const fixture = { schemaVersion: 2, mode: 'cpu', targetPath: 'C:\\work\\test.exe', targetPid: 42,
    targetComplete: false, targetRunningAtTraceStop: true, targetExitCode: null, stopReason: 'duration',
    captureComplete: true, analysisComplete: true, eventsLost: 0, buffersLost: 0, samplePeriodUs: 1000,
    threadBreakdownComplete: true, stackHits: 10, error: null, functions: [
        { name: 'test.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 10 },
        { name: 'test.exe!std::vector<double>', address: '0x2000', selfHits: 10, inclusiveHits: 10 }
    ], threads: [
        { threadId: 42, stackHits: 6, functions: [
            { name: 'test.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 6 },
            { name: 'test.exe!std::vector<double>', address: '0x2000', selfHits: 6, inclusiveHits: 6 }
        ] },
        { threadId: 77, stackHits: 4, functions: [
            { name: 'test.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 4 },
            { name: 'test.exe!std::vector<double>', address: '0x2000', selfHits: 4, inclusiveHits: 4 }
        ] }
    ] };

function harness() {
    const files = new Map([['saved', Buffer.from(JSON.stringify(fixture))]]);
    const errors = [], focused = [], trees = [];
    let pending;
    const vscode = {
        Uri: { isUri: uri => typeof uri?.scheme === 'string', file: path => ({ scheme: 'file', path }) },
        TreeItem: class { constructor(label, state) { this.label = label; this.collapsibleState = state; } },
        TreeItemCollapsibleState: { None: 0, Collapsed: 1, Expanded: 2 },
        Position: class { constructor(line, character) { this.line = line; this.character = character; } },
        Range: class { constructor(start, end) { this.start = start; this.end = end; } },
        EventEmitter: class { event() {} fire() {} dispose() {} },
        workspace: { fs: {
            async stat(uri) { return { size: files.get(uri.path).length }; },
            async readFile(uri) { if (pending) return pending; return files.get(uri.path); }
        } },
        commands: { registerCommand() { return { dispose() {} }; }, async executeCommand(...args) { focused.push(args); } },
        window: {
            async showOpenDialog() { return [{ scheme: 'file', path: 'saved' }]; },
            async showErrorMessage(error) { errors.push(error); },
            createTreeView(id, options) { const view = { id, options, dispose() {} }; trees.push(view); return view; }
        }
    };
    const controller = createCpuProfileController({ subscriptions: [] }, vscode);
    return { controller, vscode, files, errors, focused, trees, wait(value) { pending = value; } };
}

test('CPU saved view is native, has separate rankings and treats symbols as literal strings', async () => {
    const state = harness();
    assert.deepEqual(await state.controller.open(), { opened: true, stackHits: 10, functions: 2, warnings: 3 });
    assert.equal(state.trees[0].id, 'forgeMetrics.cpuProfile');
    const roots = state.controller.provider.getChildren();
    assert.ok(roots.some(row => /still running/.test(row.label)));
    const self = state.controller.provider.getChildren(roots.find(row => row.metric === 'self'));
    const inclusive = state.controller.provider.getChildren(roots.find(row => row.metric === 'inclusive'));
    assert.equal(self.length, 1); assert.equal(inclusive.length, 2);
    assert.equal(self[0].label, 'test.exe!std::vector<double>');
    const threads = state.controller.provider.getChildren(roots.find(row => row.kind === 'threads'));
    assert.deepEqual(threads.map(row => row.label), ['Thread 42', 'Thread 77']);
    const threadGroups = state.controller.provider.getChildren(threads[0]);
    const threadSelf = state.controller.provider.getChildren(threadGroups.find(row => row.metric === 'self'));
    assert.equal(threadSelf[0].label, 'test.exe!std::vector<double>');
    assert.match(threadSelf[0].description, /100.00% \| 6 hits/);
    const node = state.controller.provider.getTreeItem(self[0]);
    assert.equal(typeof node.tooltip, 'string'); assert.equal(node.command, undefined);
    assert.match(node.description, /100.00% \| 10 hits/);
    assert.ok(state.focused.some(args => args[0] === 'forgeMetrics.cpuProfile.focus'));
    state.controller.dispose();
});

test('invalid saved CPU reports are notified without creating a tree or hiding a prior valid report', async () => {
    const state = harness();
    state.files.set('saved', Buffer.from('{"mode":"window"}'));
    assert.equal(await state.controller.open(), undefined);
    assert.equal(state.trees.length, 0); assert.match(state.errors[0], /schemaVersion/);
    state.files.set('saved', Buffer.from(JSON.stringify(fixture)));
    await state.controller.open();
    state.files.set('saved', Buffer.from([0xff]));
    assert.equal(await state.controller.open(), undefined);
    assert.equal(state.controller.provider.getChildren()[0].description, 'PID 42; 10 sampled-stack hits');
    state.vscode.workspace.fs.stat = async () => ({ size: CPU_LIMITS.reportBytes + 1 });
    assert.equal(await state.controller.open(), undefined);
    assert.match(state.errors.at(-1), /size limit/);
});

test('disposed and superseded CPU reads cannot create a view or steal focus', async () => {
    for (const dispose of [true, false]) {
        const state = harness();
        let release, entered;
        const reading = new Promise(resolve => { entered = resolve; });
        state.vscode.workspace.fs.readFile = async () => { entered(); return new Promise(resolve => { release = resolve; }); };
        const opening = state.controller.open();
        await reading;
        if (dispose) state.controller.dispose();
        else {
            state.vscode.window.showOpenDialog = async () => undefined;
            assert.equal(await state.controller.open(), undefined);
        }
        release(Buffer.from(JSON.stringify(fixture)));
        assert.equal(await opening, undefined);
        assert.equal(state.trees.length, 0); assert.equal(state.focused.length, 0); assert.equal(state.errors.length, 0);
    }
});

test('CPU comparison view opens two saved profiles in baseline/candidate order', async () => {
    const state = harness();
    const candidate = structuredClone(fixture);
    candidate.stackHits = 20;
    candidate.functions[1].selfHits = 15;
    candidate.functions[1].inclusiveHits = 15;
    candidate.functions[0].inclusiveHits = 20;
    candidate.functions.push({ name: 'test.exe!operator<', address: '0x3000', selfHits: 5, inclusiveHits: 5 });
    candidate.threads[0].stackHits = 12;
    candidate.threads[0].functions[0].inclusiveHits = 12;
    candidate.threads[0].functions[1].selfHits = 12;
    candidate.threads[0].functions[1].inclusiveHits = 12;
    candidate.threads[1].stackHits = 8;
    candidate.threads[1].functions[0].inclusiveHits = 8;
    candidate.threads[1].functions[1].selfHits = 3;
    candidate.threads[1].functions[1].inclusiveHits = 3;
    candidate.threads[1].functions.push({ name: 'test.exe!operator<', address: '0x3000', selfHits: 5, inclusiveHits: 5 });
    state.files.set('candidate', Buffer.from(JSON.stringify(candidate)));
    assert.deepEqual(await state.controller.compare([
        { scheme: 'file', path: 'saved' }, { scheme: 'file', path: 'candidate' }
    ]), { opened: true, regressions: 1, improvements: 1 });
    assert.equal(state.controller.comparisonView.id, 'forgeMetrics.cpuComparison');
    const rows = state.controller.comparisonProvider.getChildren();
    assert.ok(rows.some(row => /Targets differ|not verified/.test(row.label)));
    assert.ok(rows.some(row => /Self CPU share increases/.test(row.label)));
    assert.ok(rows.some(row => /Self CPU share decreases/.test(row.label)));
    const regressions = state.controller.comparisonProvider.getChildren(rows.find(row => row.group === 'regressions'));
    assert.equal(regressions[0].label, 'test.exe!operator<');
    assert.match(regressions[0].description, /0.00% -> 25.00% \(\+25.00 pp\)/);
    assert.ok(state.focused.some(args => args[0] === 'forgeMetrics.cpuComparison.focus'));
    state.controller.dispose();
});

test('schema-3 hotspot nodes expose caller/callee and source navigation details', async () => {
    const state = harness();
    const report = structuredClone(fixture);
    report.schemaVersion = 3;
    report.callPathAnalysisComplete = true;
    report.sourceLocationBasis = 'function-start';
    report.sourceError = null;
    report.numaTopologyComplete = true;
    report.numaError = null;
    report.numaNodes = [{ id: 2, processors: [{ group: 0, number: 4 }, { group: 1, number: 0 }],
        availableMemoryBytes: 2 * 1024 ** 3 }];
    const annotate = rows => rows.map((row, index) => ({ ...row,
        callers: index ? [{ name: 'test.exe!main', multiInclusiveHits: row.inclusiveHits }] : [],
        callees: index ? [] : [{ name: 'test.exe!std::vector<double>', multiInclusiveHits: 10 }],
        sourcePath: index ? 'C:\\work\\mesh.cpp' : null,
        sourceLine: index ? 44 : null
    }));
    report.functions = annotate(report.functions);
    report.threads = report.threads.map(thread => ({ ...thread, functions: annotate(thread.functions) }));
    state.files.set('saved', Buffer.from(JSON.stringify(report)));
    await state.controller.open({ scheme: 'file', path: 'saved' });
    const self = state.controller.provider.getChildren(
        state.controller.provider.getChildren().find(row => row.metric === 'self'));
    const detail = state.controller.provider.getChildren(self.find(row => row.label === 'test.exe!std::vector<double>'));
    const callers = state.controller.provider.getChildren(detail.find(row => row.label.startsWith('Callers')));
    assert.equal(callers[0].label, 'test.exe!main');
    assert.equal(callers[0].description, '10 multi-inclusive hits');
    const source = detail.find(row => row.label.includes('mesh.cpp:44'));
    const treeItem = state.controller.provider.getTreeItem(source);
    assert.equal(treeItem.command.command, 'vscode.open');
    assert.equal(treeItem.command.arguments[0].path, 'C:\\work\\mesh.cpp');
    assert.equal(treeItem.command.arguments[1].selection.start.line, 43);
    const root = state.controller.provider.getChildren().find(row => row.kind === 'numa');
    const node = state.controller.provider.getChildren(root)[0];
    assert.match(node.description, /2 logical processors; 2.0 GiB available/);
    assert.deepEqual(state.controller.provider.getChildren(node).map(row => row.label),
        ['Processor group 0: 4', 'Processor group 1: 0']);
    state.controller.dispose();
});
