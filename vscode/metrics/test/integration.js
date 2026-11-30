'use strict';

const assert = require('node:assert/strict');
const vscode = require('vscode');
const fixture = require('./fixtures/memoryWindow.json');

async function cpuSavedView(extension, folder) {
    const profileUri = vscode.Uri.joinPath(folder.uri, 'cpu-profile.json');
    const report = { schemaVersion: 3, mode: 'cpu', targetPath: 'C:\\work\\fixture.exe', targetPid: 42,
        targetComplete: false, targetRunningAtTraceStop: true, targetExitCode: null, stopReason: 'duration',
        captureComplete: true, analysisComplete: true, eventsLost: 0, buffersLost: 0, samplePeriodUs: 1000,
        threadBreakdownComplete: true, callPathAnalysisComplete: true, sourceLocationBasis: 'function-start',
        sourceError: null, numaTopologyComplete: true, numaError: null,
        numaNodes: [{ id: 0, processors: [{ group: 0, number: 0 }], availableMemoryBytes: null }],
        stackHits: 10, error: null, functions: [
            { name: 'fixture.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 10,
                callers: [], callees: [{ name: 'fixture.exe!std::vector<double>', multiInclusiveHits: 10 }],
                sourcePath: null, sourceLine: null },
            { name: 'fixture.exe!std::vector<double>', address: '0x2000', selfHits: 10, inclusiveHits: 10,
                callers: [{ name: 'fixture.exe!main', multiInclusiveHits: 10 }], callees: [],
                sourcePath: 'C:\\work\\fixture.cpp', sourceLine: 24 }
        ], threads: [
            { threadId: 101, stackHits: 10, functions: [
                { name: 'fixture.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 10,
                    callers: [], callees: [{ name: 'fixture.exe!std::vector<double>', multiInclusiveHits: 10 }],
                    sourcePath: null, sourceLine: null },
                { name: 'fixture.exe!std::vector<double>', address: '0x2000', selfHits: 10, inclusiveHits: 10,
                    callers: [{ name: 'fixture.exe!main', multiInclusiveHits: 10 }], callees: [],
                    sourcePath: 'C:\\work\\fixture.cpp', sourceLine: 24 }
            ] }
        ] };
    await vscode.workspace.fs.writeFile(profileUri, Buffer.from(JSON.stringify(report)));
    const result = await vscode.commands.executeCommand('forgeMetrics.openCpuProfile', profileUri);
    assert.equal(result.opened, true); assert.equal(result.stackHits, 10);
    const viewer = extension.exports.cpuViewer;
    for (let attempt = 0; attempt < 100 && !viewer.view.visible; ++attempt) await new Promise(resolve => setTimeout(resolve, 50));
    assert.equal(viewer.view.visible, true, 'Native CPU tree must actually be visible, not just activated');
    const roots = viewer.provider.getChildren();
    const self = viewer.provider.getChildren(roots.find(row => row.metric === 'self'));
    assert.equal(self[0].label, 'fixture.exe!std::vector<double>');
    assert.equal(self[0].description, '100.00% | 10 hits');
    const functionDetails = viewer.provider.getChildren(self[0]);
    assert.ok(functionDetails.some(row => row.label.startsWith('Callers')));
    assert.ok(functionDetails.some(row => row.label.includes('fixture.cpp:24')));
    assert.ok(roots.some(row => row.kind === 'numa'));
    const threadList = viewer.provider.getChildren(roots.find(row => row.kind === 'threads'));
    assert.equal(threadList[0].label, 'Thread 101');
    assert.ok(viewer.provider.getChildren(threadList[0]).some(row => row.metric === 'self'));
    assert.ok(roots.some(row => /still running/.test(row.label)));
    const treeItem = viewer.provider.getTreeItem(self[0]);
    assert.ok(treeItem instanceof vscode.TreeItem); assert.equal(treeItem.command, undefined);
    console.log(`Native saved CPU tree visible: ${JSON.stringify(result)}`);
}

