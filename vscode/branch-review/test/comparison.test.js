'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const path = require('node:path');
const fs = require('node:fs/promises');
const { execFile } = require('node:child_process');
const { promisify } = require('node:util');
const { compare, listRefs, readSnapshot, parseChanges, readCommittedRange, readWorkingRange,
    forgeExecutable, runSimilar } = require('../extension');
const { fixture, scratchDirectory } = require('./fixture');

const run = promisify(execFile);

test('compares merge-base to committed HEAD, preserving statuses, renames, binary files and dirty state', async () => {
    const repo = await fixture();
    try {
        const before = await repo.git('status', '--porcelain=v1', '-z');
        const refsBefore = await repo.git('show-ref');
        const result = await compare('git', repo.root, 'refs/remotes/origin/main');
        assert.equal(result.mergeBase, repo.ancestor);
        assert.equal(result.head, repo.head);
        assert.equal(result.headName, 'feature');
        assert.deepEqual(result.files.map(file => [file.path, file.status]), [
            ['added # %.txt', 'A'], ['binary.bin', 'M'], ['delete.txt', 'D'],
            ['edit.txt', 'M'], ['new name.txt', 'R']
        ]);
        const renamed = result.files.find(file => file.status === 'R');
        assert.equal(renamed.oldPath, 'old name.txt');
        assert.equal(await readSnapshot('git', repo.root, renamed.old), 'old name.txt\noriginal\n');
        assert.equal(await readSnapshot('git', repo.root, renamed.new), 'old name.txt\noriginal\n');
        const edited = result.files.find(file => file.path === 'edit.txt');
        assert.equal(await readSnapshot('git', repo.root, edited.new), 'header\ncommitted edit\nfooter\n');
        const added = result.files.find(file => file.status === 'A');
        assert.equal(await readSnapshot('git', repo.root, added.old), '');
        const deleted = result.files.find(file => file.status === 'D');
        assert.equal(await readSnapshot('git', repo.root, deleted.new), '');
        assert.equal(result.files.find(file => file.path === 'binary.bin').binary, true);
        assert.equal(await repo.git('status', '--porcelain=v1', '-z'), before);
        assert.equal(await repo.git('show-ref'), refsBefore);
        assert.equal((await repo.git('rev-parse', 'HEAD')).trim(), repo.head);
        await repo.git('update-ref', 'refs/heads/feature', repo.ancestor);
        assert.equal(await readSnapshot('git', repo.root, edited.new), 'header\ncommitted edit\nfooter\n');
    } finally {
        await fs.rm(repo.root, { recursive: true, force: true });
    }
});

test('reads exact committed or working spans and refuses unsafe, oversized and out-of-date occurrences', async () => {
    const repo = await fixture();
    const outside = await scratchDirectory('outside');
    const range = (file, first = 1, last = first) => ({ file, first, last });
    try {
        assert.equal(await readCommittedRange('git', repo.root, repo.head, range('edit.txt', 2)), 'committed edit\n');
        assert.equal(await readCommittedRange('git', repo.root, repo.head, range('added # %.txt')), 'committed addition\n');
        assert.equal(await readWorkingRange(repo.root, range('edit.txt')), 'working edit\n');
        await assert.rejects(readCommittedRange('git', repo.root, repo.head, range('edit.txt', 3, 4)), /range no longer exists/);
        await assert.rejects(readCommittedRange('git', repo.root, repo.head, range('binary.bin')), /Binary/);
        for (const file of ['../edit.txt', '/edit.txt', 'x\\..\\edit.txt', '.git/config', 'C:/edit.txt', 'file.txt:secret']) {
            await assert.rejects(readWorkingRange(repo.root, range(file)), /Invalid working-tree source range/);
        }
        await fs.symlink(outside, path.join(repo.root, 'outside-link'), process.platform === 'win32' ? 'junction' : 'dir');
        await fs.writeFile(path.join(outside, 'source.txt'), 'outside secret\n');
        await assert.rejects(readWorkingRange(repo.root, range('outside-link/source.txt')), /symbolic link|outside/);
        await fs.writeFile(path.join(repo.root, 'wide.txt'), '🚀'.repeat(32769));
        await assert.rejects(readWorkingRange(repo.root, range('wide.txt')), /128 KiB/);
        await fs.writeFile(path.join(repo.root, 'large.txt'), Buffer.alloc(2 * 1024 * 1024 + 1));
        await assert.rejects(readWorkingRange(repo.root, range('large.txt')), /2 MiB/);
    } finally { await Promise.all([repo.root, outside].map(root => fs.rm(root, { recursive: true, force: true }))); }
});

