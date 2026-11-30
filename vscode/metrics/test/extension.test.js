'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { activate, processTarget, cpuPercent, linuxStat, startSampler, runningProcesses } = require('../extension');
const manifest = require('../package.json');

test('requests startup activation to register task process listeners early', () => {
    assert.ok(manifest.activationEvents.includes('*'));
});

test('contributes saved CPU profile comparison command and view', () => {
    assert.ok(manifest.contributes.commands.some(command => command.command === 'forgeMetrics.compareCpuProfiles'));
    assert.ok(manifest.contributes.views.explorer.some(view => view.id === 'forgeMetrics.cpuComparison'));
});

test('follows the launched process through PID, samples, exit, and session end', () => {
    const listeners = {};
    const panels = [];
    const status = {
        show() { this.visible = true; }, hide() { this.visible = false; }, dispose() {}
    };
    const samples = [];
    const vscode = {
        StatusBarAlignment: { Right: 2 },
        ViewColumn: { Beside: 2 },
        debug: {
            activeDebugSession: undefined,
            registerDebugAdapterTrackerFactory(type, factory) { listeners.tracker = factory; return { dispose() {} }; },
            onDidStartDebugSession(callback) { listeners.start = callback; return { dispose() {} }; },
            onDidChangeActiveDebugSession(callback) { listeners.change = callback; return { dispose() {} }; },
            onDidTerminateDebugSession(callback) { listeners.terminate = callback; return { dispose() {} }; }
        },
        window: {
            createStatusBarItem() { return status; },
            createWebviewPanel() {
                const panel = {
                    webview: {
                        postMessage(message) { this.lastMessage = message; },
                        onDidReceiveMessage(callback) { listeners.panelMessage = callback; return { dispose() {} }; }
                    },
                    onDidDispose() { return { dispose() {} }; },
                    reveal() { this.revealed = true; }
                };
                panels.push(panel);
                return panel;
            }
        },
        commands: { registerCommand(name, callback) { listeners[name] = callback; return { dispose() {} }; } }
    };
    const context = { subscriptions: [] };
    activate(context, vscode, (pid, onSample, onEnd) => {
        const entry = { pid, onSample, onEnd, stopped: false };
        samples.push(entry);
        return () => { entry.stopped = true; };
    });
    assert.equal(status.visible, true);
    assert.match(status.text, /Process metrics/);
    assert.equal(status.command, 'forgeMetrics.monitorProcess');
    const session = { id: 'one', name: 'solver', configuration: { request: 'launch', program: 'solver.exe' } };
    vscode.debug.activeDebugSession = session;
    const tracker = listeners.tracker.createDebugAdapterTracker(session);
    listeners.start(session);
    assert.equal(panels.length, 1);
    listeners.panelMessage('ready');
    assert.match(panels[0].webview.lastMessage.reason, /Waiting for the debugger/);
    assert.match(status.text, /waiting for PID/);
    assert.equal(samples.length, 0);

    tracker.onDidSendMessage({ type: 'event', event: 'process', body: { name: 'solver.exe', systemProcessId: 42 } });
    assert.equal(samples.length, 0);
    tracker.onDidSendMessage({ type: 'event', event: 'process', body: { name: 'solver.exe', systemProcessId: 42, isLocalProcess: true } });
    assert.equal(samples[0].pid, 42);
    samples[0].onSample({ cpu: 198.7, rssBytes: 64 * 1048576 });
    assert.match(status.text, /CPU 199%  RAM 64 MB/);
    assert.equal(panels[0].webview.lastMessage.pid, 42);
    assert.equal(panels[0].webview.lastMessage.history.length, 1);
    tracker.onDidSendMessage({ type: 'event', event: 'exited', body: { exitCode: 0 } });
    assert.equal(samples[0].stopped, true);
    assert.match(status.text, /Process exited/);
    listeners.terminate(session);
    assert.equal(status.visible, true);
    assert.equal(status.command, 'forgeMetrics.show');
    assert.equal(panels[0].webview.lastMessage.reason, 'Process exited');
    assert.equal(panels[0].webview.lastMessage.history.length, 1);
    assert.equal(panels[0].webview.lastMessage.pid, 42);
    assert.equal(panels[0].webview.lastMessage.rssBytes, 64 * 1048576);
    assert.match(panels[0].webview.html, /Select process\.\.\./);

    const missingPidSession = { id: 'two', name: 'no PID', configuration: { request: 'launch' } };
    vscode.debug.activeDebugSession = missingPidSession;
    listeners.tracker.createDebugAdapterTracker(missingPidSession);
    listeners.start(missingPidSession);
    listeners.terminate(missingPidSession);
    assert.match(panels[0].webview.lastMessage.reason, /ended without a process ID/);
    assert.equal(panels[0].webview.lastMessage.history.length, 0);
});

