'use strict';

const assert = require('node:assert/strict');
const { execFile } = require('node:child_process');
const fs = require('node:fs/promises');
const path = require('node:path');
const { promisify } = require('node:util');
const vscode = require('vscode');
const { existingClone, branchClone, cloneSource } = require('./fixture');

const runFile = promisify(execFile);

async function waitFor(predicate, message, timeout = 15000) {
    const deadline = Date.now() + timeout;
    do {
        const result = predicate();
        if (result) return result;
        await new Promise(resolve => setTimeout(resolve, 50));
    } while (Date.now() < deadline);
    throw new Error(`Timed out waiting for ${message}`);
}

async function startHost(root) {
    let timer;
    try {
        return await Promise.race([
            (async () => {
                const gitExtension = vscode.extensions.getExtension('vscode.git');
                assert.ok(gitExtension, 'Built-in Git extension is available');
                const gitExports = await gitExtension.activate();
                assert.equal(gitExports.enabled, true);
                const api = gitExports.getAPI(1);
                const extension = vscode.extensions.getExtension('poorHungryDoctor.forge-branch-review');
                assert.ok(extension, 'Branch Review extension is available');
                const controller = await extension.activate();
                const repository = await waitFor(() => api.repositories.find(repo =>
                    repo.rootUri.fsPath === vscode.Uri.file(root).fsPath), 'fixture repository in the Git API');
                return { controller, api, repository };
            })(),
            new Promise((resolve, reject) => {
                timer = setTimeout(() => reject(new Error('VS Code host startup exceeded 15 seconds')), 15000);
            })
        ]);
    } finally {
        clearTimeout(timer);
    }
}

async function assertDiff(controller, file, originalText, modifiedText) {
    await controller.openFile(file);
    const input = await waitFor(() => {
        const active = vscode.window.tabGroups.activeTabGroup.activeTab?.input;
        return active instanceof vscode.TabInputTextDiff
            && active.original.path === `/${file.oldPath}`
            && active.modified.path === `/${file.path}` && active;
    }, `native diff tab for ${file.path}`, 5000);
    assert.equal(input.original.scheme, 'forge-review');
    assert.equal(input.modified.scheme, 'forge-review');
    assert.deepEqual(JSON.parse(input.original.query), JSON.parse(JSON.stringify({ root: file.comparison.root, ...file.old })));
    assert.deepEqual(JSON.parse(input.modified.query), JSON.parse(JSON.stringify({ root: file.comparison.root, ...file.new })));
    const original = await vscode.workspace.openTextDocument(input.original);
    const modified = await vscode.workspace.openTextDocument(input.modified);
    assert.equal(original.getText(), originalText);
    assert.equal(modified.getText(), modifiedText);
}

async function assertSimilarDiff(originalPath, modifiedPath, originalText, modifiedText) {
    const input = await waitFor(() => {
        const active = vscode.window.tabGroups.activeTabGroup.activeTab?.input;
        return active instanceof vscode.TabInputTextDiff && active.original.scheme === 'forge-review-similar'
            && active.modified.scheme === 'forge-review-similar' && active.original.path === originalPath
            && active.modified.path === modifiedPath && active;
    }, `native Similar Code diff for ${modifiedPath}`, 5000);
    assert.equal((await vscode.workspace.openTextDocument(input.original)).getText(), originalText);
    assert.equal((await vscode.workspace.openTextDocument(input.modified)).getText(), modifiedText);
}

