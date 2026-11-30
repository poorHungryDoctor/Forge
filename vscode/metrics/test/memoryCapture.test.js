'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { EventEmitter } = require('node:events');
const { PassThrough } = require('node:stream');
const path = require('node:path');
const { createMemoryCaptureController, validateSettings, validateLocalPath, verifyMatchingPdb } = require('../memoryCapture');
const { createMemoryProfileController } = require('../memoryViewer');
const { LIMITS } = require('../memoryProfile');

const tick = () => new Promise(resolve => setImmediate(resolve));
const root = 'C:\\capture';
const forge = root + '\\forge.exe';
const executable = root + '\\target.exe';
const report = Buffer.from(JSON.stringify({ mode: 'monitor', targetPath: executable, monitoringComplete: true }));
const cpuReport = Buffer.from(JSON.stringify({ schemaVersion: 1, mode: 'cpu', targetPath: executable, targetPid: 42,
    targetComplete: false, targetRunningAtTraceStop: true, targetExitCode: null, stopReason: 'duration',
    captureComplete: true, analysisComplete: true, eventsLost: 0, buffersLost: 0, samplePeriodUs: 1000,
    stackHits: 10, error: null, functions: [{ name: 'target.exe!work<double>', address: '0x1000', selfHits: 10, inclusiveHits: 10 }] }));

function harness(dependencies = {}, viewerOverride) {
    const files = new Map([[forge, Buffer.from('exe')], [executable, Buffer.from('exe')], [root + '\\target.pdb', Buffer.from('pdb')]]);
    const commands = new Map();
    const spawned = [];
    const errors = [];
    const warnings = [];
    const opened = [];
    const diagnostics = [];
    const cancelListeners = new Set();
    const token = { isCancellationRequested: false,
        onCancellationRequested(callback) { cancelListeners.add(callback); return { dispose() { cancelListeners.delete(callback); } }; } };
    const settings = { forgePath: forge, memoryProfileTarget: { executable, args: ['two words', '"literal"', '%PATH%'], cwd: root } };
    settings.cpuProfileTarget = { ...settings.memoryProfileTarget, durationMs: 1000 };
    const uri = value => ({ scheme: 'file', fsPath: value, path: value.replaceAll('\\', '/') });
    const fs = {
        async realpath(value) { return value; },
        async lstat(value) {
            if (value === 'C:\\' || value === root) return { isSymbolicLink: () => false, isDirectory: () => true, isFile: () => false };
            if (!files.has(value)) throw Object.assign(new Error('missing ' + value), { code: 'ENOENT' });
            return { isSymbolicLink: () => false, isDirectory: () => files.get(value) === null, isFile: () => files.get(value) !== null, size: files.get(value)?.length };
        },
        async open(value, flag) {
            if (flag === 'wx') {
                if (files.has(value)) throw Object.assign(new Error('collision'), { code: 'EEXIST' });
                files.set(value, Buffer.alloc(0));
            } else if (!files.has(value)) throw Object.assign(new Error('missing report'), { code: 'ENOENT' });
            let offset = 0;
            return { async stat() { return { size: files.get(value).length, isFile: () => true }; },
                async read(buffer, start, length, position) { const from = position ?? offset; const bytesRead = files.get(value).copy(buffer, start, from, from + length); offset = from + bytesRead; return { bytesRead }; },
                async writeFile(bytes) { files.set(value, Buffer.from(bytes)); }, async close() {} };
        }
    };
    const vscode = {
        Uri: { file: uri, isUri: value => !!value?.scheme }, ProgressLocation: { Notification: 15 },
        env: {}, workspace: { isTrusted: true, workspaceFolders: [{ uri: uri(root) }], getConfiguration: () => ({ get: key => settings[key] }) },
        commands: { registerCommand(name, callback) { commands.set(name, callback); return { dispose() { commands.delete(name); } }; }, async executeCommand() {} },
        window: {
            async showOpenDialog() { return [uri(root)]; },
            async showWarningMessage(message, options, action) { warnings.push({ message, options }); return action; },
            async showErrorMessage(message, ...actions) { errors.push({ message, actions }); },
            async withProgress(options, callback) { return callback({ report() {} }, token); },
            createOutputChannel() { return { clear() { diagnostics.length = 0; }, append(value) { diagnostics.push(value); }, dispose() {} }; }
        }
    };
    let autoClose = true;
    let helpIgnoresEof = false;
    let helpText = 'Usage: forge memory --monitor --window --cancel-stdin\nusage: forge cpu --capture --cancel-stdin --elevate-recorder';
    function spawn(command, args, options) {
        const child = new EventEmitter();
        child.stdin = new PassThrough(); child.stdout = new PassThrough(); child.stderr = new PassThrough();
        child.kill = () => assert.fail('Capture must never kill its Forge executable');
        const entry = { command, args, options, child };
        spawned.push(entry);
        child.stdin.on('finish', () => { if (!entry.closed && !(helpIgnoresEof && args[1] === '--help')) setImmediate(() => close(entry, 130)); });
        setImmediate(() => {
            if (args[1] === '--help') { child.stdout.write(helpText); if (!helpIgnoresEof) close(entry, 0); }
            else if (autoClose) {
                if (args[1] === '--monitor') files.set(args[2], report);
                if (args[0] === 'cpu') {
                    files.set(args[2], null);
                    files.set(path.win32.join(args[2], 'profile.json'), cpuReport);
                }
                child.stdout.write(args[0] === 'cpu' ? cpuReport : args[1] === '--window' ? Buffer.from(JSON.stringify({ mode: 'window' })) : report);
                close(entry, 0);
            }
        });
        return child;
    }
    function close(entry, code) { if (entry.closed) return; entry.closed = true; entry.child.stdout.end(); entry.child.stderr.end(); entry.child.emit('close', code, null); }
    const context = { subscriptions: [] };
    const selectedViewer = viewerOverride || { async open(value) { opened.push(value); return { rendered: true }; } };
    const controller = createMemoryCaptureController(context, vscode, selectedViewer,
        { fs, spawn, platform: 'win32', cpuViewer: selectedViewer, localAppData: '', randomBytes: () => Buffer.alloc(16, 1), verifyMatchingPdb: async () => {}, ...dependencies });
    return { controller, vscode, settings, files, spawned, errors, warnings, opened, diagnostics, token, fs,
        monitor: () => commands.get('forgeMetrics.captureMemoryMonitor')(), window: () => commands.get('forgeMetrics.captureMemoryWindow')(),
        cpu: () => commands.get('forgeMetrics.captureCpuProfile')(),
        oldForge() { helpText = 'Usage: forge memory --monitor --window'; }, setHelp(value) { helpText = value; }, holdHelp() { helpIgnoresEof = true; }, hold() { autoClose = false; }, close, cancel() { token.isCancellationRequested = true; for (const listener of [...cancelListeners]) listener(); }, cancelListeners };
}

