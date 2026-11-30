'use strict';

const path = require('node:path');
const fs = require('node:fs/promises');
const { existsSync } = require('node:fs');
const { execFileSync } = require('node:child_process');
const { fixture, scratchDirectory } = require('./fixture');

function installedVSCode() {
    if (process.env.VSCODE_EXECUTABLE_PATH) {
        const executable = path.resolve(process.env.VSCODE_EXECUTABLE_PATH);
        if (!existsSync(executable)) throw new Error(`VS Code executable not found: ${executable}`);
        return executable;
    }
    if (process.platform !== 'win32') return undefined;
    let paths;
    try {
        paths = execFileSync('where.exe', ['code'], { encoding: 'utf8', windowsHide: true }).trim().split(/\r?\n/);
    } catch {
        return undefined;
    }
    for (const cli of paths) {
        const executable = path.resolve(path.dirname(cli), '..', 'Code.exe');
        if (existsSync(executable)) return executable;
    }
    return undefined;
}

async function main() {
    let repo;
    let userDataDir;
    try {
        delete process.env.ELECTRON_RUN_AS_NODE;
        const { runTests } = require('@vscode/test-electron');
        const vscodeExecutablePath = installedVSCode();
        const forge = process.env.FORGE_REVIEW_FORGE_TEST && path.resolve(process.env.FORGE_REVIEW_FORGE_TEST);
        if (forge && !existsSync(forge)) throw new Error(`Built Forge executable not found: ${forge}`);
        repo = await fixture({ nativeClones: Boolean(forge) });
        await fs.copyFile(path.join(__dirname, 'similarCliFixture.js'), path.join(repo.root, 'similar'));
        userDataDir = await scratchDirectory('profile');
        const user = path.join(userDataDir, 'User');
        await fs.mkdir(user);
        await fs.writeFile(path.join(user, 'settings.json'), JSON.stringify({
            'forgeReview.forgePath': process.execPath,
            'diffEditor.renderSideBySide': true,
            'diffEditor.useInlineViewWhenSpaceIsLimited': false
        }));
        await runTests({
            vscodeExecutablePath,
            extensionDevelopmentPath: path.resolve(__dirname, '..'),
            extensionTestsPath: path.join(__dirname, 'integration.js'),
            extensionTestsEnv: {
                FORGE_REVIEW_FIXTURE_ROOT: repo.root,
                FORGE_REVIEW_ANCESTOR: repo.ancestor,
                FORGE_REVIEW_HEAD: repo.head,
                FORGE_REVIEW_CLI_LOG: path.join(userDataDir, 'forge-cli.jsonl'),
                ...(forge ? { FORGE_REVIEW_FORGE_TEST: forge } : {})
            },
            launchArgs: [repo.root, '--disable-extensions', '--disable-workspace-trust',
                '--skip-welcome', '--skip-release-notes', '--user-data-dir', userDataDir,
                '--extensions-dir', path.join(userDataDir, 'extensions')]
        });
    } finally {
        await Promise.all([repo?.root, userDataDir].filter(Boolean).map(root =>
            fs.rm(root, { recursive: true, force: true, maxRetries: 5, retryDelay: 100 })));
    }
}

main().catch(error => {
    console.error('Branch Review host tests failed:', error);
    process.exitCode = 1;
});