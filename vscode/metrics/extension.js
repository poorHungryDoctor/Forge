'use strict';

const { randomBytes } = require('node:crypto');
const { execFile, spawn } = require('node:child_process');
const { readFile } = require('node:fs/promises');
const { createInterface } = require('node:readline');
const { promisify } = require('node:util');
const { createMemoryProfileController } = require('./memoryViewer');
const { createMemoryCaptureController } = require('./memoryCapture');
const { createCpuProfileController } = require('./cpuViewer');

const runFile = promisify(execFile);

function processTarget(message) {
    if (message?.type !== 'event' || message.event !== 'process') {
        return undefined;
    }
    const { systemProcessId, isLocalProcess, name } = message.body ?? {};
    if (isLocalProcess !== true || !Number.isSafeInteger(systemProcessId) || systemProcessId <= 0) {
        return undefined;
    }
    return { pid: systemProcessId, name: typeof name === 'string' ? name : '' };
}

function cpuPercent(previous, current) {
    if (!previous || current.identity !== previous.identity || current.timeMs <= previous.timeMs) {
        return undefined;
    }
    const delta = current.cpuMs - previous.cpuMs;
    return delta >= 0 ? 100 * delta / (current.timeMs - previous.timeMs) : undefined;
}

function linuxStat(text, pageSize) {
    const end = text.lastIndexOf(') ');
    if (end < 0) throw new Error('Invalid /proc process stat');
    const fields = text.slice(end + 2).trim().split(/\s+/);
    if (fields.length < 22 || fields[0] === 'Z') throw new Error('Process exited');
    return {
        ticks: Number(fields[11]) + Number(fields[12]),
        identity: fields[19],
        rssBytes: Number(fields[21]) * pageSize
    };
}

function startLinuxSampler(pid, onSample, onEnd) {
    let stopped = false;
    let previous;
    let identity;
    let timer;
    async function begin() {
        try {
            const [ticks, pages] = await Promise.all([
                runFile('getconf', ['CLK_TCK']), runFile('getconf', ['PAGESIZE'])
            ]);
            if (stopped) return;
            const ticksPerSecond = Number(ticks.stdout.trim());
            const pageSize = Number(pages.stdout.trim());
            if (!(ticksPerSecond > 0) || !(pageSize > 0)) throw new Error('Invalid Linux clock tick or page size');
            async function sample() {
                if (stopped) return;
                try {
                    const stat = linuxStat(await readFile(`/proc/${pid}/stat`, 'utf8'), pageSize);
                    if (identity && stat.identity !== identity) throw new Error('Process exited');
                    identity = stat.identity;
                    const current = {
                        identity: stat.identity,
                        cpuMs: stat.ticks * 1000 / ticksPerSecond,
                        rssBytes: stat.rssBytes,
                        timeMs: performance.now()
                    };
                    onSample({ cpu: cpuPercent(previous, current), rssBytes: current.rssBytes });
                    previous = current;
                    timer = setTimeout(sample, 1000);
                } catch (error) {
                    if (!stopped) onEnd(error.message);
                }
            }
            await sample();
        } catch (error) {
            if (!stopped) onEnd(error.message);
        }
    }
    void begin();
    return () => { stopped = true; clearTimeout(timer); };
}

function startWindowsSampler(pid, onSample, onEnd) {
    let stopped = false;
    let previous;
    let identity;
    const script = `
        $ErrorActionPreference = 'Stop'
        try {
            while ($true) {
                $p = Get-Process -Id ${pid} -ErrorAction Stop
                [pscustomobject]@{
                    identity = $p.StartTime.ToUniversalTime().Ticks.ToString()
                    cpuMs = $p.TotalProcessorTime.TotalMilliseconds
                    rssBytes = $p.WorkingSet64
                } | ConvertTo-Json -Compress
                Start-Sleep -Milliseconds 1000
            }
        } catch { exit 1 }
    `;
    const child = spawn('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command', script], {
        windowsHide: true, shell: false, stdio: ['ignore', 'pipe', 'ignore']
    });
    const lines = createInterface({ input: child.stdout });
    lines.on('line', line => {
        if (stopped) return;
        try {
            const raw = JSON.parse(line);
            if (identity && raw.identity !== identity) {
                onEnd('Process exited');
                return;
            }
            identity = raw.identity;
            const current = { ...raw, timeMs: performance.now() };
            onSample({ cpu: cpuPercent(previous, current), rssBytes: current.rssBytes });
            previous = current;
        } catch { onEnd('Cannot read process metrics'); }
    });
    child.on('error', error => { if (!stopped) onEnd(error.message); });
    child.on('close', () => {
        if (!stopped) onEnd(identity ? 'Process exited' : 'Cannot read process metrics. Check permissions or select another process.');
    });
    return () => { stopped = true; lines.close(); child.kill(); };
}