async function checkSimilar(controller, git, root) {
    const cliLog = async () => {
        try {
            return (await fs.readFile(process.env.FORGE_REVIEW_CLI_LOG, 'utf8')).trim().split('\n').map(line => JSON.parse(line));
        } catch (error) { if (error.code === 'ENOENT') return []; throw error; }
    };
    const getFindings = () => controller.findingsProvider.getChildren();
    const open = async entry => {
        const { command, arguments: args } = controller.findingsProvider.getTreeItem(entry).command;
        await vscode.commands.executeCommand(command, ...args);
    };
    const edit = path.join(root, 'edit.txt');
    let restored = false;
    try {
        await vscode.commands.executeCommand('forgeReview.selectBase', 'refs/remotes/origin/main');
        await vscode.commands.executeCommand('forgeReview.refresh');
        assert.deepEqual(await cliLog(), [], 'Activation and refresh never run Forge');
        const base = (await git('rev-parse', 'refs/remotes/origin/main')).trim();
        await vscode.commands.executeCommand('forgeReview.similarBase');
        assert.deepEqual(getFindings(), [], 'Dirty tracked state does not produce a branch clone list');

        await git('restore', '--source=HEAD', '--staged', '--worktree', '--', 'edit.txt');
        restored = true;
        await vscode.commands.executeCommand('forgeReview.similarBase');
        const [finding] = getFindings();
        assert.equal(getFindings().length, 1);
        assert.match(controller.findingsProvider.getTreeItem(finding).tooltip, /132 bits.*28 matched tokens/s);
        assert.deepEqual((await cliLog()).map(run => run.args), [['--base', base], ['--base', base]]);
        assert.ok((await cliLog()).every(run => vscode.Uri.file(run.cwd).fsPath === vscode.Uri.file(root).fsPath));

        const document = await vscode.workspace.openTextDocument(vscode.Uri.file(edit));
        const editor = await vscode.window.showTextDocument(document);
        assert.equal(await editor.edit(builder => builder.replace(document.lineAt(1).range, 'UNSAVED editor text')), true);
        assert.equal(document.isDirty, true);
        await open(finding);
        await assertSimilarDiff('/base-only.txt', '/edit.txt', 'original\n', 'committed edit\n');
        assert.equal(document.isDirty, true, 'Opening a committed clone diff never saves the editor');
        await vscode.window.showTextDocument(document);
        await vscode.commands.executeCommand('workbench.action.files.revert');
        assert.equal(document.isDirty, false);

        await fs.writeFile(edit, 'staged edit\n');
        await git('add', '--', 'edit.txt');
        await fs.writeFile(edit, 'working edit\n');
        restored = false;
        await vscode.commands.executeCommand('forgeReview.similarAll');
        assert.equal(getFindings().length, 2, 'Whole-repository clone scan retains both fixture groups');
        await vscode.window.showTextDocument(vscode.Uri.file(edit));
        await vscode.commands.executeCommand('forgeReview.similarCurrentFile');
        assert.equal(getFindings().length, 1, 'Current-file scan filters the repository groups');
        await open(getFindings()[0]);
        await assertSimilarDiff('/base-only.txt', '/edit.txt', 'original\n', 'working edit\n');
        const workingPreview = vscode.window.tabGroups.activeTabGroup.activeTab.input.modified.toString();
        await fs.writeFile(edit, 'saved after scan\n');
        try {
            await open(getFindings()[0]);
            assert.equal(vscode.window.tabGroups.activeTabGroup.activeTab.input.modified.toString(), workingPreview,
                'Changed disk contents cannot open under earlier working-tree findings');
        } finally { await fs.writeFile(edit, 'working edit\n'); }

        const query = 'reusable "helper"; do not split';
        await vscode.commands.executeCommand('forgeReview.similarFind', query);
        const [hit] = getFindings();
        const item = controller.findingsProvider.getTreeItem(hit);
        assert.equal(item.label, 'reusableHelper');
        assert.match(item.tooltip, /int reusableHelper\(\).*BM25 score 9.25/s);
        await open(hit);
        const helper = await waitFor(() => {
            const active = vscode.window.activeTextEditor?.document;
            return active?.uri.scheme === 'forge-review-similar' && active.uri.path === '/base-only.txt' && active;
        }, 'read-only helper excerpt', 5000);
        assert.equal(helper.getText(), 'original\n');
        assert.deepEqual((await cliLog()).slice(2).map(run => run.args), [['--all'], ['--all'], ['--find', query]]);
        await vscode.commands.executeCommand('forgeReview.refresh');
        assert.equal(getFindings().length, 0, 'Refresh removes stale findings without rescanning');
        assert.equal((await cliLog()).length, 5);
        console.log('PASS: native Similar Code view commands, resolved base and dirty rejection, pinned native clone diff, current-file working tree, and helper preview');
    } finally {
        if (restored) {
            await fs.writeFile(edit, 'staged edit\n');
            await git('add', '--', 'edit.txt');
            await fs.writeFile(edit, 'working edit\n');
        }
    }
}

