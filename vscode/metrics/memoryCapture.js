'use strict';

const path = require('node:path').win32;
const fsDefault = require('node:fs/promises');
const { spawn: spawnDefault } = require('node:child_process');
const { randomBytes: randomDefault } = require('node:crypto');
const { LIMITS, normalizeReport } = require('./memoryProfile');
const { normalizeCpuReport } = require('./cpuProfile');

const DIAGNOSTIC_BYTES = 64 * 1024;

function absoluteLocal(value, label) {
    if (typeof value !== 'string' || value.length > 4096 || !/^[a-z]:[\\/]/i.test(value) || /[\0<>"|?*]/.test(value)) {
        throw new Error(`${label} must be an absolute local Windows path (no UNC or device paths)`);
    }
    const parts = value.slice(3).split(/[\\/]/).filter(Boolean);
    if (parts.some(part => part === '.' || part === '..' || /[:]|[ .]$/.test(part) || /^(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\.|$)/i.test(part))) {
        throw new Error(`${label} contains an unsupported path component`);
    }
    return path.normalize(value);
}

function integer(value, fallback, min, max, label) {
    if (value === undefined) return fallback;
    if (!Number.isSafeInteger(value) || value < min || value > max) throw new Error(`${label} must be an integer ${min}..${max}`);
    return value;
}

function validateSettings(forge, target, mode) {
    if (!['monitor', 'window', 'cpu'].includes(mode)) throw new Error('Unknown capture mode');
    if (!target || typeof target !== 'object' || Array.isArray(target)) throw new Error(`Configure forgeMetrics.${mode === 'cpu' ? 'cpuProfileTarget' : 'memoryProfileTarget'} as an object with executable, args and cwd`);
    const forgePath = absoluteLocal(forge, 'forgeMetrics.forgePath');
    const executable = absoluteLocal(target.executable, 'Target executable');
    const cwd = absoluteLocal(target.cwd, 'Target cwd');
    if (!/\.exe$/i.test(forgePath) || !/\.exe$/i.test(executable)) throw new Error('Forge executable and target must be .exe files');
    if (!Array.isArray(target.args) || target.args.length > 1024 || target.args.some(arg => typeof arg !== 'string' || arg.includes('\0')) ||
        Buffer.byteLength(JSON.stringify(target.args)) > 65536) throw new Error('Target args must be a bounded array of strings without NUL bytes');
    return Object.freeze({ forgePath, executable, cwd, args: Object.freeze([...target.args]),
        intervalMs: integer(target.intervalMs, 50, 10, 10000, 'intervalMs'),
        ...(mode === 'monitor' ? { timeoutMs: integer(target.timeoutMs, 60000, 100, 3600000, 'timeoutMs') }
            : { durationMs: mode === 'cpu' ? integer(target.durationMs, 10000, 100, 60000, 'durationMs')
                : integer(target.durationMs, 100, 10, 1000, 'durationMs') }) });
}

function samePath(left, right) { return path.normalize(left).toLowerCase() === path.normalize(right).toLowerCase(); }

async function validateLocalPath(value, kind, fs = fsDefault) {
    const normalized = absoluteLocal(value, kind);
    const root = path.parse(normalized).root;
    const canonicalRoot = await fs.realpath(root);
    if (!samePath(absoluteLocal(canonicalRoot, 'Canonical drive root'), root)) throw new Error('Only canonical local drive roots are supported; remote/mapped paths are rejected');
    let current = root;
    const components = normalized.slice(root.length).split('\\').filter(Boolean);
    for (const component of ['', ...components]) {
        if (component) current = path.join(current, component);
        const stat = await fs.lstat(current);
        if (stat.isSymbolicLink()) throw new Error(`Symlink/reparse traversal is not supported: ${current}`);
        const canonical = absoluteLocal(await fs.realpath(current), 'Canonical local path');
        if (!samePath(canonical, current)) throw new Error(`Noncanonical local/reparse path is not supported: ${current}`);
        if (!samePath(current, normalized) && !stat.isDirectory()) throw new Error(`Not a directory: ${current}`);
        if (samePath(current, normalized) && !(kind === 'directory' ? stat.isDirectory() : stat.isFile())) throw new Error(`Not a ${kind}: ${current}`);
    }
    return normalized;
}

async function absent(filename, fs) {
    try { await fs.lstat(filename); }
    catch (error) { if (error.code === 'ENOENT') return; throw error; }
    throw new Error(`Report already exists; nothing will be overwritten: ${filename}`);
}

async function readBounded(filename, fs) {
    const file = await fs.open(filename, 'r');
    try {
        const stat = await file.stat();
        if (!stat.isFile() || stat.size <= 0 || stat.size > LIMITS.reportBytes) throw new Error('Missing, empty or oversized memory report');
        const bytes = Buffer.alloc(LIMITS.reportBytes + 1);
        let size = 0;
        while (size < bytes.length) {
            const result = await file.read(bytes, size, bytes.length - size, null);
            if (!result.bytesRead) break;
            size += result.bytesRead;
        }
        if (size > LIMITS.reportBytes) throw new Error('Memory report exceeds byte limit');
        return bytes.subarray(0, size);
    } finally { await file.close(); }
}

async function verifyMatchingPdb(executable, fs = fsDefault) {
    const image = await fs.open(executable, 'r');
    let pdb;
    try {
        const imageStat = await image.stat();
        async function read(file, size, position, fileSize) {
            if (!Number.isSafeInteger(position) || position < 0 || size < 0 || size > LIMITS.reportBytes || position + size > fileSize) throw new Error('Invalid PE/PDB bounds');
            const bytes = Buffer.alloc(size);
            let total = 0;
            while (total < size) {
                const { bytesRead } = await file.read(bytes, total, size - total, position + total);
                if (!bytesRead) throw new Error('Truncated PE/PDB');
                total += bytesRead;
            }
            return bytes;
        }
        const dos = await read(image, 64, 0, imageStat.size);
        if (dos.toString('ascii', 0, 2) !== 'MZ') throw new Error('Target is not a PE executable');
        const peOffset = dos.readUInt32LE(60);
        const coff = await read(image, 24, peOffset, imageStat.size);
        if (coff.readUInt32LE(0) !== 0x4550) throw new Error('Invalid PE signature');
        const sectionCount = coff.readUInt16LE(6);
        const optionalSize = coff.readUInt16LE(20);
        if (!sectionCount || sectionCount > 96 || optionalSize > 4096 || optionalSize < 120) throw new Error('Unsupported PE headers');
        const optional = await read(image, optionalSize, peOffset + 24, imageStat.size);
        const magic = optional.readUInt16LE(0);
        const directoryOffset = magic === 0x20b ? 112 : magic === 0x10b ? 96 : -1;
        if (directoryOffset < 0 || optionalSize < directoryOffset + 56 || optional.readUInt32LE(directoryOffset - 4) < 7) throw new Error('PE has no debug directory');
        const debugRva = optional.readUInt32LE(directoryOffset + 48);
        const debugSize = optional.readUInt32LE(directoryOffset + 52);
        if (!debugSize || debugSize > 28 * 1024 || debugSize % 28) throw new Error('Invalid PE debug directory');
        const sections = await read(image, sectionCount * 40, peOffset + 24 + optionalSize, imageStat.size);
        let debugOffset;
        for (let index = 0; index < sectionCount; ++index) {
            const base = index * 40;
            const rva = sections.readUInt32LE(base + 12);
            const rawSize = sections.readUInt32LE(base + 16);
            if (debugRva >= rva && debugRva - rva + debugSize <= rawSize) debugOffset = sections.readUInt32LE(base + 20) + debugRva - rva;
        }
        if (debugOffset === undefined) throw new Error('PE debug directory is not backed by local file bytes');
        const debug = await read(image, debugSize, debugOffset, imageStat.size);
        let identity;
        for (let index = 0; index < debugSize; index += 28) {
            if (debug.readUInt32LE(index + 12) !== 2 || debug.readUInt32LE(index + 16) < 24) continue;
            const cv = await read(image, 24, debug.readUInt32LE(index + 24), imageStat.size);
            if (cv.toString('ascii', 0, 4) === 'RSDS') {
                if (identity && !identity.equals(cv.subarray(4))) throw new Error('Conflicting PE PDB identities');
                identity = cv.subarray(4);
            }
        }
        if (!identity) throw new Error('Target has no supported RSDS PDB identity');
        pdb = await fs.open(executable.replace(/\.exe$/i, '.pdb'), 'r');
        const pdbStat = await pdb.stat();
        const header = await read(pdb, 56, 0, pdbStat.size);
        if (!header.subarray(0, 32).equals(Buffer.from('Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0'))) throw new Error('Only local MSF 7 PDBs are supported');
        const blockSize = header.readUInt32LE(32);
        const blockCount = header.readUInt32LE(40);
        const directorySize = header.readUInt32LE(44);
        const blockMap = header.readUInt32LE(52);
        if (blockSize < 512 || blockSize > 65536 || (blockSize & (blockSize - 1)) || blockCount * blockSize > pdbStat.size ||
            directorySize < 12 || directorySize > LIMITS.reportBytes || Math.ceil(directorySize / blockSize) * 4 > blockSize) throw new Error('Invalid or oversized PDB directory');
        const map = await read(pdb, Math.ceil(directorySize / blockSize) * 4, blockMap * blockSize, pdbStat.size);
        const directory = Buffer.alloc(directorySize);
        for (let index = 0; index < map.length / 4; ++index) {
            const bytes = await read(pdb, Math.min(blockSize, directorySize - index * blockSize), map.readUInt32LE(index * 4) * blockSize, pdbStat.size);
            bytes.copy(directory, index * blockSize);
        }
        const streamCount = directory.readUInt32LE(0);
        if (streamCount < 2 || streamCount > 65536 || 4 + streamCount * 4 > directorySize) throw new Error('Invalid PDB stream table');
        const streamSize = directory.readUInt32LE(8);
        const firstSize = directory.readUInt32LE(4);
        const streamBlocks = 4 + streamCount * 4 + (firstSize === 0xffffffff ? 0 : Math.ceil(firstSize / blockSize) * 4);
        if (streamSize < 28 || streamSize === 0xffffffff || streamBlocks + Math.ceil(streamSize / blockSize) * 4 > directorySize) throw new Error('Invalid PDB identity stream');
        const info = await read(pdb, 28, directory.readUInt32LE(streamBlocks) * blockSize, pdbStat.size);
        if (!info.subarray(12, 28).equals(identity.subarray(0, 16)) || info.readUInt32LE(8) !== identity.readUInt32LE(16)) throw new Error('Adjacent PDB GUID/age does not match the target executable');
    } finally {
        await image.close();
        if (pdb) await pdb.close();
    }
}

function createMemoryCaptureController(context, vscode, viewer, dependencies = {}) {
    const fs = dependencies.fs || fsDefault;
    const spawn = dependencies.spawn || spawnDefault;
    const randomBytes = dependencies.randomBytes || randomDefault;
    const checkPdb = dependencies.verifyMatchingPdb || verifyMatchingPdb;
    const platform = dependencies.platform || process.platform;
    const helpTimeoutMs = dependencies.helpTimeoutMs ?? 5000;
    const localAppData = dependencies.localAppData ?? process.env.LOCALAPPDATA;
    let disposed = false;
    let active;
    let output;
    const commands = [];

    function guard() {
        if (vscode.workspace?.isTrusted !== true) throw new Error('Memory capture requires a trusted workspace');
        if (platform !== 'win32' || vscode.env?.remoteName !== undefined) throw new Error('Memory capture requires local Windows, not SSH, WSL or another remote extension host');
        if (vscode.workspace.workspaceFolders?.some(folder => folder.uri.scheme !== 'file') ||
            (vscode.workspace.workspaceFile && vscode.workspace.workspaceFile.scheme !== 'file')) throw new Error('Memory capture is unavailable in virtual workspaces');
    }

    function current(operation) { return !disposed && active === operation && !operation.cancelled; }

    function closeInput(operation) {
        const stdin = operation.child?.stdin;
        if (stdin && !stdin.destroyed && !stdin.writableEnded) {
            try { stdin.end(); } catch (error) { operation.failure ||= error; }
        }
    }

    function cancel(operation) {
        if (!operation.cancelled) {
            operation.cancelled = true;
            for (const listener of [...operation.cancellationListeners]) listener();
        }
        closeInput(operation);
    }

    function run(operation, executable, args, cwd, limit, help = false) {
        if (!current(operation)) return Promise.resolve(undefined);
        guard();
        return new Promise((resolve, reject) => {
            let child;
            try { child = spawn(executable, args, { cwd, shell: false, windowsHide: true, stdio: ['pipe', 'pipe', 'pipe'] }); }
            catch (error) { reject(error); return; }
            operation.child = child;
            const stdout = Buffer.alloc(limit);
            let used = 0;
            let overflow = false;
            let stderr = Buffer.alloc(0);
            let failure;
            let closed = false;
            const timer = help ? setTimeout(() => {
                const error = new Error('Forge executable capability check timed out; waiting for configured executable to exit. Capture was not launched.');
                failure ||= error;
                if (current(operation) && !operation.timeoutReported) {
                    operation.timeoutReported = true;
                    Promise.resolve(vscode.window.showErrorMessage(error.message)).catch(() => {});
                }
                closeInput(operation);
            }, helpTimeoutMs) : undefined;
            child.stdin.on('error', error => { failure ||= error; closeInput(operation); });
            child.stdout.on('error', error => { failure ||= error; closeInput(operation); });
            child.stderr.on('error', error => { failure ||= error; closeInput(operation); });
            child.stdout.on('data', chunk => {
                const bytes = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
                const retained = Math.min(bytes.length, limit - used);
                bytes.copy(stdout, used, 0, retained);
                used += retained;
                if (retained < bytes.length) { overflow = true; failure ||= new Error(`Forge executable stdout exceeds ${limit}-byte limit`); closeInput(operation); }
            });
            child.stderr.on('data', chunk => {
                const bytes = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
                stderr = Buffer.concat([stderr, bytes.subarray(Math.max(0, bytes.length - DIAGNOSTIC_BYTES))]).subarray(-DIAGNOSTIC_BYTES);
            });
            child.on('error', error => { failure ||= error; });
            child.once('close', (exitCode, signal) => {
                if (closed) return;
                closed = true;
                clearTimeout(timer);
                if (operation.child === child) operation.child = undefined;
                operation.diagnostics = Buffer.concat([operation.diagnostics || Buffer.alloc(0), stderr]).subarray(-DIAGNOSTIC_BYTES);
                resolve({ stdout: stdout.subarray(0, used), exitCode, signal, overflow, failure: failure || operation.failure });
            });
            if (!current(operation)) closeInput(operation);
        });
    }

    async function paths(snapshot, mode, folder) {
        await validateLocalPath(snapshot.forgePath, 'file', fs);
        await validateLocalPath(snapshot.executable, 'file', fs);
        await validateLocalPath(snapshot.cwd, 'directory', fs);
        if (mode === 'window' || mode === 'cpu') {
            await validateLocalPath(snapshot.executable.replace(/\.exe$/i, '.pdb'), 'file', fs);
            await checkPdb(snapshot.executable, fs);
        }
        if (folder) await validateLocalPath(folder, 'directory', fs);
    }

    async function capture(mode) {
        if (disposed || active) return undefined;
        const operation = { cancelled: false, cancellationListeners: new Set() };
        active = operation;
        let registration;
        let destination;
        const cpu = mode === 'cpu';
        const label = cpu ? 'CPU' : 'Memory';
        try {
            guard();
            const config = vscode.workspace.getConfiguration('forgeMetrics');
            const configuredForge = config.get('forgePath');
            const forgePath = (configuredForge === '' || configuredForge === undefined) && localAppData
                ? path.join(absoluteLocal(localAppData, 'LOCALAPPDATA'), 'Forge', 'bin', 'forge.exe') : configuredForge;
            const snapshot = validateSettings(forgePath, config.get(cpu ? 'cpuProfileTarget' : 'memoryProfileTarget'), mode);
            await paths(snapshot, mode);
            if (!current(operation)) return undefined;
            const folders = await vscode.window.showOpenDialog({ title: `${label} Capture Report Folder`, canSelectFiles: false, canSelectFolders: true, canSelectMany: false });
            if (!current(operation) || !folders?.length) return undefined;
            const folderUri = folders[0];
            if (!vscode.Uri.isUri(folderUri) || folderUri.scheme !== 'file') throw new Error('Choose a local file report folder');
            const folder = await validateLocalPath(folderUri.fsPath, 'directory', fs);
            if (!current(operation)) return undefined;
            const confirmation = await vscode.window.showWarningMessage(cpu ? 'Capture Sampled CPU Profile?' : mode === 'window' ? 'Capture Startup Allocation Window?' : 'Capture Memory Monitor?',
                { modal: true, detail: `Forge executable: ${snapshot.forgePath}\nExecutable: ${snapshot.executable}\nCwd: ${snapshot.cwd}\nArgs (literal strings): ${JSON.stringify(snapshot.args)}\nReports: ${folder}\n\n${cpu ? `Optional WPR/xperf prerequisites. UAC elevates only a recorder helper, NOT VS Code or the target. Recording is system-wide; the report is filtered to the launched PID. Requires a matching adjacent local PDB; no symbol downloads. Recording stops after ${snapshot.durationMs} ms or on cancel. A resumed target continues running and owns its ongoing output log; cancellation does NOT terminate it. Descendants are not analyzed. Raw ETL can contain system-wide process/module information.` : `This capture owns the launched process. It is terminated on cancel. Descendants are not captured or terminated. No shell or environment interpolation is used.${mode === 'window' ? '\n\nIntrusive capture: attaches a debugger and enables heap ETW for a startup prefix. A matching local adjacent PDB is required; its GUID/age is checked before launch. The target continues after the window until exit (60-second deadline).' : `\nMonitor timeout: ${snapshot.timeoutMs} ms.`}`}` }, 'Capture');
            if (!current(operation) || confirmation !== 'Capture') return undefined;
            return await vscode.window.withProgress({ location: vscode.ProgressLocation.Notification, title: cpu ? 'Capturing sampled CPU profile' : mode === 'window' ? 'Capturing startup allocations' : 'Capturing process memory', cancellable: true }, async (progress, token) => {
                registration = token.onCancellationRequested(() => cancel(operation));
                if (token.isCancellationRequested) cancel(operation);
                if (!current(operation)) return { cancelled: true };
                guard();
                await paths(snapshot, mode, folder);
                if (!current(operation)) return { cancelled: true };
                const command = cpu ? 'cpu' : 'memory';
                const nativeMode = cpu ? 'capture' : mode;
                const help = await run(operation, snapshot.forgePath, [command, '--help'], snapshot.cwd, DIAGNOSTIC_BYTES, true);
                if (!current(operation)) return { cancelled: true };
                const helpText = help?.stdout.toString('utf8') || '';
                if (!help || help.failure || help.exitCode !== 0 || !new RegExp(`^\\s*(?:usage:\\s*)?forge ${command}(?=\\s|$)`, 'im').test(helpText) ||
                    !/--cancel-stdin\b/.test(helpText) || !new RegExp(`--${nativeMode}\\b`).test(helpText) ||
                    (cpu && !/--elevate-recorder\b/.test(helpText))) {
                    throw help?.failure || new Error(`Configured Forge executable must support forge ${command} --${nativeMode} and --cancel-stdin${cpu ? ' and --elevate-recorder' : ''}; use a current local forge.exe`);
                }
                const base = path.join(folder, `${cpu ? 'cpu' : 'memory'}-profile-${randomBytes(16).toString('hex')}`);
                const nativePath = cpu ? base : base + (mode === 'monitor' ? '.json' : '.etl');
                const reportPath = cpu ? path.join(nativePath, 'profile.json') : mode === 'monitor' ? nativePath : nativePath + '.json';
                const reportUri = vscode.Uri.file(reportPath);
                await paths(snapshot, mode, folder);
                await absent(nativePath, fs);
                if (mode === 'window') { await absent(reportPath, fs); if (current(operation)) destination = await fs.open(reportPath, 'wx'); }
                if (!current(operation)) return { reportUri, cancelled: true };
                guard();
                const args = cpu ? ['cpu', '--capture', nativePath, '--cancel-stdin', '--elevate-recorder', '--duration-ms', String(snapshot.durationMs), '--', snapshot.executable, ...snapshot.args] : ['memory', `--${mode}`, nativePath, '--cancel-stdin', '--interval-ms', String(snapshot.intervalMs),
                    ...(mode === 'monitor' ? ['--timeout-ms', String(snapshot.timeoutMs)] : ['--duration-ms', String(snapshot.durationMs)]), '--', snapshot.executable, ...snapshot.args];
                const result = await run(operation, snapshot.forgePath, args, snapshot.cwd, LIMITS.reportBytes);
                if (!result) return { reportUri, cancelled: true };
                if (destination) { await destination.writeFile(result.stdout); await destination.close(); destination = undefined; }
                const outcome = { reportUri, exitCode: result.exitCode };
                function finishOutcome() {
                    outcome.cancelled = operation.cancelled || disposed;
                    if (!current(operation)) delete outcome.viewer;
                    return outcome;
                }
                if (!current(operation)) return finishOutcome();
                let bytes;
                try {
                    if (result.failure || result.overflow) throw result.failure || new Error('Capture output overflow');
                    await validateLocalPath(reportPath, 'file', fs);
                    bytes = await readBounded(reportPath, fs);
                    if (!bytes.equals(result.stdout)) throw new Error('Report does not match this capture stdout; refusing to open an unrelated file');
                    const raw = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes));
                    const profile = cpu ? normalizeCpuReport(raw) : normalizeReport(raw);
                    if ((!cpu && profile.mode !== mode) || (profile.target && !samePath(profile.target, snapshot.executable))) throw new Error('Report does not match the captured target/mode');
                    if (!current(operation)) return finishOutcome();
                    if (result.exitCode !== 0 || profile.warnings.some(warning => /incomplete|partial/i.test(warning))) {
                        await vscode.window.showWarningMessage(`${label} capture returned ${result.exitCode ?? 'no exit code'} or partial data. Preserved report: ${reportPath}`);
                    }
                    const selectedViewer = cpu ? dependencies.cpuViewer : viewer;
                    if (!selectedViewer) throw new Error('CPU profile viewer is not configured');
                    if (current(operation)) outcome.viewer = await selectedViewer.open(reportUri, {
                        isCurrent: () => current(operation),
                        onCancellationRequested(callback) {
                            operation.cancellationListeners.add(callback);
                            if (!current(operation)) callback();
                            return { dispose() { operation.cancellationListeners.delete(callback); } };
                        }
                    });
                } catch (error) {
                    if (current(operation)) await vscode.window.showErrorMessage(`${label} capture returned ${result.exitCode ?? 'no exit code'}: ${error.message}. Reports retained in ${folder}`);
                }
                return finishOutcome();
            });
        } catch (error) {
            if (current(operation) && !operation.timeoutReported) {
                const action = await vscode.window.showErrorMessage(`Cannot capture ${cpu ? 'CPU' : 'memory'}: ${error.message}`, 'Open Settings');
                if (current(operation) && action === 'Open Settings') await vscode.commands.executeCommand('workbench.action.openSettings', 'forgeMetrics');
            }
            return undefined;
        } finally {
            registration?.dispose();
            operation.cancellationListeners.clear();
            if (destination) await destination.close().catch(() => {});
            if (!disposed && operation.diagnostics?.length) {
                output ||= vscode.window.createOutputChannel('Forge Capture');
                output.clear();
                output.append(operation.diagnostics.toString('utf8').slice(-DIAGNOSTIC_BYTES));
            }
            if (active === operation) active = undefined;
            if (disposed) output?.dispose();
        }
    }

    const controller = { capture, dispose() {
        if (disposed) return;
        disposed = true;
        for (const command of commands) command.dispose();
        if (active) cancel(active); else output?.dispose();
    } };
    commands.push(vscode.commands.registerCommand('forgeMetrics.captureMemoryMonitor', () => capture('monitor')),
        vscode.commands.registerCommand('forgeMetrics.captureMemoryWindow', () => capture('window')),
        vscode.commands.registerCommand('forgeMetrics.captureCpuProfile', () => capture('cpu')));
    context.subscriptions.push(controller);
    return controller;
}

module.exports = { createMemoryCaptureController, validateSettings, validateLocalPath, verifyMatchingPdb };