function startSampler(pid, onSample, onEnd) {
    if (!Number.isSafeInteger(pid) || pid <= 0) throw new Error('Invalid process ID');
    if (process.platform === 'win32') return startWindowsSampler(pid, onSample, onEnd);
    if (process.platform === 'linux') return startLinuxSampler(pid, onSample, onEnd);
    throw new Error(`Unsupported platform: ${process.platform}`);
}

async function runningProcesses() {
    if (process.platform === 'win32') {
        const { stdout } = await runFile('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command',
            'Get-Process | Select-Object Id, ProcessName | ConvertTo-Json -Compress']);
        const entries = JSON.parse(stdout);
        return (Array.isArray(entries) ? entries : [entries]).map(entry => ({ pid: entry.Id, name: entry.ProcessName }));
    }
    if (process.platform === 'linux') {
        const { stdout } = await runFile('ps', ['-eo', 'pid=,comm=']);
        return stdout.split('\n').map(line => line.trim().match(/^(\d+)\s+(.+)$/))
            .filter(Boolean).map(match => ({ pid: Number(match[1]), name: match[2] }));
    }
    return [];
}

function activate(context, vscode = require('vscode'), sampleProcess = startSampler, listProcesses = runningProcesses) {
    const sessions = new Map();
    const status = vscode.window.createStatusBarItem('forgeMetrics.status', vscode.StatusBarAlignment.Right, 50);
    status.name = 'Forge Process Metrics';
    status.command = 'forgeMetrics.show';
    context.subscriptions.push(status);
    let panel;
    let focusedTask;
    let completed;

    function current() {
        if (focusedTask && sessions.has(focusedTask)) return sessions.get(focusedTask);
        const active = vscode.debug.activeDebugSession;
        return completed || (active && sessions.get(active.id)) || Array.from(sessions.values()).at(-1);
    }

    function publish() {
        const state = current();
        if (!state) {
            status.text = '$(pulse) Process metrics';
            status.tooltip = 'Click to monitor a process';
            status.command = 'forgeMetrics.monitorProcess';
            status.show();
        } else {
            status.text = state.pid
                ? `$(pulse) CPU ${state.cpu === undefined ? '--' : `${Math.round(state.cpu)}%`}  RAM ${state.rssBytes === undefined ? '--' : `${(state.rssBytes / 1048576).toFixed(0)} MB`}`
                : state.reason.startsWith('Waiting for the debugger to report its process ID')
                    ? '$(pulse) Process metrics: waiting for PID'
                    : state.reason === 'Process exited' ? '$(pulse) Process exited' : '$(pulse) Process metrics: unavailable';
            status.tooltip = `${state.session.name}\n${state.pid || state.lastPid ? `PID ${state.pid || state.lastPid}` : 'No process PID'}\n${state.reason || 'CPU: percent of one core; RAM: resident memory for this process only'}\nClick for history or select a process in the graph view`;
            status.command = 'forgeMetrics.show';
            status.show();
        }
        if (panel) void panel.webview.postMessage(state ? {
            name: state.name || state.session.name, pid: state.pid || state.lastPid, cpu: state.cpu,
            rssBytes: state.rssBytes, reason: state.reason, history: state.history
        } : { reason: 'No process selected', history: [] });
    }

    function ensure(session) {
        if (!sessions.has(session.id)) {
            sessions.set(session.id, { session, history: [], reason: 'Waiting for the debugger to report its process ID. Select the process below if no PID appears.' });
        }
        return sessions.get(session.id);
    }

    function track(session, pid, name) {
        const state = ensure(session);
        if (state.pid === pid && state.stop) return;
        completed = undefined;
        state.stop?.();
        state.pid = pid;
        state.lastPid = pid;
        state.name = name;
        state.cpu = undefined;
        state.rssBytes = undefined;
        state.reason = 'Sampling process';
        state.history = [];
        const identity = {};
        state.identity = identity;
        try {
            state.stop = sampleProcess(pid, sample => {
                if (state.identity !== identity) return;
                state.cpu = sample.cpu;
                state.rssBytes = sample.rssBytes;
                state.history.push({ cpu: sample.cpu, rssBytes: sample.rssBytes });
                if (state.history.length > 90) state.history.shift();
                publish();
            }, reason => {
                if (state.identity !== identity) return;
                state.stop?.();
                state.stop = undefined;
                state.identity = undefined;
                state.pid = undefined;
                state.reason = reason;
                publish();
            });
        } catch (error) {
            state.pid = undefined;
            state.reason = error.message;
        }
        publish();
    }

    context.subscriptions.push(vscode.debug.registerDebugAdapterTrackerFactory('*', {
        createDebugAdapterTracker(session) {
            if (session.configuration.request !== 'launch') return undefined;
            ensure(session);
            publish();
            return {
                onDidSendMessage(message) {
                    if (message?.type === 'event' && message.event === 'exited') {
                        const state = sessions.get(session.id);
                        if (state) {
                            state.stop?.();
                            state.stop = undefined;
                            state.identity = undefined;
                            state.pid = undefined;
                            state.reason = 'Process exited';
                            publish();
                        }
                    }
                    const target = processTarget(message);
                    if (target) track(session, target.pid, target.name);
                }
            };
        }
    }));
    context.subscriptions.push(vscode.debug.onDidStartDebugSession(session => {
        if (session.configuration.request === 'launch') { completed = undefined; focusedTask = undefined; ensure(session); publish(); show(); }
    }));
    context.subscriptions.push(vscode.debug.onDidChangeActiveDebugSession(publish));
    context.subscriptions.push(vscode.debug.onDidTerminateDebugSession(session => {
        const state = sessions.get(session.id);
        state?.stop?.();
        if (state) completed = { ...state, stop: undefined, pid: undefined, reason: state.stop ? 'Process exited' : state.reason.startsWith('Waiting for the debugger') ? 'Debug session ended without a process ID. Select the process below next time.' : state.reason };
        sessions.delete(session.id);
        publish();
    }));
    if (vscode.tasks) {
        context.subscriptions.push(vscode.tasks.onDidStartTaskProcess(({ execution, processId }) => {
            const task = execution.task;
            if (task.definition.type !== 'process' || !task.name.startsWith('Metrics: ')) return;
            const configurations = vscode.workspace.getConfiguration('launch', task.scope?.uri).get('configurations', []);
            if (configurations.some(configuration => configuration.preLaunchTask === task.name)) return;
            if (!Number.isSafeInteger(processId) || processId <= 0) return;
            focusedTask = execution;
            track({ id: execution, name: task.name }, processId, task.name.slice('Metrics: '.length));
            show();
        }));
        context.subscriptions.push(vscode.tasks.onDidEndTaskProcess(({ execution }) => {
            const state = sessions.get(execution);
            state?.stop?.();
            if (state) completed = { ...state, stop: undefined, pid: undefined, reason: state.stop ? 'Process exited' : state.reason };
            sessions.delete(execution);
            if (focusedTask === execution) focusedTask = undefined;
            publish();
        }));
    }
    async function enterPid() {
        const active = vscode.debug.activeDebugSession;
        const session = active && sessions.has(active.id) ? active
            : { id: 'forgeMetrics.manual', name: 'Selected process' };
        const answer = await vscode.window.showInputBox({
            title: 'Monitor process', prompt: 'Process ID (PID) on this machine',
            validateInput: value => /^[1-9]\d*$/.test(value) && Number.isSafeInteger(Number(value)) ? undefined : 'Enter a positive process ID'
        });
        if (answer) track(session, Number(answer), session.configuration?.program || session.name);
    }
    async function monitorProcess() {
        let processes;
        try { processes = await listProcesses(); } catch { processes = []; }
        const choices = processes.filter(entry => Number.isSafeInteger(entry.pid) && entry.pid > 0 && entry.name)
            .sort((left, right) => left.name.localeCompare(right.name))
            .map(entry => ({ label: entry.name, description: `PID ${entry.pid}`, pid: entry.pid }));
        const selected = await vscode.window.showQuickPick([
            { label: '$(edit) Enter PID...', description: 'Use a process ID directly' }, ...choices
        ], { title: 'Monitor process', placeHolder: 'Search by process name or PID', matchOnDescription: true });
        if (!selected) return;
        if (!selected.pid) { await enterPid(); return; }
        const active = vscode.debug.activeDebugSession;
        const session = active && sessions.has(active.id) ? active
            : { id: 'forgeMetrics.manual', name: 'Selected process' };
        track(session, selected.pid, selected.label);
    }
    context.subscriptions.push(vscode.commands.registerCommand('forgeMetrics.monitorProcess', monitorProcess));
    context.subscriptions.push(vscode.commands.registerCommand('forgeMetrics.selectPid', enterPid));
    function show() {
        if (panel) { panel.reveal(); return; }
        panel = vscode.window.createWebviewPanel('forgeMetrics.history', 'Forge Process Metrics', vscode.ViewColumn.Beside, { enableScripts: true });
        panel.webview.html = historyHtml(panel.webview, randomBytes(16).toString('hex'));
        panel.webview.onDidReceiveMessage(message => {
            if (message === 'ready') publish();
            if (message === 'monitor') void monitorProcess();
        }, undefined, context.subscriptions);
        panel.onDidDispose(() => { panel = undefined; }, undefined, context.subscriptions);
        publish();
    }
    context.subscriptions.push(vscode.commands.registerCommand('forgeMetrics.show', show));
    const memoryViewer = createMemoryProfileController(context, vscode);
    const cpuViewer = createCpuProfileController(context, vscode);
    const memoryCapture = createMemoryCaptureController(context, vscode, memoryViewer, { cpuViewer });
    context.subscriptions.push({ dispose: () => { for (const state of sessions.values()) state.stop?.(); sessions.clear(); } });
    publish();
    return { memoryViewer, memoryCapture, cpuViewer };
}