test('CPU capture uses recorder-only elevation, explicit continuation, separate settings and literal args', async () => {
    let checked = 0;
    const state = harness({ verifyMatchingPdb: async () => { ++checked; } });
    state.settings.memoryProfileTarget = undefined;
    const result = await state.cpu();
    assert.deepEqual(state.spawned[0].args, ['cpu', '--help']);
    const folder = root + '\\cpu-profile-' + '01'.repeat(16);
    assert.deepEqual(state.spawned[1].args, ['cpu', '--capture', folder, '--cancel-stdin', '--elevate-recorder',
        '--duration-ms', '1000', '--', executable, 'two words', '"literal"', '%PATH%']);
    assert.equal(state.spawned[1].options.shell, false);
    assert.equal(result.viewer.rendered, true);
    assert.ok(checked >= 2);
    assert.equal(state.errors.length, 0);
    assert.match(state.warnings[0].options.detail, /UAC elevates only a recorder helper/);
    assert.match(state.warnings[0].options.detail, /cancellation does NOT terminate/);
    assert.doesNotMatch(state.warnings[0].options.detail, /terminated on cancel/);
    assert.equal(state.opened[0].fsPath, folder + '\\profile.json');
});

test('CPU rejects old capabilities, invalid duration and mismatched PDB before capture', async () => {
    const old = harness(); old.setHelp('usage: forge cpu --capture --cancel-stdin');
    assert.equal(await old.cpu(), undefined); assert.equal(old.spawned.length, 1);
    assert.match(old.errors[0].message, /--elevate-recorder/);
    const invalid = harness(); invalid.settings.cpuProfileTarget.durationMs = 60001;
    assert.equal(await invalid.cpu(), undefined); assert.equal(invalid.spawned.length, 0);
    const pdb = harness({ verifyMatchingPdb: async () => { throw new Error('PDB GUID mismatch'); } });
    assert.equal(await pdb.cpu(), undefined); assert.equal(pdb.spawned.length, 0);
    assert.match(pdb.errors[0].message, /PDB GUID mismatch/);
});

test('CPU cancellation closes stdin, never kills Forge, and never autoopens a report', async () => {
    const state = harness(); state.hold();
    const pending = state.cpu();
    while (state.spawned.length < 2) await tick();
    state.cancel();
    const result = await pending;
    assert.equal(result.cancelled, true);
    assert.equal(state.spawned[1].child.stdin.writableEnded, true);
    assert.equal(state.opened.length, 0);
});

test('CPU rejects untrusted and remote capture without launching tools', async () => {
    for (const modify of [state => { state.vscode.workspace.isTrusted = false; }, state => { state.vscode.env.remoteName = 'wsl'; }]) {
        const state = harness(); modify(state);
        assert.equal(await state.cpu(), undefined); assert.equal(state.spawned.length, 0); assert.equal(state.errors.length, 1);
    }
});

test('oldForge and standalone memoryProbe help are rejected even with capture flags', async () => {
    for (const usage of ['usage: forge [options]', 'usage: memoryProbe --monitor <report>']) {
        for (const mode of ['monitor', 'window']) {
            const state = harness(); state.setHelp(`${usage}\n--monitor --window --cancel-stdin`);
            assert.equal(await state[mode](), undefined);
            assert.equal(state.spawned.length, 1, 'Legacy help must never launch capture');
            assert.equal(state.opened.length, 0);
            assert.match(state.errors[0].message, /Forge executable.*forge memory.*--cancel-stdin/);
        }
    }
});

test('Forge memory help and both capture modes use the exact subcommand prefix', async () => {
    for (const mode of ['monitor', 'window']) {
        const state = harness(); await state[mode]();
        assert.equal(state.spawned[0].command, forge);
        assert.deepEqual(state.spawned[0].args, ['memory', '--help']);
        assert.equal(state.spawned[1].command, forge);
        const nativePath = root + '\\memory-profile-' + '01'.repeat(16) + (mode === 'monitor' ? '.json' : '.etl');
        assert.deepEqual(state.spawned[1].args, ['memory', `--${mode}`, nativePath, '--cancel-stdin', '--interval-ms', '50',
            ...(mode === 'monitor' ? ['--timeout-ms', '60000'] : ['--duration-ms', '100']), '--', executable, 'two words', '"literal"', '%PATH%']);
    }
});

