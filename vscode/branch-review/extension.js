'use strict';

const { execFile } = require('node:child_process');
const { randomUUID } = require('node:crypto');
const { promisify, TextDecoder } = require('node:util');
const fs = require('node:fs/promises');
const { constants } = require('node:fs');
const path = require('node:path');

const runFile = promisify(execFile);
const outputLimit = 32 * 1024 * 1024;
const similarOutputLimit = 8 * 1024 * 1024;
const workingFileLimit = 2 * 1024 * 1024;
const rangeByteLimit = 128 * 1024;
const rangeLineLimit = 400;
const objectId = /^(?:[0-9a-f]{40}|[0-9a-f]{64})$/;
const lazyFetchSupport = new Map();
const gitEnv = { GIT_OPTIONAL_LOCKS: '0', GIT_TERMINAL_PROMPT: '0', GIT_NO_LAZY_FETCH: '1', GIT_NO_REPLACE_OBJECTS: '1' };

async function supportsNoLazyFetch(gitPath) {
    if (!lazyFetchSupport.has(gitPath)) {
        lazyFetchSupport.set(gitPath, runFile(gitPath, ['--no-lazy-fetch', '--version'], { windowsHide: true })
            .then(() => true, () => false));
    }
    return lazyFetchSupport.get(gitPath);
}

async function checkLocalObjects(gitPath, root, signal) {
    if (await supportsNoLazyFetch(gitPath)) return;
    const config = await git(gitPath, root, ['config', '--get-regexp', '^(extensions[.]partialclone|remote[.].*[.]promisor)$'], 'utf8', signal)
        .catch(error => { if (error.code === 1) return ''; throw error; });
    if (config.split('\n').some(line => /^extensions\.partialclone /i.test(line)
        || /^remote\..*\.promisor (true|1|yes|on)\s*$/i.test(line))) {
        throw new Error('This partial clone requires Git with --no-lazy-fetch support. Upgrade Git or use a full local clone; no objects were fetched.');
    }
}

async function git(gitPath, root, args, encoding = 'utf8', signal) {
    try {
        const noLazyFetch = await supportsNoLazyFetch(gitPath);
        return (await runFile(gitPath, [...(noLazyFetch ? ['--no-lazy-fetch'] : []), '-c', 'protocol.allow=never', '-C', root, ...args], {
            encoding, maxBuffer: outputLimit, windowsHide: true, shell: false, signal,
            env: { ...process.env, ...gitEnv }
        })).stdout;
    } catch (error) {
        if (error.code === 'ERR_CHILD_PROCESS_STDIO_MAXBUFFER') {
            throw new Error('Git output exceeds the 32 MiB review limit.');
        }
        throw error;
    }
}