function historyHtml(webview, nonce) {
    return `<!DOCTYPE html>
<html lang="en"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'nonce-${nonce}'; script-src 'nonce-${nonce}';">
<style nonce="${nonce}">
body { font-family: var(--vscode-font-family); color: var(--vscode-foreground); background: var(--vscode-editor-background); margin: 0; padding: 20px; }
header { display: flex; flex-wrap: wrap; justify-content: space-between; align-items: baseline; gap: 8px; border-bottom: 1px solid var(--vscode-panel-border); padding-bottom: 12px; }
h1 { font-size: 16px; font-weight: 600; margin: 0; overflow-wrap: anywhere; }
#monitor { color: var(--vscode-button-foreground); background: var(--vscode-button-background); border: 0; padding: 6px 10px; cursor: pointer; }
#monitor:hover { background: var(--vscode-button-hoverBackground); }
#pid, #reason { color: var(--vscode-descriptionForeground); }
section { margin-top: 22px; }
.label { display: flex; justify-content: space-between; align-items: baseline; gap: 12px; }
h2 { font-size: 13px; font-weight: 600; margin: 0; }
output { font-size: 20px; font-variant-numeric: tabular-nums; white-space: nowrap; }
canvas { display: block; width: 100%; height: 110px; margin-top: 10px; border-bottom: 1px solid var(--vscode-panel-border); }
small { color: var(--vscode-descriptionForeground); display: block; margin-top: 5px; }
</style></head><body>
<header><h1 id="name">Process metrics</h1><button id="monitor" type="button">Select process...</button><span id="pid"></span></header>
<p id="reason"></p>
<section><div class="label"><h2>CPU</h2><output id="cpu">--</output></div><canvas id="cpuChart" aria-label="CPU history"></canvas><small>Percent of one logical core. Multithreaded programs can exceed 100%.</small></section>
<section><div class="label"><h2>Resident memory</h2><output id="ram">--</output></div><canvas id="ramChart" aria-label="Resident memory history"></canvas><small>Current process only. Last 90 samples at one-second intervals.</small></section>
<script nonce="${nonce}">
const vscode = acquireVsCodeApi();
document.getElementById('monitor').addEventListener('click', () => vscode.postMessage('monitor'));
function plot(id, values, color) {
    const canvas = document.getElementById(id);
    const ratio = devicePixelRatio || 1;
    const width = canvas.clientWidth;
    const height = canvas.clientHeight;
    canvas.width = width * ratio; canvas.height = height * ratio;
    const ctx = canvas.getContext('2d');
    ctx.scale(ratio, ratio);
    const max = Math.max(1, ...values.filter(Number.isFinite));
    ctx.strokeStyle = color; ctx.lineWidth = 2; ctx.beginPath();
    values.forEach((value, index) => {
        if (!Number.isFinite(value)) return;
        const x = values.length > 1 ? index * width / (values.length - 1) : width;
        const y = height - 5 - value / max * (height - 10);
        if (index === 0 || !Number.isFinite(values[index - 1])) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
    });
    ctx.stroke();
}
let last = { history: [] };
function render(data) {
    last = data;
    document.getElementById('name').textContent = data.name || 'Process metrics';
    document.getElementById('pid').textContent = data.pid ? 'PID ' + data.pid : '';
    document.getElementById('reason').textContent = data.reason || '';
    document.getElementById('cpu').textContent = Number.isFinite(data.cpu) ? data.cpu.toFixed(0) + '%' : '--';
    document.getElementById('ram').textContent = Number.isFinite(data.rssBytes) ? (data.rssBytes / 1048576).toFixed(1) + ' MB' : '--';
    plot('cpuChart', data.history.map(sample => sample.cpu), '#4ca6a8');
    plot('ramChart', data.history.map(sample => sample.rssBytes / 1048576), '#d79354');
}
window.addEventListener('message', event => render(event.data));
window.addEventListener('resize', () => render(last));
vscode.postMessage('ready');
</script></body></html>`;
}

module.exports = { activate, processTarget, startSampler, cpuPercent, linuxStat, runningProcesses };