test('Forge executable setting remains restricted and rejects nonempty relative or interpolated paths', async () => {
    const manifest = require('../package.json');
    const properties = manifest.contributes.configuration.properties;
    assert.equal(properties['forgeMetrics.memoryProbePath'], undefined);
    assert.deepEqual(manifest.capabilities.untrustedWorkspaces.restrictedConfigurations, ['forgeMetrics.forgePath', 'forgeMetrics.memoryProfileTarget', 'forgeMetrics.cpuProfileTarget']);
    assert.equal(properties['forgeMetrics.forgePath'].default, '');
    assert.equal(properties['forgeMetrics.forgePath'].restricted, true);
    assert.equal(properties['forgeMetrics.forgePath'].scope, 'machine-overridable');
    assert.equal(manifest.devDependencies['@vscode/vsce'], '4.0.0');
    for (const value of [undefined, 'forge.exe', '%FORGE%\\forge.exe', '${workspaceFolder}\\forge.exe', '\\\\server\\forge.exe']) {
        const state = harness(); state.settings.forgePath = value;
        await state.monitor();
        assert.equal(state.spawned.length, 0);
        assert.match(state.errors[0].message, /forgeMetrics\.forgePath.*absolute local Windows path/);
    }
});

test('empty Forge path discovers only the standard local install and never overrides an explicit path', async () => {
    const installed = 'C:\\Users\\Work User\\AppData\\Local\\Forge\\bin\\forge.exe';
    for (const value of ['', undefined]) {
        const state = harness({ localAppData: 'C:\\Users\\Work User\\AppData\\Local' });
        state.settings.forgePath = value;
        state.files.set(installed, Buffer.from('exe'));
        const prior = state.fs.lstat;
        state.fs.lstat = async value => /^(C:\\Users|C:\\Users\\Work User|C:\\Users\\Work User\\AppData(?:\\Local(?:\\Forge(?:\\bin)?)?)?)$/.test(value)
            ? { isSymbolicLink: () => false, isDirectory: () => true, isFile: () => false } : prior(value);
        assert.equal((await state.monitor()).viewer.rendered, true);
        assert.equal(state.spawned[0].command, installed);
        assert.equal(state.spawned[1].command, installed);
    }
    const explicit = harness({ localAppData: 'C:\\Users\\Different' });
    await explicit.monitor();
    assert.equal(explicit.spawned[0].command, forge);
    const missing = harness({ localAppData: 'C:\\Missing' }); missing.settings.forgePath = '';
    await missing.monitor();
    assert.equal(missing.spawned.length, 0);
    assert.match(missing.errors[0].message, /Cannot capture memory.*missing/);
});

test('Forge memory capability must advertise cancellation and the selected capture mode', async () => {
    for (const mode of ['monitor', 'window']) {
        const state = harness(); state.setHelp(`Usage: forge memory --${mode === 'monitor' ? 'window' : 'monitor'} --cancel-stdin`);
        await state[mode]();
        assert.equal(state.spawned.length, 1); assert.equal(state.opened.length, 0);
        assert.match(state.errors[0].message, new RegExp(`forge memory --${mode}.*--cancel-stdin`));
    }
});

test('monitor needs no target PDB and only window checks the target, never the Forge PDB', async () => {
    const checked = [];
    const state = harness({ verifyMatchingPdb: async value => checked.push(value) });
    state.files.delete(root + '\\target.pdb');
    assert.equal((await state.monitor()).viewer.rendered, true);
    assert.deepEqual(checked, []);
    state.files.set(root + '\\target.pdb', Buffer.from('pdb'));
    assert.equal((await state.window()).viewer.rendered, true);
    assert.deepEqual(checked, [executable, executable, executable]);
    assert.equal(state.files.has(root + '\\forge.pdb'), false);
});

test('help timeout reports once before close, drains and retains exclusive child ownership without killing', async context => {
    context.mock.timers.enable({ apis: ['setTimeout'] });
    const state = harness({ helpTimeoutMs: 10 }); state.holdHelp();
    const pending = state.monitor();
    let completed = false;
    pending.then(() => { completed = true; });
    while (!state.spawned.length) await tick();
    const entry = state.spawned[0];
    try {
        context.mock.timers.tick(10);
        await tick();
        assert.deepEqual(state.errors.map(error => error.message), ['Forge executable capability check timed out; waiting for configured executable to exit. Capture was not launched.']);
        assert.equal(entry.child.stdin.writableEnded, true);
        assert.equal(entry.closed, undefined);
        assert.equal(completed, false);
        assert.equal(state.cancelListeners.size, 1);
        entry.child.stdout.write(Buffer.alloc(100000, 65));
        entry.child.stderr.write(Buffer.alloc(200000, 66));
        await state.monitor();
        assert.equal(state.spawned.length, 1);
    } finally { state.close(entry, 0); await pending; }
    assert.equal(state.errors.length, 1);
    assert.equal(state.spawned.length, 1);
    assert.equal(state.opened.length, 0);
    assert.equal(state.cancelListeners.size, 0);
    assert.equal(state.diagnostics.join('').length, 65536);
});

