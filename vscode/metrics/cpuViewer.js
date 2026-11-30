'use strict';

const { CPU_LIMITS, normalizeCpuReport, rankCpuFunctions, compareCpuProfiles } = require('./cpuProfile');

function createCpuProfileController(context, vscode) {
    let generation = 0;
    let disposed = false;
    let profile;
    let view;
    let changed;
    let comparison;
    let comparisonView;
    let comparisonChanged;
    async function readProfile(uri) {
        if (!vscode.Uri.isUri(uri)) throw new Error('Select a saved CPU-profile JSON file');
        const stat = await vscode.workspace.fs.stat(uri);
        if (!Number.isSafeInteger(stat.size) || stat.size <= 0 || stat.size > CPU_LIMITS.reportBytes) throw new Error('CPU report size limit exceeded');
        const bytes = await vscode.workspace.fs.readFile(uri);
        if (bytes.byteLength > CPU_LIMITS.reportBytes) throw new Error('CPU report size limit exceeded');
        return normalizeCpuReport(JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes)));
    }
    function comparisonRows(item) {
        if (!comparison) return [];
        if (!item) {
            const { baseline, candidate } = comparison;
            const buildWarning = baseline.target.toLowerCase() !== candidate.target.toLowerCase()
                ? 'Targets differ; check that these captures represent comparable builds and workloads.'
                : 'Matching executable builds, inputs and runtime conditions are not verified.';
            return [
                { label: 'Baseline', description: `${baseline.target}; ${baseline.stackHits} sampled-stack hits` },
                { label: 'Candidate', description: `${candidate.target}; ${candidate.stackHits} sampled-stack hits` },
                { label: 'Function matching uses fully qualified symbol names; address changes are ignored.' },
                { label: buildWarning },
                { label: `Self CPU share increases (${comparison.regressions.length})`, group: 'regressions' },
                { label: `Self CPU share decreases (${comparison.improvements.length})`, group: 'improvements' },
                { label: `Inclusive CPU changes (${comparison.inclusiveChanges.length}; overlapping)`, group: 'inclusiveChanges' }
            ];
        }
        const rows = comparison[item.group] || [];
        return rows.map(row => {
            const delta = item.group === 'inclusiveChanges' ? row.inclusiveChangePercentPoints : row.selfChangePercentPoints;
            const before = item.group === 'inclusiveChanges' ? row.baselineInclusivePercent : row.baselineSelfPercent;
            const after = item.group === 'inclusiveChanges' ? row.candidateInclusivePercent : row.candidateSelfPercent;
            const metric = item.group === 'inclusiveChanges' ? 'inclusive' : 'self';
            const sign = delta > 0 ? '+' : '';
            return {
                label: row.name,
                description: `${metric}: ${before.toFixed(2)}% -> ${after.toFixed(2)}% (${sign}${delta.toFixed(2)} pp)`,
                tooltip: `${row.name}\nBaseline ${metric}: ${row['baseline' + (metric === 'self' ? 'Self' : 'Inclusive')]} hits\nCandidate ${metric}: ${row['candidate' + (metric === 'self' ? 'Self' : 'Inclusive')]} hits`
            };
        });
    }
    const comparisonProvider = {
        getTreeItem(item) {
            const node = new vscode.TreeItem(item.label, item.group ? vscode.TreeItemCollapsibleState.Expanded : vscode.TreeItemCollapsibleState.None);
            node.description = item.description;
            node.tooltip = item.tooltip || item.label;
            return node;
        },
        getChildren: comparisonRows
    };
    const provider = {
        getTreeItem(item) {
            const state = item.kind === 'function' || item.kind === 'callEdges'
                ? vscode.TreeItemCollapsibleState.Collapsed
                : item.metric || item.kind === 'threads' || item.threadId !== undefined || item.kind === 'numa'
                    ? vscode.TreeItemCollapsibleState.Expanded
                    : vscode.TreeItemCollapsibleState.None;
            const node = new vscode.TreeItem(item.label, state);
            node.description = item.description;
            node.tooltip = item.tooltip || item.label;
            node.command = item.command;
            return node;
        },
        getChildren(item) {
            if (!profile) return [];
            if (item?.kind === 'function') {
                const fn = item.function;
                const children = [];
                const callers = fn.callers || [], callees = fn.callees || [];
                if (callers.length) children.push({ label: `Callers (${callers.length})`, kind: 'callEdges', edges: callers });
                if (callees.length) children.push({ label: `Callees (${callees.length})`, kind: 'callEdges', edges: callees });
                if (fn.sourcePath && fn.sourceLine) {
                    const uri = vscode.Uri.file(fn.sourcePath);
                    children.push({
                        label: `Source (function start): ${fn.sourcePath}:${fn.sourceLine}`,
                        tooltip: 'PDB line for the function entry; this is not the hottest sampled instruction.',
                        command: {
                            command: 'vscode.open',
                            title: 'Open Function Source Location',
                            arguments: [uri, { selection: new vscode.Range(
                                new vscode.Position(fn.sourceLine - 1, 0), new vscode.Position(fn.sourceLine - 1, 0)) }]
                        }
                    });
                }
                return children;
            }
            if (item?.kind === 'callEdges')
                return item.edges.map(edge => ({ label: edge.name, description: `${edge.multiInclusiveHits} multi-inclusive hits` }));
            if (item?.kind === 'numa')
                return profile.numaNodes.map(node => {
                    const memory = node.availableMemoryBytes === null ? 'available memory unknown'
                        : `${(node.availableMemoryBytes / (1024 ** 3)).toFixed(1)} GiB available`;
                    return { label: `NUMA node ${node.id}`,
                        description: `${node.processors.length} logical processors; ${memory}`,
                        kind: 'numaNode', processors: node.processors };
                });
            if (item?.kind === 'numaNode') {
                const groups = new Map();
                for (const processor of item.processors) {
                    if (!groups.has(processor.group)) groups.set(processor.group, []);
                    groups.get(processor.group).push(processor.number);
                }
                return [...groups].map(([group, numbers]) => ({
                    label: `Processor group ${group}: ${numbers.join(', ')}`
                }));
            }
            if (item?.metric) {
                const hits = item.threadId === undefined ? profile.stackHits :
                    profile.threads.find(thread => thread.threadId === item.threadId).stackHits;
                return rankCpuFunctions(profile, item.metric, item.threadId).map(row => ({
                    label: row.name,
                    description: `${(100 * row[item.metric + 'Hits'] / hits).toFixed(2)}% | ${row[item.metric + 'Hits']} hits`,
                    tooltip: `${row.name}\nRelative address: ${row.address}\nSelf: ${row.selfHits}; inclusive: ${row.inclusiveHits}` +
                        (row.sourcePath ? `\nFunction source: ${row.sourcePath}:${row.sourceLine}` : ''),
                    kind: 'function',
                    function: row
                }));
            }
            if (item?.kind === 'threads') {
                return profile.threads.map(thread => ({
                    label: `Thread ${thread.threadId}`,
                    description: `${thread.stackHits} sampled-stack hits`,
                    threadId: thread.threadId
                }));
            }
            if (item?.threadId !== undefined) {
                return [
                    { label: 'Self CPU hotspots', metric: 'self', threadId: item.threadId },
                    { label: 'Inclusive CPU hotspots (overlapping)', metric: 'inclusive', threadId: item.threadId }
                ];
            }
            if (item) return [];
            return [
                { label: profile.target, description: `PID ${profile.targetPid}; ${profile.stackHits} sampled-stack hits` },
                { label: `Recording stopped: ${profile.stopReason}; capture ${profile.captureComplete ? 'complete' : 'incomplete'}; analysis ${profile.analysisComplete ? 'complete' : 'incomplete'}` },
                { label: `Sampling period: ${profile.samplePeriodUs ?? 'unknown'} us; lost events: ${profile.eventsLost ?? 'unknown'}; lost buffers: ${profile.buffersLost ?? 'unknown'}` },
                ...profile.warnings.map(label => ({ label })),
                { label: `Self CPU hotspots (top ${CPU_LIMITS.displayedFunctions})`, metric: 'self' },
                { label: `Inclusive CPU hotspots (top ${CPU_LIMITS.displayedFunctions}; overlapping)`, metric: 'inclusive' },
                ...(profile.schemaVersion >= 2 ? [{ label: `Threads (${profile.threads.length}${profile.threadBreakdownComplete ? '' : '; incomplete'})`, kind: 'threads' }] : []),
                ...(profile.schemaVersion === 3 ? [
                    { label: `Call paths (${profile.callPathAnalysisComplete ? 'complete' : 'incomplete'})` },
                    { label: `NUMA topology (${profile.numaTopologyComplete ? `${profile.numaNodes.length} nodes` : 'unavailable'})`,
                        kind: 'numa' }
                ] : [])
            ];
        }
    };
    async function open(uri, options = {}) {
        const ticket = ++generation;
        const current = () => !disposed && generation === ticket && options.isCurrent?.() !== false;
        try {
            if (!current()) return undefined;
            if (uri === undefined) {
                const chosen = await vscode.window.showOpenDialog({ title: 'Open CPU Profile', canSelectFiles: true,
                    canSelectFolders: false, canSelectMany: false, filters: { 'CPU profile JSON': ['json'] } });
                if (!current() || !chosen?.length) return undefined;
                uri = chosen[0];
            }
            if (!vscode.Uri.isUri(uri)) throw new Error('Select a saved CPU-profile JSON file');
            const stat = await vscode.workspace.fs.stat(uri);
            if (!current()) return undefined;
            if (!Number.isSafeInteger(stat.size) || stat.size <= 0 || stat.size > CPU_LIMITS.reportBytes) throw new Error('CPU report size limit exceeded');
            const bytes = await vscode.workspace.fs.readFile(uri);
            if (!current()) return undefined;
            if (bytes.byteLength > CPU_LIMITS.reportBytes) throw new Error('CPU report size limit exceeded');
            const normalized = normalizeCpuReport(JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(bytes)));
            if (!current()) return undefined;
            if (!view) {
                changed = new vscode.EventEmitter();
                provider.onDidChangeTreeData = changed.event;
                view = vscode.window.createTreeView('forgeMetrics.cpuProfile', { treeDataProvider: provider, showCollapseAll: true });
            }
            profile = normalized;
            changed.fire(undefined);
            await vscode.commands.executeCommand('setContext', 'forgeMetrics.hasCpuProfile', true);
            if (!current()) return undefined;
            await vscode.commands.executeCommand('forgeMetrics.cpuProfile.focus');
            return { opened: true, stackHits: profile.stackHits, functions: profile.functions.length, warnings: profile.warnings.length };
        } catch (error) {
            if (current()) await vscode.window.showErrorMessage(`Cannot open CPU profile: ${error.message}`);
            return undefined;
        }
    }
    async function compare(uris) {
        const ticket = ++generation;
        const current = () => !disposed && generation === ticket;
        try {
            if (!uris) {
                uris = await vscode.window.showOpenDialog({ title: 'Compare CPU Profiles (select baseline, then candidate)',
                    canSelectFiles: true, canSelectFolders: false, canSelectMany: true,
                    filters: { 'CPU profile JSON': ['json'] } });
            }
            if (!current() || !uris?.length) return undefined;
            if (uris.length !== 2) throw new Error('Select exactly two CPU profiles: baseline first, candidate second');
            const baseline = await readProfile(uris[0]);
            if (!current()) return undefined;
            const candidate = await readProfile(uris[1]);
            if (!current()) return undefined;
            comparison = compareCpuProfiles(baseline, candidate);
            if (!comparisonView) {
                comparisonChanged = new vscode.EventEmitter();
                comparisonProvider.onDidChangeTreeData = comparisonChanged.event;
                comparisonView = vscode.window.createTreeView('forgeMetrics.cpuComparison',
                    { treeDataProvider: comparisonProvider, showCollapseAll: true });
            }
            comparisonChanged.fire(undefined);
            await vscode.commands.executeCommand('setContext', 'forgeMetrics.hasCpuComparison', true);
            if (!current()) return undefined;
            await vscode.commands.executeCommand('forgeMetrics.cpuComparison.focus');
            return { opened: true, regressions: comparison.regressions.length, improvements: comparison.improvements.length };
        } catch (error) {
            if (current()) await vscode.window.showErrorMessage(`Cannot compare CPU profiles: ${error.message}`);
            return undefined;
        }
    }
    const registration = vscode.commands.registerCommand('forgeMetrics.openCpuProfile', uri => open(uri));
    const compareRegistration = vscode.commands.registerCommand('forgeMetrics.compareCpuProfiles', uris => compare(uris));
    const controller = { open, provider, get view() { return view; }, dispose() {
        if (disposed) return;
        disposed = true; ++generation; registration.dispose(); compareRegistration.dispose();
        view?.dispose(); comparisonView?.dispose(); changed?.dispose(); comparisonChanged?.dispose();
    } };
    controller.compare = compare;
    controller.comparisonProvider = comparisonProvider;
    Object.defineProperty(controller, 'comparisonView', { get() { return comparisonView; } });
    context.subscriptions.push(controller);
    return controller;
}

module.exports = { createCpuProfileController };
