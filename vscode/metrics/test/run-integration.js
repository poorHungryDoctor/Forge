'use strict';

const path = require('node:path');
const fs = require('node:fs/promises');
const os = require('node:os');
const { runTests } = require('@vscode/test-electron');

async function main() {
    const root = path.resolve(__dirname, '..');
    const isolated = await fs.mkdtemp(path.join(await fs.realpath(os.tmpdir()), 'forge-metrics-host-'));
    const workspace = path.join(isolated, 'workspace');
    await fs.mkdir(workspace);
    try {
        let target = process.env.FORGE_MEMORY_TARGET_TEST;
        let cpuTarget;
        if (process.env.FORGE_CPU_FORGE_TEST) {
            if (process.platform !== 'win32') throw new Error('FORGE_CPU_FORGE_TEST requires local Windows and WPR/xperf');
            const { promisify } = require('node:util');
            const { execFile } = require('node:child_process');
            const compiler = path.join(process.env.LOCALAPPDATA, 'toolchains', 'llvm-23.1.1', 'bin', 'clang-cl.exe');
            cpuTarget = path.join(isolated, 'CPU capture target.exe');
            await promisify(execFile)(compiler, ['/nologo', '/O2', '/MT', '/EHsc', '/W4', '/WX', '/Z7', '/Fo' + path.join(isolated, 'cpu.obj'),
                '/Fe' + cpuTarget, path.join(__dirname, 'fixtures', 'cpuCaptureTarget.cpp'), '/link', 'advapi32.lib', '/DEBUG', '/PDB:' + cpuTarget.replace(/\.exe$/i, '.pdb')],
            { cwd: isolated, windowsHide: true, maxBuffer: 65536 });
        }
        if (process.env.FORGE_MEMORY_FORGE_TEST) {
            const { validateSettings, validateLocalPath } = require('../memoryCapture');
            if (process.platform !== 'win32') throw new Error('FORGE_MEMORY_FORGE_TEST requires local Windows');
            const settings = validateSettings(process.env.FORGE_MEMORY_FORGE_TEST, { executable: process.env.FORGE_MEMORY_FORGE_TEST, args: [], cwd: isolated }, 'monitor');
            await validateLocalPath(settings.forgePath, 'file');
            if (!target) {
                const { promisify } = require('node:util');
                const { execFile } = require('node:child_process');
                target = path.join(isolated, 'capture target.exe');
                const compiler = path.join(process.env.LOCALAPPDATA, 'toolchains', 'llvm-23.1.1', 'bin', 'clang-cl.exe');
                await promisify(execFile)(compiler, ['/nologo', '/O2', '/MT', '/EHsc', '/W4', '/WX', '/Z7', '/Fo' + path.join(isolated, 'target.obj'),
                    '/Fe' + target, path.join(__dirname, 'fixtures', 'memoryCaptureTarget.cpp'), '/link', '/DEBUG', '/PDB:' + target.replace(/\.exe$/i, '.pdb')],
                { cwd: isolated, windowsHide: true, maxBuffer: 65536 });
            }
        }
        await runTests({
            vscodeExecutablePath: process.env.VSCODE_EXECUTABLE_PATH || undefined,
            extensionDevelopmentPath: root,
            extensionTestsPath: path.join(__dirname, 'integration.js'),
            extensionTestsEnv: { ...(target ? { FORGE_MEMORY_TARGET_TEST: target } : {}),
                ...(cpuTarget ? { FORGE_CPU_FORGE_TEST: process.env.FORGE_CPU_FORGE_TEST, FORGE_CPU_TARGET_TEST: cpuTarget } : {}),
                ...(process.env.FORGE_MEMORY_FORGE_TEST ? { FORGE_MEMORY_FORGE_TEST: process.env.FORGE_MEMORY_FORGE_TEST } : {}) },
            launchArgs: [workspace, '--user-data-dir', path.join(isolated, 'user-data'),
                '--extensions-dir', path.join(isolated, 'extensions'), '--disable-workspace-trust', '--disable-extensions',
                '--skip-welcome', '--skip-release-notes', '--disable-updates']
        });
    } finally {
        await fs.rm(isolated, { recursive: true, force: true, maxRetries: 3 });
    }
}

main().catch(error => { console.error(error); process.exitCode = 1; });