test('cancel or disposal before help timeout suppresses errors and still awaits eventual close', async context => {
    context.mock.timers.enable({ apis: ['setTimeout'] });
    for (const dispose of [false, true]) {
        const state = harness({ helpTimeoutMs: 10 }); state.holdHelp();
        const pending = state.monitor();
        let completed = false;
        pending.then(() => { completed = true; });
        while (!state.spawned.length) await tick();
        try {
            if (dispose) state.controller.dispose(); else state.cancel();
            context.mock.timers.tick(10);
            await tick();
            assert.equal(state.errors.length, 0);
            assert.equal(completed, false);
            assert.equal(state.spawned[0].child.stdin.writableEnded, true);
        } finally { state.close(state.spawned[0], 0); }
        assert.equal((await pending).cancelled, true);
        assert.equal(state.spawned.length, 1);
        assert.equal(state.errors.length, 0);
    }
});

for (const stage of ['report read', 'partial warning', 'viewer open']) {
    test(`cancel or disposal during ${stage} refreshes outcome and suppresses viewer publication`, async () => {
        for (const dispose of [false, true]) {
            let release;
            let viewerOptions;
            let viewerCancelled = false;
            const viewer = { async open(uri, options) {
                viewerOptions = options;
                const listener = options?.onCancellationRequested(() => { viewerCancelled = true; });
                try { return await new Promise(resolve => { release = resolve; }); }
                finally { listener?.dispose(); }
            } };
            const state = harness({}, stage === 'viewer open' ? viewer : undefined);
            if (stage === 'report read') {
                const open = state.fs.open;
                state.fs.open = async (filename, flag) => {
                    const file = await open(filename, flag);
                    if (filename.endsWith('.json')) {
                        const read = file.read;
                        file.read = async (...args) => { await new Promise(resolve => { release = resolve; }); file.read = read; return read(...args); };
                    }
                    return file;
                };
            } else if (stage === 'partial warning') {
                const warning = state.vscode.window.showWarningMessage;
                state.vscode.window.showWarningMessage = (message, options, action) => options?.modal ? warning(message, options, action)
                    : new Promise(resolve => { release = resolve; });
            }
            state.hold();
            const pending = state.monitor();
            while (state.spawned.length < 2) await tick();
            const entry = state.spawned[1];
            state.files.set(entry.args[2], report); entry.child.stdout.write(report);
            state.close(entry, stage === 'partial warning' ? 7 : 0);
            while (!release) await tick();
            if (dispose) state.controller.dispose(); else state.cancel();
            release({ rendered: true });
            const result = await pending;
            assert.equal(result.cancelled, true);
            assert.equal(result.viewer, undefined);
            assert.equal(state.errors.length, 0);
            assert.equal(state.opened.length, 0);
            assert.equal(state.cancelListeners.size, 0);
            if (stage === 'viewer open') {
                assert.equal(viewerCancelled, true);
                assert.equal(viewerOptions.isCurrent(), false);
            }
        }
    });
}

for (const stage of ['viewer read', 'viewer ready']) {
    test(`capture cancellation or disposal during ${stage} settles the real viewer without publishing`, async () => {
        for (const dispose of [false, true]) {
            let viewer;
            let release;
            const panels = [];
            const state = harness({}, { open: (...args) => viewer.open(...args) });
            state.vscode.Uri.joinPath = (base, ...parts) => state.vscode.Uri.file(path.win32.join(base.fsPath, ...parts));
            state.vscode.ViewColumn = { Active: 1 };
            state.vscode.workspace.fs = {
                async stat(uri) { return { size: state.files.get(uri.fsPath).length }; },
                readFile: stage === 'viewer read' ? () => new Promise(resolve => { release = resolve; })
                    : async uri => state.files.get(uri.fsPath)
            };
            state.vscode.window.createWebviewPanel = () => {
                const events = new EventEmitter();
                const panel = { disposed: false, sent: [], webview: {
                    cspSource: 'vscode-webview:', asWebviewUri: uri => uri.fsPath,
                    postMessage(message) { panel.sent.push(message); return Promise.resolve(true); },
                    onDidReceiveMessage(callback) { events.on('message', callback); return { dispose() { events.off('message', callback); } }; }
                },
                onDidDispose(callback) { events.on('dispose', callback); return { dispose() { events.off('dispose', callback); } }; },
                dispose() { if (this.disposed) return; this.disposed = true; events.emit('dispose'); } };
                panels.push(panel);
                return panel;
            };
            viewer = createMemoryProfileController({ subscriptions: [], extensionUri: state.vscode.Uri.file('C:\\metrics') }, state.vscode);
            const pending = state.monitor();
            let completed = false;
            pending.then(() => { completed = true; });
            while (stage === 'viewer read' ? !release : !panels.length) await tick();
            if (dispose) state.controller.dispose(); else state.cancel();
            release?.(report);
            await tick();
            try {
                assert.equal(completed, true, 'Capture must settle without a ready message or renderer timeout');
                const result = await pending;
                assert.equal(result.cancelled, true);
                assert.equal(result.viewer, undefined);
                assert.equal(state.errors.length, 0);
                assert.equal(state.cancelListeners.size, 0);
                assert.equal(panels.length, stage === 'viewer read' ? 0 : 1);
                if (panels.length) { assert.equal(panels[0].disposed, true); assert.equal(panels[0].sent.length, 0); }
            } finally { viewer.dispose(); await pending; }
        }
    });
}