async function listRefs(gitPath, root) {
    const output = await git(gitPath, root, ['for-each-ref', '--format=%(refname)%00%(symref)',
        'refs/heads/', 'refs/remotes/', 'refs/tags/']);
    return output.trimEnd().split('\n').filter(Boolean).map(line => line.split('\0'))
        .filter(([, symbolic]) => !symbolic).map(([ref]) => ({
            ref,
            name: ref.replace(/^refs\/(heads|remotes|tags)\//, ''),
            kind: ref.startsWith('refs/heads/') ? 'Local branch'
                : ref.startsWith('refs/remotes/') ? 'Remote branch (local cache)' : 'Tag'
        }));
}

function validateRef(ref) {
    if (typeof ref !== 'string' || !ref.trim() || ref.startsWith('-') || /[\0\r\n]/.test(ref)) {
        throw new Error('Invalid base ref. Enter a local branch, cached remote ref, tag, or commit.');
    }
    return ref.trim();
}

async function resolveCommit(gitPath, root, ref) {
    return (await git(gitPath, root, ['rev-parse', '--verify', '--end-of-options', `${ref}^{commit}`])).trim();
}

function parseChanges(raw, stats) {
    const binaryPaths = new Set();
    const statFields = stats.split('\0');
    for (let index = 0; index < statFields.length - 1; index++) {
        const entry = statFields[index];
        const firstTab = entry.indexOf('\t');
        const secondTab = entry.indexOf('\t', firstTab + 1);
        if (firstTab < 0 || secondTab < 0) throw new Error('Invalid Git numstat output.');
        let filename = entry.slice(secondTab + 1);
        if (!filename) {
            index++;
            filename = statFields[++index];
        }
        if (entry.slice(0, secondTab) === '-\t-') binaryPaths.add(filename);
    }
    const fields = raw.split('\0');
    const files = [];
    for (let index = 0; index < fields.length - 1; index++) {
        const match = fields[index].match(/^:(\d{6}) (\d{6}) ([0-9a-f]+) ([0-9a-f]+) ([AMDRCT])\d*$/);
        if (!match) throw new Error('Unsupported Git change record.');
        const [, oldMode, newMode, oldOid, newOid, status] = match;
        const oldPath = fields[++index];
        const filename = status === 'R' || status === 'C' ? fields[++index] : oldPath;
        const binary = binaryPaths.has(filename);
        files.push({
            path: filename, oldPath, status, binary,
            old: { oid: /^0+$/.test(oldOid) ? undefined : oldOid, mode: oldMode, binary },
            new: { oid: /^0+$/.test(newOid) ? undefined : newOid, mode: newMode, binary }
        });
    }
    return files.sort((left, right) => left.path < right.path ? -1 : left.path > right.path ? 1 : 0);
}

async function compare(gitPath, root, baseRef) {
    const ref = validateRef(baseRef);
    await checkLocalObjects(gitPath, root);
    let head;
    try {
        head = await resolveCommit(gitPath, root, 'HEAD');
    } catch {
        throw new Error('HEAD has no commit, or the repository is unavailable. Commit on the current branch before reviewing.');
    }
    let base;
    try {
        base = await resolveCommit(gitPath, root, ref);
    } catch {
        throw new Error(`Base ref "${ref}" is not available locally as a commit. Choose another ref or fetch it explicitly with Git, then refresh.`);
    }
    let mergeBase;
    try {
        const ancestors = (await git(gitPath, root, ['merge-base', '--all', base, head])).trim().split('\n');
        if (ancestors.length !== 1 || !ancestors[0]) throw new Error('ambiguous');
        mergeBase = ancestors[0];
    } catch (error) {
        if (error.message === 'ambiguous') throw new Error('Multiple merge bases; this comparison is ambiguous. Choose a different base ref.');
        throw new Error('No common ancestor is available locally. Histories may be unrelated or shallow; fetch history explicitly, then refresh.');
    }
    const options = ['--no-ext-diff', '--no-textconv', '--find-renames', '--ignore-submodules=none'];
    const [raw, stats, branch] = await Promise.all([
        git(gitPath, root, ['diff', ...options, '--raw', '--no-abbrev', '-z', mergeBase, head, '--']),
        git(gitPath, root, ['diff', ...options, '--numstat', '-z', mergeBase, head, '--']),
        git(gitPath, root, ['symbolic-ref', '--quiet', '--short', 'HEAD']).catch(() => '')
    ]);
    return { root, baseRef: ref, base, head, mergeBase, headName: branch.trim() || `detached ${head.slice(0, 8)}`,
        files: parseChanges(raw, stats) };
}

async function readSnapshot(gitPath, root, snapshot, signal) {
    if (snapshot.binary) throw new Error('Binary file: text diff is unavailable.');
    if (!snapshot.oid) return '';
    if (!/^[0-9a-f]{40,64}$/.test(snapshot.oid)) throw new Error('Invalid snapshot object ID.');
    if (snapshot.mode === '160000') return `Subproject commit ${snapshot.oid}\n`;
    await checkLocalObjects(gitPath, root, signal);
    let bytes;
    try {
        bytes = await git(gitPath, root, ['cat-file', 'blob', snapshot.oid], null, signal);
    } catch (error) {
        if (error.code === 128) {
            throw new Error('Snapshot object is unavailable locally. Fetch missing history or objects explicitly with Git, then refresh.');
        }
        throw error;
    }
    return decodeText(bytes);
}

function decodeText(bytes) {
    let encoding = 'utf-8';
    if (bytes.subarray(0, 4).equals(Buffer.from([0xff, 0xfe, 0, 0]))
        || bytes.subarray(0, 4).equals(Buffer.from([0, 0, 0xfe, 0xff]))) {
        throw new Error('Unsupported text encoding: UTF-32.');
    }
    if (bytes[0] === 0xff && bytes[1] === 0xfe) encoding = 'utf-16le';
    else if (bytes[0] === 0xfe && bytes[1] === 0xff) encoding = 'utf-16be';
    else if (bytes.includes(0)) throw new Error('Binary file: text diff is unavailable.');
    try {
        return new TextDecoder(encoding, { fatal: true }).decode(bytes);
    } catch {
        throw new Error('Unsupported text encoding. Review supports UTF-8 and BOM-marked UTF-16; bytes were not silently replaced.');
    }
}

function relativeSourcePath(file) {
    return typeof file === 'string' && file.length <= 4096 && !/[\\:\x00-\x1f\x7f]/.test(file)
        && file.split('/').every(part => part && part !== '.' && part !== '..' && part.toLowerCase() !== '.git'
            && (process.platform !== 'win32' || !(/[<>|"?!*]/.test(part) || /[ .]$/.test(part)
                || /^(?:con|prn|aux|nul|conin\$|conout\$|(?:com|lpt)[1-9¹²³])(?:[ .]|$)/i.test(part))));
}

function relativeWithin(root, target) {
    const relative = path.relative(root, target);
    if (relative === '..' || relative.startsWith(`..${path.sep}`) || path.isAbsolute(relative)) return undefined;
    return relative;
}

function sourceRange(value) {
    if (!relativeSourcePath(value?.file) || !Number.isSafeInteger(value.first) || !Number.isSafeInteger(value.last)
        || value.first < 1 || value.last < value.first || value.last - value.first >= rangeLineLimit) return undefined;
    return { file: value.file, first: value.first, last: value.last };
}

function rangeLabel({ file, first, last }) { return `${file}:${first}-${last}`; }

function sliceRange(text, range) {
    let start = 0;
    for (let line = 1; line < range.first; line++) {
        start = text.indexOf('\n', start) + 1;
        if (!start) throw new Error('The reported line range no longer exists.');
    }
    let end = start;
    for (let line = range.first; line <= range.last; line++) {
        if (end >= text.length) throw new Error('The reported line range no longer exists.');
        const newline = text.indexOf('\n', end);
        end = newline < 0 ? text.length : newline + 1;
        if (end - start > rangeByteLimit) throw new Error('The selected source excerpt exceeds 128 KiB.');
    }
    const excerpt = text.slice(start, end);
    if (Buffer.byteLength(excerpt) > rangeByteLimit) throw new Error('The selected source excerpt exceeds 128 KiB.');
    return excerpt;
}

async function readCommittedRange(gitPath, root, head, range, signal) {
    if (!objectId.test(head) || !sourceRange(range)) throw new Error('Invalid committed source range.');
    await checkLocalObjects(gitPath, root, signal);
    const tree = await git(gitPath, root, ['--literal-pathspecs', 'ls-tree', '-z', '--full-tree', head, '--', range.file], 'utf8', signal);
    const [entry, end, extra] = tree.split('\0');
    const match = /^(100644|100755) blob ([a-f0-9]+)\t([^\0]+)$/.exec(entry);
    if (end !== '' || extra !== undefined || !match || !objectId.test(match[2]) || match[3] !== range.file) {
        throw new Error(`${range.file} is not a regular file in the pinned HEAD.`);
    }
    return sliceRange(await readSnapshot(gitPath, root, { oid: match[2], mode: match[1] }, signal), range);
}

async function workingPath(root, file) {
    if (!relativeSourcePath(file)) throw new Error('Invalid working-tree source path.');
    const realRoot = await fs.realpath(root);
    const candidate = path.join(realRoot, ...file.split('/'));
    const realFile = await fs.realpath(candidate);
    if (!relativeWithin(realRoot, realFile) || path.relative(candidate, realFile)) {
        throw new Error(`${file} is a symbolic link or resolves outside the repository.`);
    }
    return realFile;
}

function sameFileState(a, b) {
    return a.ino === b.ino && a.dev === b.dev && a.size === b.size && a.mtimeNs === b.mtimeNs && a.ctimeNs === b.ctimeNs;
}

async function workingSource(root, file) {
    const resolved = await workingPath(root, file);
    const stat = await fs.lstat(resolved, { bigint: true });
    if (!stat.isFile()) throw new Error(`${file} is not a regular working-tree file.`);
    return { resolved, stat };
}

async function readWorkingRange(root, range, signal, expected) {
    if (!sourceRange(range)) throw new Error('Invalid working-tree source range.');
    const { resolved: file, stat: before } = await workingSource(root, range.file);
    if (expected && (expected.resolved !== file || !sameFileState(expected.stat, before))) {
        throw new Error(`${range.file} changed since the scan; rerun Similar Code.`);
    }
    signal?.throwIfAborted();
    const handle = await fs.open(file, constants.O_RDONLY | constants.O_NOFOLLOW | constants.O_NONBLOCK);
    try {
        const current = await handle.stat({ bigint: true });
        if (!current.isFile() || !sameFileState(before, current)
            || await workingPath(root, range.file) !== file) {
            throw new Error(`${range.file} changed while opening; rerun the scan.`);
        }
        if (current.size > workingFileLimit) throw new Error('Working-tree preview files are limited to 2 MiB.');
        const bytes = Buffer.alloc(Math.min(Number(current.size) + 1, workingFileLimit + 1));
        let length = 0;
        while (length < bytes.length) {
            signal?.throwIfAborted();
            const { bytesRead } = await handle.read(bytes, length, bytes.length - length, length);
            if (!bytesRead) break;
            length += bytesRead;
        }
        const after = await handle.stat({ bigint: true });
        if (length !== Number(current.size) || !sameFileState(current, after)) {
            throw new Error(`${range.file} changed while reading; rerun the scan.`);
        }
        return sliceRange(decodeText(bytes.subarray(0, length)), range);
    } finally { await handle.close(); }
}

async function forgeExecutable(configured, roots, search = process.env.PATH || '') {
    const protectedRoots = (await Promise.all(roots.map(root => fs.realpath(root).catch(() => undefined)))).filter(Boolean);
    const win = process.platform === 'win32';
    const absolute = file => path.isAbsolute(file) && (!win || /^(?:[a-z]:[\\/]|\\\\[^\\])/.test(file.toLowerCase()));
    async function trusted(file) {
        try {
            if (roots.some(root => relativeWithin(root, file) !== undefined)) return undefined;
            const real = await fs.realpath(file);
            if (protectedRoots.some(root => relativeWithin(root, real) !== undefined)) return undefined;
            if (!(await fs.stat(real)).isFile() || (win && path.extname(real).toLowerCase() !== '.exe')) return undefined;
            await fs.access(real, constants.X_OK);
            return real;
        } catch { return undefined; }
    }
    if (configured) {
        const executable = typeof configured === 'string' && absolute(configured) && await trusted(configured);
        if (executable) return executable;
        throw new Error('Set forgeReview.forgePath in User or Remote settings to an absolute, executable Forge path outside the workspace.');
    }
    for (let directory of search.split(path.delimiter)) {
        if (win) directory = directory.replace(/^"([^"]+)"$/, '$1');
        if (!absolute(directory)) continue;
        const executable = await trusted(path.join(directory, win ? 'forge.exe' : 'forge'));
        if (executable) return executable;
    }
    throw new Error('Forge was not found on the extension host PATH. Install Forge or set forgeReview.forgePath in User or Remote settings.');
}

async function runSimilar(executable, root, args, signal) {
    let stdout;
    try {
        ({ stdout } = await runFile(executable, ['similar', ...args], {
            cwd: root, encoding: 'utf8', maxBuffer: similarOutputLimit, timeout: 5 * 60 * 1000,
            windowsHide: true, shell: false, signal,
            env: { ...process.env, ...gitEnv, GIT_ALLOW_PROTOCOL: '' }
        }));
    } catch (error) {
        if (signal.aborted) throw error;
        if (error.code === 'ERR_CHILD_PROCESS_STDIO_MAXBUFFER') throw new Error('Forge output exceeds the 8 MiB Similar Code limit.');
        if (error.killed) throw new Error('Forge did not finish in five minutes.');
        if (error.code === 'ENOENT' || error.code === 'EACCES') throw new Error('Could not start Forge. Check the installation and forgeReview.forgePath.');
        const diagnostic = error.stderr?.trim().slice(-1800);
        throw new Error(`forge similar failed (${error.code ?? error.signal ?? 'unknown error'})${diagnostic ? `: ${diagnostic}` : '.'}`);
    }
    try { return JSON.parse(stdout); }
    catch { throw new Error('Forge did not return valid Similar Code JSON. Check that the installed CLI supports this mode.'); }
}

async function parseFindings(data, scan) {
    const { mode, pinned, currentFile } = scan;
    if (mode === 'base' && (!data || ['head', 'base', 'mergeBase'].some(key => data[key] !== pinned[key]))) {
        throw new Error('Forge results do not match the pinned comparison. Refresh the comparison and rerun the scan.');
    }
    let skipped = 0;
    function ranges(values, accept = () => true) {
        if (!Array.isArray(values)) throw new Error('Forge returned invalid clone occurrences. Check the installed CLI version.');
        const unique = new Map();
        for (const value of values) {
            const range = sourceRange(value);
            if (!range || !accept(range)) skipped++;
            else unique.set(rangeLabel(range), range);
        }
        return [...unique.values()];
    }
    const results = mode === 'find' ? data?.results : data?.groups;
    if (!Array.isArray(results)) throw new Error('Forge returned an unexpected Similar Code response. Check the installed CLI version.');
    let entries = [];
    const changedFiles = mode === 'base' ? new Set(pinned.files.filter(file => !file.binary
        && ['100644', '100755'].includes(file.new.mode)).map(file => file.path)) : undefined;
    for (const entry of results) {
        if (mode === 'find') {
            const range = sourceRange(entry);
            if (!range) { skipped++; continue; }
            if (typeof entry.name !== 'string' || typeof entry.lang !== 'string' || typeof entry.signature !== 'string'
                || !Number.isFinite(entry.score)) throw new Error('Forge returned an invalid helper result.');
            const { name, lang, signature, score } = entry;
            entries.push({ scan, range, name: name.slice(0, 256), lang: lang.slice(0, 32),
                signature: signature.slice(0, 2048), score });
        } else {
            if (!Number.isFinite(entry?.bits) || entry.bits < 0 || !Number.isSafeInteger(entry.tokens) || entry.tokens < 0) {
                throw new Error('Forge returned invalid clone evidence.');
            }
            const left = ranges(entry.occurrences);
            const right = mode === 'base' ? ranges(entry.here, range => changedFiles.has(range.file))
                : currentFile ? left.filter(range => range.file === currentFile) : left;
            if (!left.length || !right.length) continue;
            entries.push({ scan, left, right, bits: entry.bits, tokens: entry.tokens });
        }
    }
    if (mode !== 'base') {
        const files = new Set(entries.flatMap(entry => entry.range ? [entry.range.file] : entry.left.map(range => range.file)));
        const sources = scan.sources = new Map();
        let batch = [];
        for (const file of files) {
            scan.abort.signal.throwIfAborted();
            batch.push(workingSource(scan.root, file).then(source => sources.set(file, source), () => undefined));
            if (batch.length === 16) { await Promise.all(batch); batch = []; }
        }
        await Promise.all(batch);
        const available = range => {
            if (sources.has(range.file)) return true;
            skipped++;
            return false;
        };
        entries = entries.filter(entry => {
            if (entry.range) return available(entry.range);
            entry.left = entry.left.filter(available);
            entry.right = entry.right.filter(range => sources.has(range.file));
            return true;
        });
    }
    if (mode !== 'find') entries = entries.filter(({ left, right }) => left.length && right.length
        && (left.length > 1 || right.some(range => rangeLabel(range) !== rangeLabel(left[0]))));
    return { entries, skipped };
}

const statuses = {
    A: ['Added', 'diff-added', 'gitDecoration.addedResourceForeground'],
    M: ['Modified', 'diff-modified', 'gitDecoration.modifiedResourceForeground'],
    D: ['Deleted', 'diff-removed', 'gitDecoration.deletedResourceForeground'],
    R: ['Renamed', 'diff-renamed', 'gitDecoration.renamedResourceForeground'],
    C: ['Copied', 'files', 'gitDecoration.addedResourceForeground'],
    T: ['Type changed', 'diff-modified', 'gitDecoration.modifiedResourceForeground']
};

async function activate(context, vscode = require('vscode'), services = { compare, listRefs, readSnapshot }) {
    const similar = { forgeExecutable, runSimilar, readCommittedRange, readWorkingRange, ...services };
    const changed = new vscode.EventEmitter();
    const findingsChanged = new vscode.EventEmitter();
    let files = [];
    let comparison;
    let repository;
    let baseRef;
    let generation = 0;
    let selectionGeneration = 0;
    let api;
    let subscribed = false;
    let disposed = false;
    let activeScan;
    let activePreview;
    let findings = [];
    const snippetSession = randomUUID();
    let snippetId = 0;
    const snippets = new Map();
    const snapshots = new Set();
    const provider = {
        onDidChangeTreeData: changed.event,
        getChildren(element) { return element ? [] : files; },
        getParent() { return undefined; },
        getTreeItem(file) {
            const [status, icon, color] = statuses[file.status];
            const item = new vscode.TreeItem(path.posix.basename(file.path), vscode.TreeItemCollapsibleState.None);
            const directory = path.posix.dirname(file.path);
            item.id = file.path;
            item.description = `${status}${file.binary ? ' (binary)' : ''}${directory === '.' ? '' : ` - ${directory}`}`;
            item.tooltip = `${status}${file.binary ? ' (binary; text diff unavailable)' : ''}\n${file.status === 'R' ? `${file.oldPath} -> ${file.path}` : file.path}`
                + `\n${file.comparison.baseRef} (merge-base ${file.comparison.mergeBase.slice(0, 8)}) -> ${file.comparison.headName} (${file.comparison.head.slice(0, 8)})`
                + (file.old.mode !== file.new.mode ? `\nMode: ${file.old.mode} -> ${file.new.mode}` : '');
            item.iconPath = new vscode.ThemeIcon(icon, new vscode.ThemeColor(color));
            item.contextValue = 'forgeReviewFile';
            item.command = { command: 'forgeReview.openFile', title: 'Open Branch Diff', arguments: [file] };
            return item;
        }
    };
    const view = vscode.window.createTreeView('forgeReview.files', { treeDataProvider: provider });
    const findingsProvider = {
        onDidChangeTreeData: findingsChanged.event,
        getChildren(element) { return element ? [] : findings; },
        getTreeItem(entry) {
            const helper = entry.scan.mode === 'find';
            const item = new vscode.TreeItem(helper ? entry.name : rangeLabel(entry.right[0]), vscode.TreeItemCollapsibleState.None);
            item.description = helper ? `${entry.lang} · ${rangeLabel(entry.range)} · score ${entry.score}`
                : `${entry.bits} bits · ${entry.tokens} tokens`;
            item.tooltip = helper ? `${entry.signature}\n${rangeLabel(entry.range)}\nBM25 score ${entry.score} (rank, not confidence)`
                : `${entry.bits} bits · ${entry.tokens} matched tokens\n`
                    + `${entry.scan.mode === 'base' ? `${entry.left.length} existing · ${entry.right.length} changed`
                        : `${entry.left.length} working-tree occurrences`}\n`
                    + 'Open a pair to compare source. The evidence is not an extraction recommendation or estimated savings.';
            item.command = { command: 'forgeReview.openFinding', title: helper ? 'Open Helper Preview' : 'Open Clone Diff', arguments: [entry] };
            item.iconPath = new vscode.ThemeIcon(helper ? 'symbol-method' : 'diff');
            return item;
        }
    };
    const findingsView = vscode.window.createTreeView('forgeReview.similar', { treeDataProvider: findingsProvider });
    const findingsHint = 'Run a Similar Code command to scan explicitly. Comparison refresh does not run Forge.';
    findingsView.message = findingsHint;
    context.subscriptions.push(changed, view, findingsChanged, findingsView, { dispose() {
        disposed = true;
        generation++;
        selectionGeneration++;
        snapshots.clear();
        snippets.clear();
        activeScan?.abort.abort();
        activePreview?.abort();
    } });

    function clearFindings(message = findingsHint) {
        activeScan?.abort.abort();
        activePreview?.abort();
        activeScan = undefined;
        findings = [];
        findingsView.description = undefined;
        findingsView.badge = undefined;
        findingsView.message = message;
        findingsChanged.fire();
    }

    function isCurrent(scan) {
        return !disposed && activeScan === scan && generation === scan.generation
            && (!scan.pinned || comparison === scan.pinned) && !scan.abort.signal.aborted;
    }

    function clear(message) {
        comparison = undefined;
        files = [];
        view.badge = undefined;
        view.description = repository ? `${path.basename(repository.rootUri.fsPath)}${baseRef ? `: ${baseRef}...HEAD` : ''}` : undefined;
        view.message = message;
        changed.fire();
    }

    async function gitApi() {
        const extension = vscode.extensions.getExtension('vscode.git');
        if (!extension) throw new Error('Enable the built-in Git extension and install Git to review branches.');
        const exports = await extension.activate();
        if (!exports.enabled) throw new Error('Enable the built-in Git extension (git.enabled) to review branches.');
        const currentApi = exports.getAPI(1);
        api = currentApi;
        if (!subscribed) {
            subscribed = true;
            context.subscriptions.push(api.onDidOpenRepository(() => {
                if (!repository) clear('Select a repository and a base ref.');
            }), api.onDidCloseRepository(closed => {
                if (repository?.rootUri.fsPath === closed.rootUri.fsPath) {
                    generation++;
                    selectionGeneration++;
                    repository = undefined;
                    baseRef = undefined;
                    clearFindings();
                    clear('The selected repository was closed. Select a repository.');
                }
            }));
        }
        return api;
    }

    function baseKey(root) { return `base:${root}`; }

    async function selectRepository(selected) {
        const selection = ++selectionGeneration;
        const currentApi = await gitApi();
        const repositories = currentApi.repositories.filter(repo => repo.rootUri.scheme === 'file');
        if (!repositories.length) throw new Error('No local Git repository is open. Open a repository folder; virtual repositories are not supported.');
        if (!selected) {
            selected = repositories.length === 1 ? repositories[0] : (await vscode.window.showQuickPick(
                repositories.map(repo => ({ label: path.basename(repo.rootUri.fsPath), description: repo.rootUri.fsPath, repo })),
                { title: 'Branch Review: Select Repository', matchOnDescription: true }
            ))?.repo;
        }
        if (!selected) return false;
        if (selection !== selectionGeneration || disposed) return false;
        const available = (await gitApi()).repositories.find(repo => repo.rootUri.fsPath === selected.rootUri.fsPath);
        if (selection !== selectionGeneration || disposed) return false;
        if (!available) throw new Error('The selected repository is no longer open.');
        generation++;
        comparison = undefined;
        clearFindings();
        repository = available;
        baseRef = context.workspaceState.get(baseKey(repository.rootUri.fsPath));
        await context.workspaceState.update('repository', repository.rootUri.fsPath);
        if (selection !== selectionGeneration || disposed) return false;
        clear('Select a base ref.');
        if (baseRef) await refresh();
        return true;
    }

    async function selectBase(ref) {
        if (!repository && !await selectRepository()) return;
        const selection = ++selectionGeneration;
        const selectedRepository = repository;
        const currentApi = await gitApi();
        if (typeof ref !== 'string') {
            const refs = await services.listRefs(currentApi.git.path, selectedRepository.rootUri.fsPath);
            if (selection !== selectionGeneration || disposed) return;
            const choice = await vscode.window.showQuickPick([
                ...refs.map(entry => ({ label: entry.name, description: entry.kind, detail: entry.ref, ref: entry.ref })),
                { label: 'Enter ref or commit...', description: 'Local objects only; never fetches' }
            ], { title: 'Branch Review: Select Base Ref', matchOnDescription: true, matchOnDetail: true });
            if (!choice) return;
            ref = choice.ref || await vscode.window.showInputBox({ title: 'Branch Review: Base Ref',
                prompt: 'Branch, cached remote ref (origin/main), tag, or commit. No fetch or checkout.',
                value: baseRef || '', validateInput: value => { try { validateRef(value); } catch (error) { return error.message; } } });
            if (ref === undefined) return;
        }
        if (selection !== selectionGeneration || disposed || repository !== selectedRepository) return;
        baseRef = validateRef(ref);
        generation++;
        comparison = undefined;
        clearFindings();
        await context.workspaceState.update(baseKey(repository.rootUri.fsPath), baseRef);
        if (selection !== selectionGeneration || disposed) return;
        await refresh();
    }

    async function refresh() {
        const request = ++generation;
        comparison = undefined;
        clearFindings();
        try {
            const currentApi = await gitApi();
            if (disposed || request !== generation) return;
            if (!repository) {
                if (!await selectRepository()) clear('Select a repository.');
                return;
            }
            clear('Refreshing comparison...');
            if (!currentApi.repositories.some(repo => repo.rootUri.fsPath === repository.rootUri.fsPath)) {
                throw new Error('The selected repository is no longer open.');
            }
            if (!baseRef) { clear('Select a base ref.'); return; }
            const result = await services.compare(currentApi.git.path, repository.rootUri.fsPath, baseRef);
            if (disposed || request !== generation) return;
            comparison = result;
            const summary = { root: result.root, baseRef: result.baseRef, head: result.head, headName: result.headName, mergeBase: result.mergeBase };
            files = result.files.map(file => ({ ...file, comparison: summary }));
            view.description = `${path.basename(result.root)}: ${result.baseRef.replace(/^refs\/(heads|remotes|tags)\//, '')}...${result.headName}`;
            view.message = `${files.length} changed file${files.length === 1 ? '' : 's'} | merge-base ${result.mergeBase.slice(0, 8)} -> ${result.head.slice(0, 8)}`;
            view.badge = files.length ? { value: files.length, tooltip: 'Changed files in committed branch comparison' } : undefined;
            changed.fire();
        } catch (error) {
            if (!disposed && request === generation) clear(error.message);
        }
    }

    function snapshotUri(file, side) {
        return vscode.Uri.from({ scheme: 'forge-review', path: `/${side === 'old' ? file.oldPath : file.path}`,
            query: JSON.stringify({ root: file.comparison.root, ...file[side] }) });
    }

    context.subscriptions.push(vscode.workspace.registerTextDocumentContentProvider('forge-review', {
        async provideTextDocumentContent(uri) {
            const snapshot = JSON.parse(uri.query);
            if (!snapshots.has(uri.toString())) throw new Error('Unknown review snapshot. Reopen the file from Branch Review.');
            const currentApi = await gitApi();
            return services.readSnapshot(currentApi.git.path, snapshot.root, snapshot);
        }
    }));

    context.subscriptions.push(vscode.workspace.registerTextDocumentContentProvider('forge-review-similar', {
        provideTextDocumentContent(uri) {
            const text = snippets.get(uri.toString());
            if (text === undefined) throw new Error('Unknown source excerpt. Rerun Similar Code and open the result again.');
            return text;
        }
    }));

    function snippetUri(range, text) {
        const uri = vscode.Uri.from({ scheme: 'forge-review-similar', path: `/${range.file}`,
            query: `${snippetSession}:${++snippetId}` });
        if (snippets.size >= 40) snippets.delete(snippets.keys().next().value);
        snippets.set(uri.toString(), text);
        return uri;
    }

    async function openDiff(left, right, title, current = () => true) {
        if (!current()) return;
        await Promise.all([vscode.workspace.openTextDocument(left), vscode.workspace.openTextDocument(right)]);
        if (!current()) return;
        const config = vscode.workspace.getConfiguration('diffEditor', right);
        if (!config.get('renderSideBySide', true)) {
            const action = await vscode.window.showInformationMessage('VS Code is configured for inline diffs. Enable side-by-side diffs in user settings?', 'Enable Side by Side');
            if (action && current()) await config.update('renderSideBySide', true, vscode.ConfigurationTarget.Global);
        }
        if (current()) await vscode.commands.executeCommand('vscode.diff', left, right, title,
            { preview: true, viewColumn: vscode.ViewColumn.Active });
    }

    async function openFile(file) {
        if (!file?.comparison) return;
        if (file.binary) {
            await vscode.window.showInformationMessage(`Binary file: ${file.path}. Text diff is unavailable. ${file.status === 'R' ? `${file.oldPath} -> ${file.path}. ` : ''}Committed snapshots are unchanged.`);
            return;
        }
        const left = snapshotUri(file, 'old');
        const right = snapshotUri(file, 'new');
        snapshots.add(left.toString());
        snapshots.add(right.toString());
        await openDiff(left, right,
            `${file.path} (${file.comparison.baseRef} merge-base -> ${file.comparison.headName} ${file.comparison.head.slice(0, 8)})`);
    }

    async function withPicker(signal, prompt) {
        const source = new vscode.CancellationTokenSource();
        const abort = () => source.cancel();
        signal.addEventListener('abort', abort, { once: true });
        if (signal.aborted) abort();
        try { return await prompt(source.token); }
        finally {
            signal.removeEventListener('abort', abort);
            source.dispose();
        }
    }

    function validateQuery(input) {
        const query = input.trim();
        if (!query || query === '--help' || query === '-h' || query.length > 1000 || /[\0\r\n]/.test(query)) {
            return 'Enter a helper search query of 1–1,000 characters, not a CLI help option.';
        }
    }

    async function scanSimilar(mode, query) {
        if (disposed) return;
        if (mode === 'base' && !comparison) throw new Error('Select and load a base comparison before scanning for branch clones.');
        const editorUri = mode === 'current' ? vscode.window.activeTextEditor?.document.uri : undefined;
        if (mode === 'current' && editorUri?.scheme !== 'file') throw new Error('Open a working-tree file in the selected repository first.');
        if (!repository && !await selectRepository()) return;
        if (disposed) return;
        const root = repository.rootUri.fsPath;
        const pinned = mode === 'base' ? comparison : undefined;
        const currentFile = mode === 'current' ? relativeWithin(root, editorUri.fsPath)?.split(path.sep).join('/') : undefined;
        if (mode === 'current' && !relativeSourcePath(currentFile)) throw new Error('The active file must be inside the selected repository.');

        clearFindings();
        const scan = { mode, root, pinned, currentFile, generation, abort: new AbortController() };
        activeScan = scan;
        const signal = scan.abort.signal;
        try {
            if (mode === 'find') {
                if (typeof query !== 'string') query = await withPicker(signal, token => vscode.window.showInputBox({
                    title: 'Find Existing Helpers', prompt: 'Describe the helper, symbol, or behavior to search for in saved source.',
                    validateInput: validateQuery
                }, token));
                if (query === undefined || !isCurrent(scan)) {
                    if (isCurrent(scan)) clearFindings();
                    return;
                }
                const error = validateQuery(query);
                if (error) throw new Error(error);
                query = query.trim();
            }
            if (currentFile) await workingPath(root, currentFile);
            if (!isCurrent(scan)) return;
            const args = mode === 'base' ? ['--base', pinned.base] : mode === 'find' ? ['--find', query] : ['--all'];
            const label = mode === 'base' ? `Branch clones at ${pinned.head.slice(0, 8)}`
                : currentFile ? `Working tree: ${currentFile}` : mode === 'find' ? 'Working tree: helper search' : 'Working tree: repository clones';
            findingsView.description = label;
            findingsView.message = 'Scanning saved source with Forge…';
            const parsed = await vscode.window.withProgress({
                location: vscode.ProgressLocation.Notification, title: `Forge Similar Code: ${label}`, cancellable: true
            }, async (progress, token) => {
                const cancel = () => { if (isCurrent(scan)) clearFindings('Similar Code scan canceled.'); };
                const listener = token.onCancellationRequested(cancel);
                try {
                    if (token.isCancellationRequested) cancel();
                    if (!isCurrent(scan)) return;
                    const config = vscode.workspace.getConfiguration('forgeReview');
                    // Inspect only the user/remote value, even in a trusted workspace.
                    const configured = config.inspect('forgePath')?.globalValue;
                    const roots = [root, ...(vscode.workspace.workspaceFolders ?? [])
                        .filter(folder => folder.uri.scheme === 'file').map(folder => folder.uri.fsPath)];
                    const executable = await similar.forgeExecutable(configured, roots);
                    if (!isCurrent(scan)) return;
                    const data = await similar.runSimilar(executable, root, args, signal);
                    if (isCurrent(scan)) return await parseFindings(data, scan);
                } finally { listener.dispose(); }
            });
            if (!isCurrent(scan)) return;
            const { entries, skipped } = parsed;
            findings = entries;
            findingsView.badge = findings.length ? { value: findings.length, tooltip: 'Similar Code findings' } : undefined;
            findingsView.message = `${findings.length} ${mode === 'find' ? 'helper result(s)' : 'clone group(s)'}`
                + (skipped ? ` · ${skipped} invalid or unsupported source range(s) skipped` : '');
            findingsChanged.fire();
            await vscode.commands.executeCommand('forgeReview.similar.focus');
        } catch (error) {
            if (!isCurrent(scan)) return;
            clearFindings(error.message);
            throw error;
        }
    }

    async function openFinding(entry) {
        if (!findings.includes(entry) || !isCurrent(entry.scan)) return;
        activePreview?.abort();
        const preview = new AbortController();
        activePreview = preview;
        const { scan } = entry;
        const { signal } = preview;
        const current = () => isCurrent(scan) && !signal.aborted;
        async function choose(ranges, title) {
            if (!current() || !ranges.length) return undefined;
            if (ranges.length === 1) return ranges[0];
            const pick = await withPicker(signal, token => vscode.window.showQuickPick(
                ranges.map(range => ({ label: rangeLabel(range), range })), { title }, token));
            return pick?.range;
        }
        try {
            if (scan.mode === 'find') {
                const text = await similar.readWorkingRange(scan.root, entry.range, signal, scan.sources.get(entry.range.file));
                if (!current()) return;
                const doc = await vscode.workspace.openTextDocument(snippetUri(entry.range, text));
                if (current()) await vscode.window.showTextDocument(doc, { preview: true });
                return;
            }
            const right = await choose(entry.right.filter(range => entry.left.length > 1 || rangeLabel(entry.left[0]) !== rangeLabel(range)),
                scan.mode === 'base' ? 'Select Changed Code (Right)' : 'Select Working-Tree Occurrence (Right)');
            if (!right || !current()) return;
            const left = await choose(entry.left.filter(range => rangeLabel(range) !== rangeLabel(right)),
                scan.mode === 'base' ? 'Select Existing Code (Left)' : 'Select Working-Tree Occurrence (Left)');
            if (!left || !current()) return;
            const gitPath = scan.pinned ? (await gitApi()).git.path : undefined;
            if (!current()) return;
            const read = range => scan.pinned ? similar.readCommittedRange(gitPath, scan.root, scan.pinned.head, range, signal)
                : similar.readWorkingRange(scan.root, range, signal, scan.sources.get(range.file));
            const [existingText, changedText] = await Promise.all([read(left), read(right)]);
            if (!current()) return;
            const source = scan.pinned ? `HEAD ${scan.pinned.head.slice(0, 8)}` : 'working tree';
            await openDiff(snippetUri(left, existingText), snippetUri(right, changedText),
                `${rangeLabel(left)} ↔ ${rangeLabel(right)} (${source}; ${entry.bits} bits, ${entry.tokens} tokens)`, current);
        } catch (error) {
            if (current()) throw error;
        } finally {
            if (activePreview === preview) activePreview = undefined;
        }
    }

    async function navigate(offset) {
        if (!comparison || !files.length) return;
        const index = files.indexOf(view.selection?.[0]);
        const file = files[index < 0 ? 0 : Math.max(0, Math.min(files.length - 1, index + offset))];
        await view.reveal(file, { select: true, focus: true });
        await openFile(file);
    }

    const commands = {
        selectBase, selectRepository, refresh, openFile,
        similarBase: () => scanSimilar('base'), similarAll: () => scanSimilar('all'),
        similarCurrentFile: () => scanSimilar('current'), similarFind: query => scanSimilar('find', query), openFinding,
        async show() {
            await vscode.commands.executeCommand('forgeReview.files.focus');
            if (!baseRef) await selectBase(); else await refresh();
        },
        nextFile: () => navigate(1), previousFile: () => navigate(-1)
    };
    for (const [name, handler] of Object.entries(commands)) {
        context.subscriptions.push(vscode.commands.registerCommand(`forgeReview.${name}`, async (...args) => {
            try { return await handler(...args); }
            catch (error) { void vscode.window.showErrorMessage(`Branch Review: ${error.message}`); }
        }));
    }
    clear('Select a base ref to review committed branch changes.');
    try {
        const currentApi = await gitApi();
        const remembered = context.workspaceState.get('repository');
        const initial = currentApi.repositories.find(repo => repo.rootUri.fsPath === remembered)
            || (currentApi.repositories.length === 1 ? currentApi.repositories[0] : undefined);
        if (initial?.rootUri.scheme === 'file') await selectRepository(initial);
    } catch (error) { clear(error.message); }
    return { provider, findingsProvider, ...commands };
}

module.exports = { activate, compare, listRefs, readSnapshot, parseChanges, readCommittedRange, readWorkingRange, forgeExecutable, runSimilar };