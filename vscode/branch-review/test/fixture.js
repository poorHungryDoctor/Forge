'use strict';

const path = require('node:path');
const { randomUUID } = require('node:crypto');
const fs = require('node:fs/promises');
const { execFile } = require('node:child_process');
const { promisify } = require('node:util');

const run = promisify(execFile);

async function scratchDirectory(prefix) {
    const parent = path.resolve(__dirname, '..', '.vscode-test');
    await fs.mkdir(parent, { recursive: true });
    const root = path.join(parent, `${prefix}-${randomUUID()}`);
    await fs.mkdir(root);
    return root;
}

const existingClone = 'z-existing.cpp';
const branchClone = 'z-topic.cpp';
const cloneSource = `extern int transform(int);
int oldClone(const int* p, int n) {
    int result = 0;
    for (int i = 0; i < n; ++i) {
        int v = transform(p[i]);
        if (v > 0) result ^= v;
        else result -= v;
    }
    return result;
}
`;

async function fixture({ nativeClones = false } = {}) {
    const root = await scratchDirectory('repo');
    const git = async (...args) => (await run('git', ['-C', root, ...args], {
        env: { ...process.env, GIT_TERMINAL_PROMPT: '0' }
    })).stdout;
    try {
        await git('init', '--initial-branch=main');
        await git('config', 'user.name', 'Review test');
        await git('config', 'user.email', 'review@example.invalid');
        await git('config', 'commit.gpgsign', 'false');
        await git('config', 'core.autocrlf', 'false');
        for (const name of ['edit.txt', 'delete.txt', 'old name.txt', 'base-only.txt']) {
            await fs.writeFile(path.join(root, name), `${name}\noriginal\n`);
        }
        if (nativeClones) {
            await fs.writeFile(path.join(root, '.gitignore'), 'build/\ncompile_commands.json\n');
            await fs.writeFile(path.join(root, existingClone), cloneSource);
        }
        await fs.writeFile(path.join(root, 'binary.bin'), Buffer.from([0, 1, 2, 3]));
        await git('add', '.');
        await git('commit', '-m', 'root');
        const ancestor = (await git('rev-parse', 'HEAD')).trim();
        await git('checkout', '-b', 'feature');
        await fs.writeFile(path.join(root, 'edit.txt'), 'header\ncommitted edit\nfooter\n');
        await fs.writeFile(path.join(root, 'added # %.txt'), 'committed addition\n');
        await fs.unlink(path.join(root, 'delete.txt'));
        await fs.rename(path.join(root, 'old name.txt'), path.join(root, 'new name.txt'));
        await fs.writeFile(path.join(root, 'binary.bin'), Buffer.from([0, 4, 5, 6]));
        if (nativeClones)
            await fs.writeFile(path.join(root, branchClone), cloneSource.replace('oldClone', 'newClone'));
        await git('add', '.');
        await git('commit', '-m', 'feature');
        const head = (await git('rev-parse', 'HEAD')).trim();
        await git('checkout', 'main');
        await fs.writeFile(path.join(root, 'base-only.txt'), 'base advanced\n');
        await git('add', '.');
        await git('commit', '-m', 'main advanced');
        await git('update-ref', 'refs/remotes/origin/main', 'HEAD');
        await git('tag', 'base-tag');
        await git('checkout', 'feature');
        if (nativeClones) {
            const flags = process.platform === 'win32' ? ['clang-cl.exe', '/O2', '/c'] : ['clang++', '-O2', '-c'];
            const entries = [existingClone, branchClone].map(file => ({ directory: root, file, arguments: [...flags, file] }));
            await fs.writeFile(path.join(root, 'compile_commands.json'), JSON.stringify(entries));
        }
        await fs.writeFile(path.join(root, 'edit.txt'), 'staged edit\n');
        await git('add', 'edit.txt');
        await fs.writeFile(path.join(root, 'edit.txt'), 'working edit\n');
        await fs.writeFile(path.join(root, 'untracked.txt'), 'untracked\n');
        return { root, git, ancestor, head };
    } catch (error) {
        await fs.rm(root, { recursive: true, force: true });
        throw error;
    }
}

module.exports = { fixture, scratchDirectory, existingClone, branchClone, cloneSource };