test('capture trust, remote and virtual guards reject before any Forge execution', async () => {
    for (const change of [state => { state.vscode.workspace.isTrusted = false; }, state => { state.vscode.workspace.isTrusted = undefined; },
        state => { state.vscode.env.remoteName = 'wsl'; }, state => { state.vscode.env.remoteName = ''; }, state => { state.vscode.workspace.workspaceFolders[0].uri.scheme = 'vscode-vfs'; }]) {
        const state = harness(); change(state); await state.monitor(); assert.equal(state.spawned.length, 0); assert.equal(state.errors.length, 1);
    }
});

test('structured settings reject shell text, missing paths and invalid numeric bounds', () => {
    const settings = harness().settings;
    const snapshot = validateSettings(settings.forgePath, settings.memoryProfileTarget, 'monitor');
    assert.equal(snapshot.intervalMs, 50); assert.equal(snapshot.timeoutMs, 60000); assert.ok(Object.isFrozen(snapshot.args));
    for (const patch of [{ args: 'shell command' }, { executable: 'target.exe' }, { cwd: '\\\\host\\share' }, { intervalMs: 9 }, { timeoutMs: 3600001 }, { args: ['bad\0arg'] }]) {
        assert.throws(() => validateSettings(forge, { ...settings.memoryProfileTarget, ...patch }, 'monitor'));
    }
    assert.throws(() => validateSettings(forge, { ...settings.memoryProfileTarget, durationMs: 1001 }, 'window'));
});

test('explicit modal precedes exact structured spawn and result waits for viewer acknowledgement', async () => {
    const state = harness(); const result = await state.monitor();
    assert.equal(state.warnings[0].options.modal, true);
    for (const pattern of [/target\.exe/, /two words/, /terminated/i, /descendants/i]) assert.match(state.warnings[0].message + state.warnings[0].options.detail, pattern);
    const capture = state.spawned[1];
    assert.deepEqual(capture.args.slice(-4), [executable, 'two words', '"literal"', '%PATH%']);
    assert.ok(capture.args.includes('--cancel-stdin'));
    assert.deepEqual(capture.options, { cwd: root, shell: false, windowsHide: true, stdio: ['pipe', 'pipe', 'pipe'] });
    assert.equal(result.viewer.rendered, true); assert.equal(result.exitCode, 0); assert.equal(state.opened.length, 1);
    assert.equal(capture.child.stdin.writableEnded, false);
});

test('missing configuration offers Open Settings without writes or subprocesses', async () => {
    const state = harness(); delete state.settings.memoryProfileTarget;
    await state.monitor(); assert.equal(state.spawned.length, 0); assert.ok(state.errors[0].actions.includes('Open Settings'));
});

test('missing target or adjacent PDB and old Forge contract never launch capture', async () => {
    for (const window of [false, true]) {
        const state = harness(); state.files.delete(window ? root + '\\target.pdb' : executable);
        await (window ? state.window() : state.monitor()); assert.equal(state.spawned.length, 0); assert.equal(state.errors.length, 1);
    }
    const state = harness(); state.oldForge(); await state.monitor();
    assert.equal(state.spawned.length, 1); assert.match(state.errors[0].message, /cancel-stdin/);
});

test('stale folder and confirmation, reentrancy and disposal cannot launch or emit stale errors', async () => {
    for (const step of ['showOpenDialog', 'showWarningMessage']) {
        const state = harness(); let release;
        state.vscode.window[step] = () => new Promise(resolve => { release = resolve; });
        const pending = state.monitor(); while (!release) await tick();
        await state.monitor(); assert.equal(state.spawned.length, 0);
        state.controller.dispose(); release(step === 'showOpenDialog' ? [state.vscode.Uri.file(root)] : 'Capture');
        await pending; assert.equal(state.spawned.length, 0); assert.equal(state.errors.length, 0); assert.equal(state.opened.length, 0);
    }
});

test('cancel and disposal close stdin, retain listener through close and never autoopen', async () => {
    for (const dispose of [false, true]) {
        const state = harness(); state.hold(); const pending = state.monitor();
        while (state.spawned.length < 2) await tick();
        assert.equal(state.cancelListeners.size, 1);
        if (dispose) state.controller.dispose(); else state.cancel();
        assert.equal(state.spawned[1].child.stdin.writableEnded, true);
        const result = await pending; assert.equal(result.cancelled, true); assert.equal(state.opened.length, 0); assert.equal(state.errors.length, 0);
        assert.equal(state.cancelListeners.size, 0);
    }
});

test('bounded overflow requests cooperative cancellation, drains and clips diagnostic tail', async () => {
    const state = harness(); state.hold(); const pending = state.monitor();
    while (state.spawned.length < 2) await tick();
    const child = state.spawned[1].child;
    child.stderr.write(Buffer.alloc(200000, 65)); child.stdout.write(Buffer.alloc(LIMITS.reportBytes + 1, 66)); child.stdout.write(Buffer.alloc(1024, 67));
    assert.equal(child.stdin.writableEnded, true);
    await pending; assert.equal(state.opened.length, 0); assert.ok(state.diagnostics.join('').length < 70000);
});

test('window failure preserves raw stdout using wx; preexisting collision stays untouched', async () => {
    const state = harness(); state.hold(); const pending = state.window();
    while (state.spawned.length < 2) await tick();
    const entry = state.spawned[1]; entry.child.stdout.write('{bad evidence'); state.close(entry, 1);
    const result = await pending; assert.equal(result.exitCode, 1); assert.equal(state.files.get(result.reportUri.fsPath).toString(), '{bad evidence'); assert.equal(state.opened.length, 0);
    const collision = harness(); const filename = root + '\\memory-profile-' + '01'.repeat(16) + '.etl.json';
    collision.files.set(filename, Buffer.from('prior report')); await collision.window();
    assert.equal(collision.files.get(filename).toString(), 'prior report'); assert.equal(collision.spawned.filter(entry => entry.args[1] === '--window').length, 0);
});

