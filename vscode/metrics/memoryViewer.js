'use strict';

const { randomBytes } = require('node:crypto');
const { LIMITS, normalizeReport, buildFlameTree } = require('./memoryProfile');

async function readMemoryProfile(vscode, uri, isCurrent = () => true) {
    if (!isCurrent()) return undefined;
    if (!vscode.Uri.isUri(uri)) throw new Error('Select a saved memory-profile JSON file');
    if (/\.etl$/i.test(uri.path)) throw new Error('ETL is not JSON; open the saved memory-profile JSON report');
    const stat = await vscode.workspace.fs.stat(uri);
    if (!isCurrent()) return undefined;
    if (!Number.isSafeInteger(stat.size) || stat.size <= 0 || stat.size > LIMITS.reportBytes) throw new Error(`Report size limit: ${LIMITS.reportBytes} bytes`);
    const bytes = await vscode.workspace.fs.readFile(uri);
    if (!isCurrent()) return undefined;
    if (bytes.byteLength > LIMITS.reportBytes) throw new Error(`Report size limit: ${LIMITS.reportBytes} bytes`);
    let raw;
    try { raw = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes)); }
    catch { throw new Error('Invalid memory-profile JSON (UTF-8 required)'); }
    return normalizeReport(raw);
}

function treeNodeCount(tree) {
    return 1 + tree.children.reduce((total, child) => total + treeNodeCount(child), 0);
}

function createMemoryProfileController(context, vscode) {
    let generation = 0;
    let disposed = false;
    let active;
    let pending;

    async function open(uri, options = {}) {
        if (disposed || options.isCurrent?.() === false) return undefined;
        const ticket = ++generation;
        pending?.panel.dispose();
        let cancelled = false;
        let panel;
        let settled = false;
        let registration;
        const isCurrent = () => !disposed && !cancelled && generation === ticket && (options.isCurrent?.() ?? true);
        try {
            registration = options.onCancellationRequested?.(() => {
                cancelled = true;
                if (!settled) panel?.dispose();
            });
            if (!isCurrent()) return undefined;
            if (uri === undefined) {
                const selected = await vscode.window.showOpenDialog({ title: 'Open Memory Profile', canSelectFiles: true,
                    canSelectFolders: false, canSelectMany: false, filters: { 'Memory profile JSON': ['json'] } });
                if (!isCurrent() || !selected?.length) return undefined;
                uri = selected[0];
            }
            const profile = await readMemoryProfile(vscode, uri, isCurrent);
            if (!isCurrent() || !profile) return undefined;
            const tree = buildFlameTree(profile);
            const expected = { total: tree.value, nodes: treeNodeCount(tree), samples: profile.samples.length, mode: profile.mode };
            const requestId = randomBytes(16).toString('hex');
            const payload = { type: 'profile', requestId, profile };
            if (Buffer.byteLength(JSON.stringify(payload), 'utf8') > LIMITS.reportBytes) throw new Error(`Normalized viewer payload exceeds ${LIMITS.reportBytes}-byte limit`);
            if (!isCurrent()) return undefined;
            active?.panel.dispose();
            const media = vscode.Uri.joinPath(context.extensionUri, 'media');
            panel = vscode.window.createWebviewPanel('forgeMetrics.memoryProfile', 'Forge Memory Profile', vscode.ViewColumn.Active,
                { enableScripts: true, localResourceRoots: [media] });
            const entry = { panel };
            active = entry;
            pending = entry;
            let sent = false;
            let finish;
            let fail;
            const rendered = new Promise((resolve, reject) => { finish = resolve; fail = reject; });
            const timer = setTimeout(() => {
                if (!isCurrent()) panel.dispose();
                else fail(new Error('Memory-profile webview did not acknowledge rendering within 20 seconds'));
            }, 20000);
            timer.unref?.();
            const receive = panel.webview.onDidReceiveMessage(message => {
                if (settled) return;
                if (!isCurrent()) { panel.dispose(); return; }
                if (!message || typeof message !== 'object' || Array.isArray(message)) return;
                if (Object.keys(message).length === 1 && message.type === 'ready' && !sent) {
                    sent = true;
                    Promise.resolve(panel.webview.postMessage(payload)).then(delivered => {
                        if (settled) return;
                        if (!isCurrent()) panel.dispose();
                        else if (delivered === false) fail(new Error('Memory-profile webview was unavailable'));
                    }).catch(fail);
                } else if (sent && Object.keys(message).length === 7 && message.type === 'rendered' && message.requestId === requestId &&
                    message.total === expected.total && message.nodes === expected.nodes && message.samples === expected.samples &&
                    message.mode === expected.mode && Number.isSafeInteger(message.rects) && message.rects >= 0 &&
                    message.rects <= expected.nodes && (expected.total === 0 || message.rects > 0)) {
                    settled = true;
                    clearTimeout(timer);
                    if (pending === entry) pending = undefined;
                    finish({ rendered: true, ...expected, rects: message.rects });
                }
            });
            const disposal = panel.onDidDispose(() => {
                settled = true;
                clearTimeout(timer);
                receive.dispose();
                disposal.dispose();
                if (active === entry) active = undefined;
                if (pending === entry) pending = undefined;
                finish(undefined);
            });
            if (!isCurrent()) panel.dispose();
            else panel.webview.html = memoryProfileHtml({ nonce: randomBytes(16).toString('hex'), cspSource: panel.webview.cspSource,
                scriptUri: panel.webview.asWebviewUri(vscode.Uri.joinPath(media, 'memoryProfile.js')).toString(),
                styleUri: panel.webview.asWebviewUri(vscode.Uri.joinPath(media, 'memoryProfile.css')).toString() });
            try {
                const result = await rendered;
                if (!isCurrent()) { panel.dispose(); return undefined; }
                return result;
            }
            catch (error) { panel.dispose(); throw error; }
        } catch (error) {
            if (isCurrent()) await vscode.window.showErrorMessage(`Cannot open memory profile: ${error.message}`);
            return undefined;
        } finally { registration?.dispose(); }
    }

    const controller = { open, dispose() { if (disposed) return; disposed = true; ++generation; active?.panel.dispose(); } };
    context.subscriptions.push(vscode.commands.registerCommand('forgeMetrics.openMemoryProfile', uri => open(uri)), controller);
    return controller;
}