async function checkNativeSimilar(controller, git, root, forge) {
    const config = vscode.workspace.getConfiguration('forgeReview');
    await config.update('forgePath', forge, vscode.ConfigurationTarget.Global);
    await vscode.commands.executeCommand('forgeReview.similarBase');
    assert.deepEqual(controller.findingsProvider.getChildren(), [], 'The real CLI rejects dirty tracked state');
    const edit = path.join(root, 'edit.txt');
    await git('restore', '--source=HEAD', '--staged', '--worktree', '--', 'edit.txt');
    try {
        await vscode.commands.executeCommand('forgeReview.similarBase');
        const [finding, ...rest] = controller.findingsProvider.getChildren();
        assert.ok(finding, 'The built Forge and pinned Clang must report a branch clone');
        assert.equal(rest.length, 0);
        assert.equal(finding.scan.pinned.head, process.env.FORGE_REVIEW_HEAD);
        assert.equal(finding.scan.pinned.mergeBase, process.env.FORGE_REVIEW_ANCESTOR);
        assert.equal(finding.bits > 0 && finding.tokens >= 4, true);
        assert.deepEqual(finding.left.map(range => range.file), [existingClone]);
        assert.deepEqual(finding.right.map(range => range.file), [branchClone]);
        const { command, arguments: args } = controller.findingsProvider.getTreeItem(finding).command;
        await vscode.commands.executeCommand(command, ...args);
        const excerpt = (text, range) => text.split('\n').slice(range.first - 1, range.last).join('\n') + '\n';
        await assertSimilarDiff(`/${existingClone}`, `/${branchClone}`,
            excerpt(cloneSource, finding.left[0]), excerpt(cloneSource.replace('oldClone', 'newClone'), finding.right[0]));
        console.log('PASS: built Forge and pinned Clang through the native Branch Review clone diff');
    } finally {
        await fs.writeFile(edit, 'staged edit\n');
        await git('add', '--', 'edit.txt');
        await fs.writeFile(edit, 'working edit\n');
    }
}