test('junction traversal and mapped drive realpath resolving to UNC are rejected', async () => {
    const state = harness();
    state.fs.realpath = async value => value === 'C:\\' ? '\\\\server\\share\\' : value;
    await assert.rejects(validateLocalPath(forge, 'file', state.fs), /local|remote|canonical/i);
    state.fs.realpath = async value => value;
    const original = state.fs.lstat; state.fs.lstat = async value => value === root ? { isSymbolicLink: () => true } : original(value);
    await assert.rejects(validateLocalPath(forge, 'file', state.fs), /link|reparse/i);
});

test('non-Windows host, rejected modal, remote picker and stale progress never execute', async () => {
    const linux = harness({ platform: 'linux' }); await linux.monitor(); assert.equal(linux.spawned.length, 0); assert.match(linux.errors[0].message, /Windows/);
    const declined = harness(); declined.vscode.window.showWarningMessage = async () => undefined;
    await declined.monitor(); assert.equal(declined.spawned.length, 0);
    const remote = harness(); remote.vscode.window.showOpenDialog = async () => [{ scheme: 'vscode-remote', fsPath: root }];
    await remote.monitor(); assert.equal(remote.spawned.length, 0);
    const state = harness(); let release;
    state.vscode.window.withProgress = (options, callback) => new Promise(resolve => { release = async () => resolve(await callback({}, state.token)); });
    const pending = state.monitor(); while (!release) await tick(); state.controller.dispose(); await release(); await pending;
    assert.equal(state.spawned.length, 0); assert.equal(state.errors.length, 0);
});

test('validated settings snapshot cannot be changed during folder or confirmation', async () => {
    const state = harness();
    state.vscode.window.showOpenDialog = async () => { state.settings.memoryProfileTarget.args[0] = 'changed'; state.settings.memoryProfileTarget.cwd = 'D:\\elsewhere'; return [state.vscode.Uri.file(root)]; };
    await state.monitor(); assert.deepEqual(state.spawned[1].args.slice(-4), [executable, 'two words', '"literal"', '%PATH%']); assert.equal(state.spawned[1].options.cwd, root);
});

test('spawn throw/error and stdin error settle once after close without opening reports', async () => {
    const thrown = harness({ spawn() { throw new Error('sync launch failure'); } }); await thrown.monitor(); assert.match(thrown.errors[0].message, /sync launch failure/);
    for (const stream of ['child', 'stdin']) {
        const state = harness(); state.hold(); const pending = state.monitor(); while (state.spawned.length < 2) await tick();
        const entry = state.spawned[1]; (stream === 'child' ? entry.child : entry.child.stdin).emit('error', new Error('launch stream failure'));
        state.close(entry, null); state.close(entry, null); await pending; assert.equal(state.opened.length, 0); assert.equal(state.errors.length, 1);
    }
});

test('monitor collision and success without owned report cannot open a prior file', async () => {
    const state = harness(); const filename = root + '\\memory-profile-' + '01'.repeat(16) + '.json';
    state.files.set(filename, Buffer.from('old evidence')); await state.monitor(); assert.equal(state.files.get(filename).toString(), 'old evidence'); assert.equal(state.spawned.length, 1);
    const missing = harness(); missing.hold(); const pending = missing.monitor(); while (missing.spawned.length < 2) await tick();
    missing.close(missing.spawned[1], 0); const result = await pending; assert.equal(result.exitCode, 0); assert.equal(missing.opened.length, 0); assert.equal(missing.errors.length, 1);
});

test('failure with a valid owned report still opens viewer after rendering', async () => {
    const state = harness(); state.hold(); const pending = state.monitor(); while (state.spawned.length < 2) await tick();
    const entry = state.spawned[1]; state.files.set(entry.args[2], report); entry.child.stdout.write(report); state.close(entry, 7);
    const result = await pending; assert.equal(result.exitCode, 7); assert.equal(result.viewer.rendered, true); assert.equal(state.warnings.length, 2);
});

test('bounded PE/PDB GUID and age preflight accepts a match and rejects mismatch before any spawn', async () => {
    const state = harness({ verifyMatchingPdb });
    const image = Buffer.alloc(1024);
    image.write('MZ'); image.writeUInt32LE(128, 60); image.writeUInt32LE(0x4550, 128);
    image.writeUInt16LE(1, 134); image.writeUInt16LE(240, 148); image.writeUInt16LE(0x20b, 152);
    image.writeUInt32LE(16, 260); image.writeUInt32LE(4096, 312); image.writeUInt32LE(28, 316);
    image.writeUInt32LE(4096, 404); image.writeUInt32LE(512, 408); image.writeUInt32LE(512, 412);
    image.writeUInt32LE(2, 524); image.writeUInt32LE(24, 528); image.writeUInt32LE(540, 536);
    image.write('RSDS', 540); image.fill(42, 544, 560); image.writeUInt32LE(1, 560);
    const pdb = Buffer.alloc(2048);
    pdb.write('Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0'); pdb.writeUInt32LE(512, 32); pdb.writeUInt32LE(4, 40);
    pdb.writeUInt32LE(16, 44); pdb.writeUInt32LE(1, 52); pdb.writeUInt32LE(2, 512);
    pdb.writeUInt32LE(2, 1024); pdb.writeUInt32LE(0, 1028); pdb.writeUInt32LE(28, 1032); pdb.writeUInt32LE(3, 1036);
    pdb.writeUInt32LE(20000404, 1536); pdb.writeUInt32LE(1, 1544); pdb.fill(42, 1548, 1564);
    state.files.set(executable, image); state.files.set(root + '\\target.pdb', pdb);
    await verifyMatchingPdb(executable, state.fs);
    for (const field of ['guid', 'age']) {
        pdb[field === 'guid' ? 1548 : 1544] = 2;
        await assert.rejects(verifyMatchingPdb(executable, state.fs), /GUID\/age/);
        await state.window(); assert.equal(state.spawned.length, 0); assert.equal(state.warnings.length, 0);
        pdb[field === 'guid' ? 1548 : 1544] = field === 'guid' ? 42 : 1;
    }
    pdb.writeUInt32LE(0xffffffff, 44);
    await assert.rejects(verifyMatchingPdb(executable, state.fs), /oversized|Invalid/);
});