test('opens graphs for opted-in process tasks but ignores shells, builds, and prelaunch tasks', () => {
    const listeners = {};
    const samples = [];
    const panels = [];
    const status = { show() {}, dispose() {} };
    const vscode = {
        StatusBarAlignment: { Right: 2 },
        ViewColumn: { Beside: 2 },
        debug: {
            activeDebugSession: undefined,
            registerDebugAdapterTrackerFactory(type, factory) { listeners.tracker = factory; return { dispose() {} }; },
            onDidStartDebugSession() { return { dispose() {} }; },
            onDidChangeActiveDebugSession() { return { dispose() {} }; },
            onDidTerminateDebugSession() { return { dispose() {} }; }
        },
        tasks: {
            onDidStartTaskProcess(callback) { listeners.taskStart = callback; return { dispose() {} }; },
            onDidEndTaskProcess(callback) { listeners.taskEnd = callback; return { dispose() {} }; }
        },
        workspace: {
            getConfiguration() { return { get() { return [{ preLaunchTask: 'Metrics: build' }]; } }; }
        },
        window: {
            createStatusBarItem() { return status; },
            createWebviewPanel() {
                const panel = {
                    webview: {
                        postMessage(message) { this.lastMessage = message; },
                        onDidReceiveMessage() { return { dispose() {} }; }
                    },
                    onDidDispose() { return { dispose() {} }; },
                    reveal() { this.revealed = true; }
                };
                panels.push(panel);
                return panel;
            }
        },
        commands: { registerCommand() { return { dispose() {} }; } }
    };
    activate({ subscriptions: [] }, vscode, (pid, onSample) => {
        const sample = { pid, onSample, stopped: false };
        samples.push(sample);
        return () => { sample.stopped = true; };
    });
    function start(name, type, pid) {
        const execution = { task: { name, definition: { type } } };
        listeners.taskStart({ execution, processId: pid });
        return execution;
    }
    start('build', 'process', 20);
    start('Metrics: shell', 'shell', 21);
    start('Metrics: build', 'process', 22);
    start('Metrics: bad PID', 'process', 0);
    assert.equal(samples.length, 0);
    assert.equal(panels.length, 0);

    const debugSession = { id: 'debug', name: 'other program', configuration: { request: 'launch' } };
    vscode.debug.activeDebugSession = debugSession;
    listeners.tracker.createDebugAdapterTracker(debugSession);
    const execution = start('Metrics: solver', 'process', 42);
    assert.equal(samples[0].pid, 42);
    assert.equal(panels.length, 1);
    assert.equal(panels[0].webview.lastMessage.pid, 42);
    assert.equal(status.command, 'forgeMetrics.show');
    samples[0].onSample({ cpu: 80, rssBytes: 16 * 1048576 });
    listeners.taskEnd({ execution });
    assert.equal(samples[0].stopped, true);
    assert.match(status.text, /Process exited/);
    assert.equal(panels[0].webview.lastMessage.pid, 42);
    assert.equal(panels[0].webview.lastMessage.history.length, 1);
});

test('monitors a process without a debug session and stops the previous sampler when switching', async () => {
    const listeners = {};
    const status = { show() { this.visible = true; }, dispose() {} };
    const samples = [];
    let answer = '42';
    const vscode = {
        StatusBarAlignment: { Right: 2 },
        debug: {
            activeDebugSession: undefined,
            registerDebugAdapterTrackerFactory() { return { dispose() {} }; },
            onDidStartDebugSession() { return { dispose() {} }; },
            onDidChangeActiveDebugSession() { return { dispose() {} }; },
            onDidTerminateDebugSession() { return { dispose() {} }; }
        },
        window: {
            createStatusBarItem() { return status; },
            async showQuickPick(choices) { return choices.find(choice => choice.pid === Number(answer)); },
            async showInputBox() { return answer; }
        },
        commands: { registerCommand(name, callback) { listeners[name] = callback; return { dispose() {} }; } }
    };
    const context = { subscriptions: [] };
    activate(context, vscode, (pid, onSample, onEnd) => {
        const entry = { pid, onSample, onEnd, stopped: false };
        samples.push(entry);
        return () => { entry.stopped = true; };
    }, async () => [{ pid: 42, name: 'solver' }, { pid: 43, name: 'second' }]);
    await listeners['forgeMetrics.monitorProcess']();
    assert.equal(samples[0].pid, 42);
    samples[0].onSample({ cpu: 50, rssBytes: 32 * 1048576 });
    assert.match(status.text, /CPU 50%  RAM 32 MB/);
    assert.equal(status.command, 'forgeMetrics.show');

    answer = '43';
    await listeners['forgeMetrics.monitorProcess']();
    assert.equal(samples[0].stopped, true);
    assert.equal(samples[1].pid, 43);
    samples[1].onSample({ cpu: 75, rssBytes: 48 * 1048576 });
    samples[1].onEnd('Cannot read process metrics. Check permissions or select another process.');
    assert.match(status.text, /unavailable/);
    assert.match(status.tooltip, /Check permissions or select another process/);
    assert.equal(status.command, 'forgeMetrics.show');
    assert.equal(status.tooltip.includes('PID 43'), true);
    context.subscriptions.at(-1).dispose();
    assert.equal(samples[1].stopped, true);
});