test('resolves Forge only through a user absolute path or absolute PATH entries outside the workspace', async () => {
    const workspace = await scratchDirectory('workspace');
    const bin = await scratchDirectory('bin');
    const name = process.platform === 'win32' ? 'forge.exe' : 'forge';
    try {
        for (const folder of [workspace, bin]) await fs.writeFile(path.join(folder, name), '', { mode: 0o755 });
        const trusted = await fs.realpath(path.join(bin, name));
        assert.equal(await forgeExecutable(trusted, [workspace]), trusted);
        assert.equal(await forgeExecutable('', [workspace], ['.', workspace, bin].join(path.delimiter)), trusted);
        await assert.rejects(forgeExecutable(path.join(workspace, name), [workspace]), /outside the workspace/);
        await assert.rejects(forgeExecutable(name, [workspace]), /absolute/);
        await assert.rejects(forgeExecutable('', [workspace], ['.', workspace].join(path.delimiter)), /not found/);
    } finally { await Promise.all([workspace, bin].map(root => fs.rm(root, { recursive: true, force: true }))); }
});

test('bounds Forge stdout, rejects invalid JSON and aborts a live CLI invocation', async () => {
    const root = await scratchDirectory('cli');
    const cli = path.join(__dirname, 'similarCliFixture.js');
    const abort = new AbortController();
    try {
        await fs.copyFile(cli, path.join(root, 'similar'));
        await assert.rejects(runSimilar(process.execPath, root, ['--find', 'overflow'], abort.signal), /8 MiB/);
        await assert.rejects(runSimilar(process.execPath, root, ['--find', 'malformed'], abort.signal), /valid Similar Code JSON/);
        const run = assert.rejects(runSimilar(process.execPath, root, ['--find', 'slow'], abort.signal), { name: 'AbortError' });
        setImmediate(() => abort.abort());
        await run;
    } finally {
        await fs.rm(root, { recursive: true, force: true });
    }
});

test('lists local, cached remote and tag refs; rejects missing, option-like and unrelated refs clearly', async () => {
    const repo = await fixture();
    try {
        const refs = await listRefs('git', repo.root);
        assert.ok(refs.some(ref => ref.ref === 'refs/heads/main' && ref.kind === 'Local branch'));
        assert.ok(refs.some(ref => ref.ref === 'refs/remotes/origin/main' && ref.kind === 'Remote branch (local cache)'));
        assert.ok(refs.some(ref => ref.ref === 'refs/tags/base-tag' && ref.kind === 'Tag'));
        await assert.rejects(compare('git', repo.root, 'origin/missing'), /not available locally.*fetch/i);
        await assert.rejects(compare('git', repo.root, '--help'), /Invalid base ref/);
        const tree = (await repo.git('rev-parse', 'HEAD^{tree}')).trim();
        const unrelated = (await repo.git('commit-tree', tree, '-m', 'unrelated')).trim();
        await assert.rejects(compare('git', repo.root, unrelated), /No common ancestor/);
        await repo.git('checkout', '--detach', repo.head);
        assert.match((await compare('git', repo.root, 'main')).headName, /detached/i);
        assert.equal((await compare('git', repo.root, 'HEAD')).files.length, 0);
    } finally {
        await fs.rm(repo.root, { recursive: true, force: true });
    }
});

test('reports an unborn HEAD and rejects binary or invalid text snapshots instead of decoding garbage', async () => {
    const root = await scratchDirectory('empty-repo');
    try {
        await run('git', ['-C', root, 'init']);
        await assert.rejects(compare('git', root, 'main'), /HEAD has no commit/);
        await fs.writeFile(path.join(root, 'empty.txt'), '');
        const { stdout } = await run('git', ['-C', root, 'hash-object', '-w', 'empty.txt'], { encoding: 'utf8' });
        await assert.rejects(readSnapshot('git', root, { oid: stdout.trim(), mode: '100644', binary: true }), /Binary/);
        await assert.rejects(readSnapshot('git', root, { oid: 'b'.repeat(40), mode: '100644' }), /Snapshot object is unavailable locally.*Fetch missing/);
        assert.equal(await readSnapshot('git', root, { oid: 'a'.repeat(40), mode: '160000' }), `Subproject commit ${'a'.repeat(40)}\n`);
    } finally {
        await fs.rm(root, { recursive: true, force: true });
    }
});

test('rejects a partial clone with a missing blob without fetching or changing its object store', async () => {
    const repo = await fixture();
    const previousTrace = process.env.GIT_TRACE;
    try {
        const oid = (await repo.git('rev-parse', 'HEAD:edit.txt')).trim();
        const objects = path.join(repo.root, '.git', 'objects');
        const blob = path.join(objects, oid.slice(0, 2), oid.slice(2));
        await fs.unlink(blob);
        await repo.git('config', 'extensions.partialClone', 'origin');
        await repo.git('config', 'remote.origin.promisor', 'true');
        await repo.git('config', 'remote.origin.url', 'https://example.invalid');
        const before = (await fs.readdir(objects, { recursive: true })).sort();
        const tracePath = path.join(repo.root, 'git-trace.log');
        process.env.GIT_TRACE = tracePath;
        const missing = /partial clone requires|bad object|missing|unable|not a valid/i;
        await assert.rejects(compare('git', repo.root, 'refs/remotes/origin/main'), missing);
        await assert.rejects(readSnapshot('git', repo.root, { oid, mode: '100644' }), missing);
        assert.deepEqual((await fs.readdir(objects, { recursive: true })).sort(), before);
        await assert.rejects(fs.access(blob), { code: 'ENOENT' });
        const trace = await fs.readFile(tracePath, 'utf8');
        assert.match(trace, /built-in: git /);
        assert.doesNotMatch(trace, /(?:run_command|child_start|built-in):[^\r\n]*\bfetch\b/i);
    } finally {
        if (previousTrace === undefined) delete process.env.GIT_TRACE;
        else process.env.GIT_TRACE = previousTrace;
        await fs.rm(repo.root, { recursive: true, force: true });
    }
});