async function cpuCaptureCommands(extension, folder) {
    const fs = require('node:fs/promises');
    const path = require('node:path');
    const { createMemoryCaptureController } = require('../memoryCapture');
    const reportFolder = vscode.Uri.joinPath(folder.uri, 'cpu-captures');
    await vscode.workspace.fs.createDirectory(reportFolder);
    const config = vscode.workspace.getConfiguration('forgeMetrics');
    const errors = [];
    let cancelMode = false, targetLog;
    extension.exports.memoryCapture.dispose();
    const wrapped = { Uri: vscode.Uri, workspace: vscode.workspace, env: vscode.env, commands: vscode.commands,
        ProgressLocation: vscode.ProgressLocation, window: {
            createOutputChannel: (...args) => vscode.window.createOutputChannel(...args),
            async showOpenDialog() { return [reportFolder]; },
            async showErrorMessage(message) { errors.push(message); },
            async showWarningMessage(message, options, ...items) {
                if (!options?.modal) { console.log(message); return undefined; }
                assert.match(options.detail, /UAC elevates only a recorder helper/);
                assert.match(options.detail, /cancellation does NOT terminate/);
                return items.find(item => item === 'Capture');
            },
            withProgress(options, callback) {
                return vscode.window.withProgress(options, async (progress, actualToken) => {
                    if (!cancelMode) return callback(progress, actualToken);
                    const cancellation = new vscode.CancellationTokenSource();
                    const listener = actualToken.onCancellationRequested(() => cancellation.cancel());
                    const timer = setInterval(async () => {
                        try { await fs.access(targetLog); cancellation.cancel(); }
                        catch (error) { if (error.code !== 'ENOENT') errors.push(error.message); }
                    }, 25);
                    try { return await callback(progress, cancellation.token); }
                    finally { clearInterval(timer); listener.dispose(); cancellation.dispose(); }
                });
            }
        } };
    const controller = createMemoryCaptureController({ subscriptions: [] }, wrapped, extension.exports.memoryViewer, { cpuViewer: extension.exports.cpuViewer });
    try {
        await config.update('forgePath', process.env.FORGE_CPU_FORGE_TEST, vscode.ConfigurationTarget.Workspace);
        for (const cancelled of [false, true]) {
            cancelMode = cancelled;
            targetLog = path.join(reportFolder.fsPath, cancelled ? 'cancel-target.txt' : 'duration-target.txt');
            try {
                await config.update('cpuProfileTarget', { executable: process.env.FORGE_CPU_TARGET_TEST,
                    args: [targetLog, 'two words', '"literal"', '%PATH%', '300000'], cwd: reportFolder.fsPath, durationMs: 1000 }, vscode.ConfigurationTarget.Workspace);
                const result = await vscode.commands.executeCommand('forgeMetrics.captureCpuProfile');
                assert.ok(result?.reportUri, `CPU capture did not produce a report: ${JSON.stringify(errors)}`);
                const report = JSON.parse(await fs.readFile(result.reportUri.fsPath, 'utf8'));
                assert.equal(report.targetRunningAtTraceStop, true, `Target state at STOP: ${JSON.stringify(report)}`);
                assert.equal(report.targetComplete, false);
                assert.equal(report.targetExitCode, null);
                const lines = (await fs.readFile(targetLog, 'utf8')).trim().split(/\r?\n/);
                assert.equal(Number(lines[0]), report.targetPid);
                assert.equal(lines[1].toLowerCase(), reportFolder.fsPath.toLowerCase());
                assert.deepEqual(lines.slice(2, 5), ['two words', '"literal"', '%PATH%']);
                assert.equal(lines[5], '300000');
                assert.ok(lines.includes('elevated=0')); assert.ok(!lines.includes('END'), 'Target must continue after Forge returns');
                process.kill(report.targetPid, 0);
                assert.equal(report.stopReason, cancelled ? 'cancelled' : 'duration');
                if (cancelled) {
                    assert.equal(result.cancelled, true); assert.equal(result.viewer, undefined);
                    assert.equal(report.analysisComplete, false);
                } else {
                    assert.equal(result.exitCode, 0, `Native CPU analysis failed: ${report.error}; captureComplete=${report.captureComplete}; eventsLost=${report.eventsLost}; buffersLost=${report.buffersLost}; stackHits=${report.stackHits}`);
                    assert.equal(result.viewer.opened, true);
                    assert.equal(report.eventsLost, 0); assert.equal(report.buffersLost, 0);
                    assert.equal(report.analysisComplete, true); assert.ok(report.stackHits > 0);
                    assert.ok(report.functions.some(row => row.name.includes('cpuHotspotWork') && row.selfHits > 0));
                    assert.ok(report.threadBreakdownComplete);
                    assert.ok(report.threads.some(thread => thread.functions.some(row => row.name.includes('cpuWorkerHotspot') && row.selfHits > 0)),
                        'Newly created worker thread should appear in the report');
                    assert.equal(report.threads.reduce((sum, thread) => sum + thread.stackHits, 0), report.stackHits);
                    assert.equal(report.functions.reduce((sum, row) => sum + row.selfHits, 0), report.stackHits);
                    const saved = await vscode.commands.executeCommand('forgeMetrics.openCpuProfile', result.reportUri);
                    assert.equal(saved.stackHits, report.stackHits);
                }
                console.log(`Real CPU ${cancelled ? 'cancellation' : 'duration'}: PID ${report.targetPid} still running, ${report.stackHits} stack hits, reason=${report.stopReason}`);
            } finally {
                await fs.writeFile(targetLog + '.stop', '');
                let observed = false, ended = false;
                for (let attempt = 0; attempt < 100; ++attempt) {
                    try {
                        const text = await fs.readFile(targetLog, 'utf8');
                        observed = true;
                        if (text.includes('END')) { ended = true; break; }
                    } catch (error) { if (error.code !== 'ENOENT' && error.code !== 'EBUSY') throw error; }
                    await new Promise(resolve => setTimeout(resolve, 50));
                }
                if (observed) assert.equal(ended, true, 'Disposable CPU fixture must finish through its own stop-file protocol');
            }
        }
        assert.deepEqual(errors, []);
    } finally {
        controller.dispose();
        await config.update('forgePath', undefined, vscode.ConfigurationTarget.Workspace);
        await config.update('cpuProfileTarget', undefined, vscode.ConfigurationTarget.Workspace);
    }
}