test('falls back to entering a PID when the process list is unavailable', async () => {
    const listeners = {};
    const vscode = {
        StatusBarAlignment: { Right: 2 },
        debug: {
            registerDebugAdapterTrackerFactory() { return { dispose() {} }; },
            onDidStartDebugSession() { return { dispose() {} }; },
            onDidChangeActiveDebugSession() { return { dispose() {} }; },
            onDidTerminateDebugSession() { return { dispose() {} }; }
        },
        window: {
            createStatusBarItem() { return { show() {}, dispose() {} }; },
            async showQuickPick(choices) { return choices[0]; },
            async showInputBox() { return '75'; }
        },
        commands: { registerCommand(name, callback) { listeners[name] = callback; return { dispose() {} }; } }
    };
    const samples = [];
    activate({ subscriptions: [] }, vscode, (pid) => { samples.push(pid); return () => {}; },
        async () => { throw new Error('Process list unavailable'); });
    await listeners['forgeMetrics.monitorProcess']();
    assert.deepEqual(samples, [75]);
});

test('uses the locally launched debuggee PID, not a debugger or terminal PID', () => {
    assert.deepEqual(processTarget({ type: 'event', event: 'process', body: {
        name: 'solver.exe', systemProcessId: 1234, isLocalProcess: true, startMethod: 'launch'
    } }), { pid: 1234, name: 'solver.exe' });
});

test('does not guess a process when PID or locality is unknown', () => {
    for (const body of [
        { name: 'solver.exe', isLocalProcess: true },
        { name: 'solver.exe', systemProcessId: 1234 },
        { name: 'solver.exe', systemProcessId: 1234, isLocalProcess: false },
        { name: 'solver.exe', systemProcessId: 0, isLocalProcess: true }
    ]) {
        assert.equal(processTarget({ type: 'event', event: 'process', body }), undefined);
    }
    assert.equal(processTarget({ type: 'event', event: 'thread', body: { systemProcessId: 1234 } }), undefined);
});

test('CPU percent uses one logical core as 100 percent', () => {
    assert.equal(cpuPercent({ identity: 'a', cpuMs: 1000, timeMs: 1000 },
        { identity: 'a', cpuMs: 3000, timeMs: 2000 }), 200);
    assert.equal(cpuPercent(undefined, { identity: 'a', cpuMs: 1, timeMs: 1 }), undefined);
    assert.equal(cpuPercent({ identity: 'a', cpuMs: 1, timeMs: 1 },
        { identity: 'b', cpuMs: 2, timeMs: 2 }), undefined);
});

test('Linux process stat parses names containing spaces and parentheses', () => {
    const fields = Array(22).fill('0');
    fields[0] = 'R';
    fields[11] = '15';
    fields[12] = '25';
    fields[19] = '123456';
    fields[21] = '10';
    assert.deepEqual(linuxStat(`123 (my (solver)) ${fields.join(' ')}`, 4096),
        { ticks: 40, identity: '123456', rssBytes: 40960 });
});

test('samples the current process and can stop cleanly', async () => {
    await new Promise((resolve, reject) => {
        const deadline = setTimeout(() => { stop(); reject(new Error('No process sample')); }, 20000);
        const stop = startSampler(process.pid, sample => {
            clearTimeout(deadline);
            stop();
            try {
                assert.ok(sample.rssBytes > 0);
                assert.equal(sample.cpu, undefined);
                resolve();
            } catch (error) { reject(error); }
        }, reason => { clearTimeout(deadline); stop(); reject(new Error(reason)); });
    });
});

test('lists local processes for the picker', { skip: !['win32', 'linux'].includes(process.platform) }, async () => {
    const processes = await runningProcesses();
    assert.ok(processes.some(entry => entry.pid === process.pid && typeof entry.name === 'string'));
});