test('includes committed gitlink changes despite submodule ignore settings and reads their pseudo snapshots', async () => {
    const repo = await fixture();
    try {
        await repo.git('update-index', '--add', '--cacheinfo', `160000,${repo.ancestor},module`);
        await repo.git('commit', '-m', 'add gitlink');
        const base = (await repo.git('rev-parse', 'HEAD')).trim();
        await repo.git('update-index', '--cacheinfo', `160000,${repo.head},module`);
        await repo.git('commit', '-m', 'update gitlink');
        await repo.git('config', 'diff.ignoreSubmodules', 'all');
        await repo.git('config', 'submodule.module.ignore', 'all');
        const result = await compare('git', repo.root, base);
        assert.equal(result.mergeBase, base);
        assert.deepEqual(result.files, [{
            path: 'module', oldPath: 'module', status: 'M', binary: false,
            old: { oid: repo.ancestor, mode: '160000', binary: false },
            new: { oid: repo.head, mode: '160000', binary: false }
        }]);
        const [gitlink] = result.files;
        assert.equal(await readSnapshot('git', repo.root, gitlink.old), `Subproject commit ${repo.ancestor}\n`);
        assert.equal(await readSnapshot('git', repo.root, gitlink.new), `Subproject commit ${repo.head}\n`);
    } finally {
        await fs.rm(repo.root, { recursive: true, force: true });
    }
});

test('rejects invalid UTF-8 and UTF-32 blobs but decodes BOM-marked UTF-16LE snapshots', async () => {
    const repo = await fixture();
    try {
        const cases = [
            { bytes: Buffer.from([0xff]), error: /Unsupported text encoding/ },
            { bytes: Buffer.from([0xff, 0xfe, 0, 0, 0x41, 0, 0, 0]), error: /UTF-32/ },
            { bytes: Buffer.concat([Buffer.from([0xff, 0xfe]), Buffer.from('hello', 'utf16le')]), text: 'hello' }
        ];
        for (const entry of cases) {
            await fs.writeFile(path.join(repo.root, 'encoded.txt'), entry.bytes);
            const oid = (await repo.git('hash-object', '-w', 'encoded.txt')).trim();
            const snapshot = { oid, mode: '100644' };
            if (entry.error) await assert.rejects(readSnapshot('git', repo.root, snapshot), entry.error);
            else assert.equal(await readSnapshot('git', repo.root, snapshot), entry.text);
        }
    } finally {
        await fs.rm(repo.root, { recursive: true, force: true });
    }
});

test('parses literal tabs and newlines, binary rename NUL pairs and modes, and rejects unsupported records', () => {
    const oldOid = 'a'.repeat(40);
    const newOid = 'b'.repeat(40);
    const zeroOid = '0'.repeat(40);
    const addedPath = 'added\tfile\n.txt';
    const oldPath = 'old\tname\n.bin';
    const newPath = 'renamed\tfile\n.bin';
    const raw = [
        `:100644 100755 ${oldOid} ${newOid} R087`, oldPath, newPath,
        `:100644 120000 ${oldOid} ${newOid} T`, 'mode.txt',
        `:100755 000000 ${oldOid} ${zeroOid} D`, 'deleted.txt',
        `:000000 100644 ${zeroOid} ${newOid} A`, addedPath, ''
    ].join('\0');
    const stats = ['-\t-\t', oldPath, newPath, '1\t1\tmode.txt', '0\t1\tdeleted.txt', `1\t0\t${addedPath}`, ''].join('\0');
    assert.deepEqual(parseChanges(raw, stats), [
        {
            path: addedPath, oldPath: addedPath, status: 'A', binary: false,
            old: { oid: undefined, mode: '000000', binary: false },
            new: { oid: newOid, mode: '100644', binary: false }
        },
        {
            path: 'deleted.txt', oldPath: 'deleted.txt', status: 'D', binary: false,
            old: { oid: oldOid, mode: '100755', binary: false },
            new: { oid: undefined, mode: '000000', binary: false }
        },
        {
            path: 'mode.txt', oldPath: 'mode.txt', status: 'T', binary: false,
            old: { oid: oldOid, mode: '100644', binary: false },
            new: { oid: newOid, mode: '120000', binary: false }
        },
        {
            path: newPath, oldPath, status: 'R', binary: true,
            old: { oid: oldOid, mode: '100644', binary: true },
            new: { oid: newOid, mode: '100755', binary: true }
        }
    ]);
    assert.throws(() => parseChanges(`:100644 100644 ${oldOid} ${newOid} U\0conflict.txt\0`, ''), /Unsupported Git change record/);
});