async function captureCommands(extension, folder) {
    const fs = require('node:fs/promises');
    const path = require('node:path');
    const { createMemoryCaptureController } = require('../memoryCapture');
    assert.equal(vscode.workspace.isTrusted, true, 'Capture host must really be trusted');
    assert.equal(vscode.env.remoteName, undefined);
    const target = process.env.FORGE_MEMORY_TARGET_TEST;
    assert.ok(path.isAbsolute(target) && /\.exe$/i.test(target), 'Capture host needs a disposable absolute fixture executable');
    const config = vscode.workspace.getConfiguration('forgeMetrics');
    await config.update('forgePath', process.env.FORGE_MEMORY_FORGE_TEST, vscode.ConfigurationTarget.Workspace);
    const reportFolder = vscode.Uri.joinPath(folder.uri, 'captures');
    await vscode.workspace.fs.createDirectory(reportFolder);
    const localAppData = path.join(reportFolder.fsPath, 'installed tools');
    const installedForge = path.join(localAppData, 'Forge', 'bin', 'forge.exe');
    await fs.mkdir(path.dirname(installedForge), { recursive: true });
    await fs.copyFile(process.env.FORGE_MEMORY_FORGE_TEST, installedForge);
    let expectedForge = process.env.FORGE_MEMORY_FORGE_TEST;
    const confirmations = [];
    const errors = [];
    const notices = [];
    const wrapped = { Uri: vscode.Uri, workspace: vscode.workspace, env: vscode.env, commands: vscode.commands,
        ProgressLocation: vscode.ProgressLocation, window: {
        createOutputChannel: (...args) => vscode.window.createOutputChannel(...args),
        withProgress: (...args) => vscode.window.withProgress(...args),
        async showOpenDialog(options) {
            assert.equal(options.canSelectFolders, true); assert.equal(options.canSelectFiles, false);
            return [reportFolder];
        },
        async showWarningMessage(message, options, ...items) {
            if (options?.modal) {
                assert.ok(options.detail.includes(`Forge executable: ${expectedForge}`));
                assert.match(options.detail, /Executable:.*\.exe/); assert.match(options.detail, /terminated on cancel/); assert.match(options.detail, /Descendants/);
                confirmations.push({ message, detail: options.detail });
                return items.find(item => item === 'Capture');
            }
            notices.push(message);
        },
        async showErrorMessage(message) { errors.push(message); }
    } };
    extension.exports.memoryCapture.dispose();
    const context = { subscriptions: [], extensionUri: extension.extensionUri };
    const controller = createMemoryCaptureController(context, wrapped, extension.exports.memoryViewer, { localAppData });
    try {
        for (const mode of ['Monitor', 'Window']) {
            expectedForge = mode === 'Monitor' ? installedForge : process.env.FORGE_MEMORY_FORGE_TEST;
            await config.update('forgePath', mode === 'Monitor' ? '' : expectedForge, vscode.ConfigurationTarget.Workspace);
            const log = vscode.Uri.joinPath(reportFolder, mode + '-target.log').fsPath;
            await config.update('memoryProfileTarget', { executable: target, args: [log, 'two words', '"literal"', '%PATH%', '300', '0'],
                cwd: reportFolder.fsPath, intervalMs: 10, durationMs: 100 }, vscode.ConfigurationTarget.Workspace);
            const result = await vscode.commands.executeCommand('forgeMetrics.captureMemory' + mode);
            assert.equal(result?.viewer?.rendered, true, `Capture did not render: ${JSON.stringify(errors)}`);
            assert.equal(result.cancelled, false);
            if (result.exitCode !== 0) {
                const report = JSON.parse(await fs.readFile(result.reportUri.fsPath, 'utf8'));
                assert.fail(`${mode} capture returned ${result.exitCode}: ${report.error}; notices=${JSON.stringify(notices)}`);
            }
            assert.equal(result.viewer.mode, mode.toLowerCase()); assert.ok(result.viewer.samples > 1);
            if (mode === 'Window') assert.ok(result.viewer.rects > 0);
            const lines = (await fs.readFile(log, 'utf8')).trim().split(/\r?\n/);
            assert.equal(lines[1].toLowerCase(), reportFolder.fsPath.toLowerCase()); assert.deepEqual(lines.slice(2, 5), ['two words', '"literal"', '%PATH%']);
            console.log(`Capture command ${mode}: ${JSON.stringify(result)}`);
            if (mode === 'Window') {
                const saved = await vscode.commands.executeCommand('forgeMetrics.openMemoryProfile', result.reportUri);
                assert.deepEqual(saved, result.viewer);
                console.log(`Saved native window reopened: ${JSON.stringify(saved)}`);
            }
        }
        assert.equal(confirmations.length, 2); assert.match(confirmations[1].detail, /debugger.*heap ETW/); assert.match(confirmations[1].detail, /GUID\/age/);
        assert.equal(errors.length, 0);
        await config.update('memoryProfileTarget', { executable: target, args: [vscode.Uri.joinPath(reportFolder, 'failure.log').fsPath, 'two words', '"literal"', '%PATH%', '100', '7'],
            cwd: reportFolder.fsPath }, vscode.ConfigurationTarget.Workspace);
        const failed = await vscode.commands.executeCommand('forgeMetrics.captureMemoryMonitor');
        assert.notEqual(failed.exitCode, 0); assert.equal(failed.viewer.rendered, true);
        assert.ok(notices.some(message => /partial data.*Preserved report:/.test(message)));
        assert.equal(JSON.parse(await fs.readFile(failed.reportUri.fsPath, 'utf8')).monitoringComplete, false);
        console.log(`Nonzero partial capture rendered: ${JSON.stringify(failed)}; notices=${JSON.stringify(notices)}`);
        const before = confirmations.length;
        await config.update('memoryProfileTarget', { executable: vscode.Uri.joinPath(reportFolder, 'absent.exe').fsPath, args: [], cwd: reportFolder.fsPath }, vscode.ConfigurationTarget.Workspace);
        assert.equal(await vscode.commands.executeCommand('forgeMetrics.captureMemoryWindow'), undefined);
        assert.equal(confirmations.length, before); assert.equal(errors.length, 1);
        assert.match(errors[0], /Cannot capture memory:.*absent\.exe/);
        console.log(`Prelaunch error: ${errors[0]}`);
        console.log('Actual capture commands: modal/folder API wrappers only; real workspace configuration, native processes, viewer render acknowledgement');
    } finally {
        controller.dispose();
        await config.update('forgePath', undefined, vscode.ConfigurationTarget.Workspace);
        await config.update('memoryProfileTarget', undefined, vscode.ConfigurationTarget.Workspace);
    }
}