async function run() {
    const root = process.env.FORGE_REVIEW_FIXTURE_ROOT;
    assert.ok(root, 'Run these host tests through runIntegration.js');
    assert.equal(vscode.workspace.workspaceFolders?.length, 1);
    assert.equal(vscode.workspace.workspaceFolders[0].uri.fsPath, vscode.Uri.file(root).fsPath);
    const { controller, api, repository } = await startHost(root);
    const nativeForge = process.env.FORGE_REVIEW_FORGE_TEST;
    const git = async (...args) => (await runFile(api.git.path, ['-C', root, ...args], {
        env: { ...process.env, GIT_TERMINAL_PROMPT: '0', GIT_OPTIONAL_LOCKS: '0' }
    })).stdout;
    const repositoryState = async () => ({
        status: await git('status', '--porcelain', '-z'),
        refs: await git('show-ref'),
        head: await git('rev-parse', 'HEAD')
    });
    const before = await repositoryState();
    assert.equal(before.head.trim(), process.env.FORGE_REVIEW_HEAD);
    assert.equal((await git('symbolic-ref', '--short', 'HEAD')).trim(), 'feature');
    assert.ok(before.status.includes('MM edit.txt\0'), 'Fixture includes staged and working edits');
    assert.ok(before.status.includes('?? untracked.txt\0'), 'Fixture includes an untracked file');
    try {
        const config = vscode.workspace.getConfiguration('diffEditor');
        await config.update('renderSideBySide', true, vscode.ConfigurationTarget.Global);
        await config.update('useInlineViewWhenSpaceIsLimited', false, vscode.ConfigurationTarget.Global);
        assert.equal(await controller.selectRepository(repository), true);
        await controller.selectBase('refs/remotes/origin/main');
        const files = await controller.provider.getChildren();
        assert.deepEqual(files.map(file => [file.path, file.status]), [
            ['added # %.txt', 'A'], ['binary.bin', 'M'], ['delete.txt', 'D'],
            ['edit.txt', 'M'], ['new name.txt', 'R'], ...(nativeForge ? [[branchClone, 'A']] : [])
        ]);
        for (const file of files) {
            assert.equal(file.comparison.mergeBase, process.env.FORGE_REVIEW_ANCESTOR);
            assert.equal(file.comparison.head, process.env.FORGE_REVIEW_HEAD);
            assert.equal(file.comparison.headName, 'feature');
            assert.equal(file.comparison.baseRef, 'refs/remotes/origin/main');
        }
        assert.notEqual((await git('rev-parse', 'refs/remotes/origin/main')).trim(), files[0].comparison.mergeBase);
        assert.equal(files.find(file => file.path === 'binary.bin').binary, true);
        const renamed = files.find(file => file.status === 'R');
        assert.equal(renamed.oldPath, 'old name.txt');
        const item = controller.provider.getTreeItem(renamed);
        assert.equal(item.label, 'new name.txt');
        assert.equal(item.description, 'Renamed');
        assert.match(item.tooltip, /Renamed\nold name\.txt -> new name\.txt/);
        assert.ok(item.tooltip.includes(`merge-base ${process.env.FORGE_REVIEW_ANCESTOR.slice(0, 8)}`));
        console.log('PASS: merge-base comparison, five statuses, binary flag and rename tree tooltip');

        await assertDiff(controller, renamed, 'old name.txt\noriginal\n', 'old name.txt\noriginal\n');
        await assertDiff(controller, files.find(file => file.status === 'A'), '', 'committed addition\n');
        await assertDiff(controller, files.find(file => file.status === 'D'), 'delete.txt\noriginal\n', '');
        await assertDiff(controller, files.find(file => file.path === 'edit.txt'), 'edit.txt\noriginal\n', 'header\ncommitted edit\nfooter\n');
        console.log('PASS: native forge-review diff tabs and committed rename/add/delete/modify documents');

        await vscode.commands.executeCommand('forgeReview.previousFile');
        assert.equal(vscode.window.tabGroups.activeTabGroup.activeTab.input.modified.path, '/added # %.txt');
        await vscode.commands.executeCommand('forgeReview.previousFile');
        const modified = vscode.window.tabGroups.activeTabGroup.activeTab.input.modified;
        assert.equal(modified.path, '/added # %.txt');
        console.log('PASS: native tree reveal, previous-file navigation and first-file boundary');

        await controller.selectBase('HEAD');
        await controller.refresh();
        assert.deepEqual(await controller.provider.getChildren(), []);
        await controller.selectBase('refs/remotes/origin/main');
        assert.equal((await controller.provider.getChildren()).length, files.length);
        await controller.selectBase('refs/remotes/origin/missing');
        assert.deepEqual(await controller.provider.getChildren(), []);
        await controller.refresh();
        assert.deepEqual(await controller.provider.getChildren(), []);
        console.log('PASS: HEAD and missing-ref refreshes clear comparison files');
        await checkSimilar(controller, git, root);
        if (nativeForge) {
            await controller.selectBase('refs/remotes/origin/main');
            await checkNativeSimilar(controller, git, root, nativeForge);
        }
    } finally {
        assert.deepEqual(await repositoryState(), before, 'Review must not change dirty status, refs or HEAD');
    }
    console.log('PASS: Git porcelain status, refs and HEAD unchanged');
}

module.exports = { run };