test('real local Forge monitor/window, arguments, cwd, nonzero exit, cancel and disposal', {
    skip: process.platform !== 'win32' || !process.env.FORGE_MEMORY_FORGE_TEST,
    timeout: 120000
}, async context => {
    const fs = require('node:fs/promises');
    const os = require('node:os');
    const { promisify } = require('node:util');
    const { execFile } = require('node:child_process');
    const folder = await fs.mkdtemp(path.join(await fs.realpath(os.tmpdir()), 'forge-memory-capture-'));
    const localForge = path.join(folder, 'forge.exe');
    await validateLocalPath(process.env.FORGE_MEMORY_FORGE_TEST, 'file');
    await fs.copyFile(process.env.FORGE_MEMORY_FORGE_TEST, localForge, require('node:fs').constants.COPYFILE_EXCL);
    const target = process.env.FORGE_MEMORY_TARGET_TEST || path.join(folder, 'capture target.exe');
    if (!process.env.FORGE_MEMORY_TARGET_TEST) {
        const compiler = path.join(process.env.LOCALAPPDATA, 'toolchains', 'llvm-23.1.1', 'bin', 'clang-cl.exe');
        await promisify(execFile)(compiler, ['/nologo', '/O2', '/MT', '/EHsc', '/W4', '/WX', '/Z7',
            '/Fo' + path.join(folder, 'target.obj'), '/Fe' + target, path.join(__dirname, 'fixtures', 'memoryCaptureTarget.cpp'),
            '/link', '/DEBUG', '/PDB:' + target.replace(/\.exe$/i, '.pdb')], { cwd: folder, windowsHide: true, maxBuffer: 65536 });
    }
    const opened = [];
    const nativeChildren = new Set();
    let windowStderr = '';
    context.signal.addEventListener('abort', () => {
        if (nativeChildren.size === 0) return;
        console.error(`Native test aborted: folder=${folder}; live Forge PIDs=${[...nativeChildren].map(child => child.pid).join(',')}; requesting stdin EOF cancellation`);
        state.controller.dispose();
        for (const child of nativeChildren) child.stdin.end();
    }, { once: true });
    const viewer = { async open(uri) { const raw = JSON.parse(await fs.readFile(uri.fsPath, 'utf8')); assert.equal(raw.targetPath.toLowerCase(), target.toLowerCase()); opened.push(raw); return { rendered: true, mode: raw.mode }; } };
    function nativeState(extra = {}) {
        const next = harness({ fs, randomBytes: require('node:crypto').randomBytes, verifyMatchingPdb, ...extra, spawn(command, args, options) {
            context.signal.throwIfAborted();
            const child = (extra.spawn || require('node:child_process').spawn)(command, args, options);
            nativeChildren.add(child);
            child.once('close', () => nativeChildren.delete(child));
            console.error(`Native ${args[1]} spawned: Forge PID=${child.pid}; output=${args[2] || 'help'}`);
            if (args[1] === '--window') windowStderr = '';
            child.stderr.on('data', chunk => {
                process.stderr.write(chunk);
                if (args[1] === '--window') windowStderr = (windowStderr + chunk.toString()).slice(-65536);
            });
            return child;
        } }, viewer);
        next.settings.forgePath = localForge;
        next.vscode.window.showOpenDialog = async () => [next.vscode.Uri.file(folder)];
        return next;
    }
    let state = nativeState();
    function configure(log, duration, exitCode) { state.settings.memoryProfileTarget = { executable: target, args: [log, 'two words', '"literal"', '%PATH%', String(duration), String(exitCode)], cwd: folder, intervalMs: 10 }; }
    for (const mode of ['monitor', 'window']) {
        const log = path.join(folder, mode + '-target.log'); configure(log, 250, 0);
        const result = await (mode === 'monitor' ? state.monitor() : state.window());
        assert.equal(result?.viewer?.rendered, true, JSON.stringify(state.errors)); assert.equal(result.cancelled, false);
        const lines = (await fs.readFile(log, 'utf8')).trim().split(/\r?\n/);
        assert.equal(lines[1].toLowerCase(), folder.toLowerCase()); assert.deepEqual(lines.slice(2, 5), ['two words', '"literal"', '%PATH%']);
        if (mode === 'window') {
            assert.ok((await fs.stat(result.reportUri.fsPath.slice(0, -5))).size > 0);
            for (const stage of ['create requested', 'trace start requested', 'trace ready', 'resumed', 'stop requested', 'stop returned',
                'target exited', 'consume requested', 'consume returned', 'analyze requested', 'analyze returned', 'report requested']) {
                assert.ok(windowStderr.includes(`window: ${stage}`), `Missing native lifecycle stage: ${stage}\n${windowStderr}`);
            }
            const raw = opened.at(-1);
            const timing = raw.window;
            assert.ok(timing.traceStartRequestedQpc > 0 && timing.traceReadyQpc >= timing.traceStartRequestedQpc);
            assert.ok(timing.resumeQpc >= timing.traceReadyQpc, 'Primary resume must follow completed trace activation');
            assert.equal(raw.captureComplete, true);
            assert.equal(raw.accountingComplete, true);
            assert.equal(raw.monitoringComplete, true);
            assert.equal(raw.eventsLost, 0);
            assert.equal(raw.logBuffersLost, 0);
            assert.equal(timing.endReason, 'duration');
            assert.ok(timing.stopRequestedQpc >= timing.resumeQpc);
            assert.ok(timing.stopReturnedQpc >= timing.stopRequestedQpc);
            assert.equal(timing.childContinuedAfterWindow, timing.childExitQpc > timing.stopReturnedQpc);
            const returned = /window: stop returned; childPid=\d+; qpc=(\d+)/.exec(windowStderr);
            assert.equal(Number(returned?.[1]), timing.stopReturnedQpc);
            assert.equal(raw.monitor.timeline[0].phase, 'preResume');
            assert.ok(raw.monitor.timeline[0].queryEndQpc <= timing.resumeQpc);
            for (const sample of raw.monitor.timeline.slice(1)) {
                assert.ok(sample.queryStartQpc >= timing.resumeQpc && sample.queryEndQpc >= sample.queryStartQpc);
                assert.ok(sample.queryEndQpc <= timing.childExitQpc);
                if (sample.phase === 'detail') assert.ok(sample.queryEndQpc <= timing.stopRequestedQpc);
                else {
                    assert.equal(sample.phase, 'afterWindow');
                    assert.ok(sample.queryStartQpc >= timing.stopReturnedQpc);
                    assert.equal(timing.childContinuedAfterWindow, true);
                }
            }
            assert.ok(raw.monitor.timeline.some(sample => sample.phase === 'detail'));
            if (timing.childContinuedAfterWindow) assert.ok(raw.monitor.timeline.some(sample => sample.phase === 'afterWindow'));
            console.log(`Native window boundaries: STOP=${timing.stopLatencyMs}ms; childContinued=${timing.childContinuedAfterWindow}; phases=${[...new Set(raw.monitor.timeline.map(sample => sample.phase))].join(',')}`);
        }
        console.log(`Native ${mode}: ${result.reportUri.fsPath}; exit=${result.exitCode}; samples=${opened.at(-1).monitor.sampleCount}`);
    }
    assert.equal(await fs.stat(path.join(folder, 'forge.pdb')).then(() => true, () => false), false);
    console.log(`Native Forge without runtime PDB: ${localForge}`);
    configure(path.join(folder, 'nonzero.log'), 100, 7);
    const failed = await state.monitor(); assert.notEqual(failed.exitCode, 0); assert.equal(failed.viewer.rendered, true);
    state.controller.dispose();
    for (const [mode, dispose] of [['monitor', false], ['monitor', true], ['window', false], ['window', true]]) {
        state = nativeState();
        const log = path.join(folder, mode + (dispose ? '-dispose.log' : '-cancel.log')); configure(log, 60000, 0);
        const pending = mode === 'monitor' ? state.monitor() : state.window(); let lines;
        try {
            const deadline = Date.now() + 10000;
            while (Date.now() < deadline) {
                try { lines = (await fs.readFile(log, 'utf8')).trim().split(/\r?\n/); if (lines.length >= 7) break; } catch {}
                await new Promise(resolve => setTimeout(resolve, 10));
            }
            assert.ok(lines?.length >= 7, 'Owned target did not log startup');
            if (dispose) state.controller.dispose(); else state.cancel();
            const result = await pending; assert.equal(result.cancelled, true); assert.equal(result.viewer, undefined);
            assert.throws(() => process.kill(Number(lines[0]), 0), /ESRCH/);
            const raw = JSON.parse(await fs.readFile(result.reportUri.fsPath, 'utf8')); assert.equal(raw.monitoringComplete, false);
            console.log(`Native ${mode} ${dispose ? 'dispose' : 'cancel'}: ${result.reportUri.fsPath}; PID ${lines[0]} absent`);
        } finally { state.controller.dispose(); await pending; }
    }
    let collisionPath;
    const fsSync = require('node:fs');
    state = nativeState({ spawn(command, args, options) {
        if (args[1] === '--monitor') { collisionPath = args[2]; fsSync.writeFileSync(collisionPath, 'prior evidence', { flag: 'wx' }); }
        return require('node:child_process').spawn(command, args, options);
    } });
    configure(path.join(folder, 'collision-target.log'), 100, 0);
    const collision = await state.monitor();
    assert.notEqual(collision.exitCode, 0); assert.equal(collision.viewer, undefined);
    assert.equal(await fs.readFile(collisionPath, 'utf8'), 'prior evidence');
    assert.equal(await fs.stat(path.join(folder, 'collision-target.log')).then(() => true, () => false), false);
    state.controller.dispose();
    console.log(`Native raced CREATE_NEW collision preserved: ${collisionPath}`);
    assert.equal(nativeChildren.size, 0, 'Native test must leave no owned Forge pipe process');
});