function escapeAttribute(value) {
    return String(value).replace(/[&"'<>]/g, character => ({ '&': '&amp;', '"': '&quot;', "'": '&#39;', '<': '&lt;', '>': '&gt;' }[character]));
}

function memoryProfileHtml({ nonce, cspSource, scriptUri, styleUri }) {
    if (!/^[a-zA-Z0-9]{1,128}$/.test(nonce)) throw new Error('Invalid webview nonce');
    return `<!DOCTYPE html>
<html lang="en"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; script-src 'nonce-${nonce}'; style-src ${escapeAttribute(cspSource)} 'nonce-${nonce}'; img-src 'none'; connect-src 'none'; font-src 'none'; base-uri 'none'; form-action 'none';">
<link rel="stylesheet" nonce="${nonce}" href="${escapeAttribute(styleUri)}">
<title>Forge Memory Profile</title></head><body>
<main id="viewer" aria-busy="true">
<header><div><h1 id="target">Memory profile</h1><div id="scope" class="muted">Loading report...</div></div><span id="process" class="muted"></span></header>
<section id="quality" aria-label="Report quality"><div id="qualityState"></div><ul id="warnings"></ul></section>
<section aria-labelledby="timelineTitle"><div class="sectionHeading"><h2 id="timelineTitle">Process memory</h2><div class="legend"><span class="private">Private commit</span><span class="working">Working set</span><span id="windowLegend" class="trace" hidden>Observed trace span</span></div></div>
<div class="timeline"><canvas id="timeline" role="img" aria-label="Process private commit and working set timeline"></canvas><output id="sampleDetails" aria-live="polite"></output></div>
<div id="timelineStats" class="stats"></div><p id="timelineScope" class="scopeText"></p><p id="windowScope" class="scopeText" hidden></p></section>
<section id="attribution" aria-labelledby="attributionTitle" hidden>
<div class="sectionHeading"><h2 id="attributionTitle">Observed heap allocations</h2><output id="metricTotal"></output></div>
<div class="toolbar"><div class="metrics" role="group" aria-label="Allocation metric"><button data-metric="traffic" aria-pressed="true">Traffic</button><button data-metric="requests" aria-pressed="false">Requests</button><button id="liveMetric" data-metric="live" aria-pressed="false">Live at window end</button></div>
<div class="search"><label for="search">Search</label><input id="search" type="search" maxlength="256" autocomplete="off"><button id="clearSearch" class="iconButton" title="Clear search" aria-label="Clear search"><i data-lucide="x" aria-hidden="true"></i></button></div>
<button id="resetZoom" class="iconButton" title="Clear zoom" aria-label="Clear zoom"><i data-lucide="maximize-2" aria-hidden="true"></i></button></div>
<nav id="breadcrumbs" aria-label="Stack zoom path"></nav><div id="flame" role="group" aria-label="Allocation stack flame graph"></div><div id="emptyMetric" class="muted" hidden></div>
<p id="byteScope" class="scopeText"></p>
<div class="sectionHeading"><h2>Stack hotspots</h2><div class="pagination"><button id="previousPage" class="iconButton" title="Previous hotspots" aria-label="Previous hotspots"><i data-lucide="chevron-left" aria-hidden="true"></i></button><span id="rows"></span><button id="nextPage" class="iconButton" title="Next hotspots" aria-label="Next hotspots"><i data-lucide="chevron-right" aria-hidden="true"></i></button></div></div>
<div class="tableScroll"><table><thead><tr><th scope="col" data-sort="name" aria-sort="none"><button>Allocation leaf</button></th><th scope="col" data-sort="traffic" aria-sort="descending"><button>Traffic</button></th><th scope="col" data-sort="requests" aria-sort="none"><button>Requests</button></th><th scope="col" data-sort="live" aria-sort="none"><button id="liveSort">End live</button></th></tr></thead><tbody id="hotspots"></tbody></table></div>
</section><p id="noAttribution" class="scopeText" hidden></p>
</main><div id="tooltip" role="tooltip" hidden></div>
<script nonce="${nonce}" src="${escapeAttribute(scriptUri)}"></script></body></html>`;
}

module.exports = { readMemoryProfile, createMemoryProfileController, memoryProfileHtml, treeNodeCount };