async function run() {
    const extension = vscode.extensions.getExtension('poorHungryDoctor.forge-metrics');
    assert.ok(extension, 'Metrics extension was not loaded');
    assert.ok(extension.isActive, 'Metrics extension was not activated at startup');

    const folder = vscode.workspace.workspaceFolders?.[0];
    assert.ok(folder, 'Test workspace did not open');
    await cpuSavedView(extension, folder);
    if (process.env.FORGE_CPU_FORGE_TEST) await cpuCaptureCommands(extension, folder);
    const profileUri = vscode.Uri.joinPath(folder.uri, 'memory-profile.json');
    await vscode.workspace.fs.writeFile(profileUri, Buffer.from(JSON.stringify(fixture), 'utf8'));
    const rendered = await vscode.commands.executeCommand('forgeMetrics.openMemoryProfile', profileUri);
    assert.deepEqual(rendered, { rendered: true, total: 150, nodes: 4, rects: 4, samples: 3, mode: 'window' },
        'Saved profile command must acknowledge a rendered renderer hierarchy, not just activation');
    assert.ok(vscode.window.tabGroups.all.some(group => group.tabs.some(tab =>
        tab.input instanceof vscode.TabInputWebview && tab.input.viewType.endsWith('forgeMetrics.memoryProfile'))));
    console.log(`Memory profile rendered: ${JSON.stringify(rendered)}`);

    const monitorUri = vscode.Uri.joinPath(folder.uri, 'monitor-profile.json');
    await vscode.workspace.fs.writeFile(monitorUri, Buffer.from(JSON.stringify({ mode: 'monitor', monitoringComplete: true, monitor: fixture.monitor })));
    assert.deepEqual(await vscode.commands.executeCommand('forgeMetrics.openMemoryProfile', monitorUri),
        { rendered: true, total: 0, nodes: 1, rects: 0, samples: 3, mode: 'monitor' });

    if (process.env.FORGE_MEMORY_PROFILE_TEST) {
        const { readFile } = require('node:fs/promises');
        const { normalizeReport, buildFlameTree } = require('../memoryProfile');
        const { treeNodeCount } = require('../memoryViewer');
        const bytes = await readFile(process.env.FORGE_MEMORY_PROFILE_TEST);
        const profile = normalizeReport(JSON.parse(bytes.toString('utf8')));
        const tree = buildFlameTree(profile);
        const realUri = vscode.Uri.joinPath(folder.uri, 'real-memory-profile.json');
        await vscode.workspace.fs.writeFile(realUri, bytes);
        const result = await vscode.commands.executeCommand('forgeMetrics.openMemoryProfile', realUri);
        assert.ok(result?.rendered && result.rects > 0, 'Real report must produce visible flame rectangles');
        assert.equal(result.total, tree.value);
        assert.equal(result.nodes, treeNodeCount(tree));
        assert.equal(result.samples, profile.samples.length);
        assert.equal(result.mode, profile.mode);
        console.log(`Real memory profile rendered: ${JSON.stringify(result)}`);
    }

    if (process.env.FORGE_MEMORY_FORGE_TEST) await captureCommands(extension, folder);

    const command = process.platform === 'win32' ? 'powershell.exe' : 'sleep';
    const args = process.platform === 'win32'
        ? ['-NoProfile', '-NonInteractive', '-Command', 'Start-Sleep -Seconds 8'] : ['8'];
    const task = new vscode.Task({ type: 'process' }, folder,
        'Metrics: integration process', 'Forge Metrics', new vscode.ProcessExecution(command, args));
    let startedPid;
    let startedTask;
    const listener = vscode.tasks.onDidStartTaskProcess(event => {
        if (event.execution.task.name === task.name) {
            startedPid = event.processId;
            startedTask = { name: event.execution.task.name, definition: event.execution.task.definition };
        }
    });
    const execution = await vscode.tasks.executeTask(task);
    try {
        const deadline = Date.now() + 10000;
        while (Date.now() < deadline) {
            if (startedPid && vscode.window.tabGroups.all.some(group => group.tabs.some(tab =>
                tab.input instanceof vscode.TabInputWebview && tab.input.viewType.endsWith('forgeMetrics.history')))) return;
            await new Promise(resolve => setTimeout(resolve, 100));
        }
        assert.fail(`Starting a direct process task did not open the metrics graph (task PID: ${startedPid || 'not reported'}, task: ${JSON.stringify(startedTask)}, tabs: ${JSON.stringify(vscode.window.tabGroups.all.flatMap(group => group.tabs.map(tab => tab.input?.viewType)))})`);
    } finally {
        listener.dispose();
        execution.terminate();
    }
}

module.exports = { run };