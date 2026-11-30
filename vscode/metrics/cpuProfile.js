'use strict';

const CPU_LIMITS = Object.freeze({
    reportBytes: 16 * 1024 * 1024, functions: 10000, totalFunctions: 100000,
    threads: 128, callPathEdges: 50000, numaNodes: 1024, logicalProcessors: 4096,
    text: 4096, displayedFunctions: 100
});

function normalizeCpuReport(raw) {
    function text(value, label) {
        if (typeof value !== 'string' || !value.length || value.length > CPU_LIMITS.text || value.includes('\0')) throw new Error(`Invalid CPU ${label}`);
        return value;
    }
    function count(value, label) {
        if (!Number.isSafeInteger(value) || value < 0) throw new Error(`Invalid CPU ${label}`);
        return value;
    }
    function flag(value, label) {
        if (typeof value !== 'boolean') throw new Error(`Invalid CPU ${label}`);
        return value;
    }
    if (!raw || ![1, 2, 3].includes(raw.schemaVersion) || raw.mode !== 'cpu') throw new Error('Expected CPU profile schemaVersion 1, 2 or 3');
    const schemaVersion = raw.schemaVersion;
    let totalCallPathEdges = 0;
    const profile = {
        schemaVersion,
        target: text(raw.targetPath, 'target path'), targetPid: count(raw.targetPid, 'PID'),
        targetComplete: flag(raw.targetComplete, 'targetComplete'),
        targetRunningAtTraceStop: flag(raw.targetRunningAtTraceStop, 'targetRunningAtTraceStop'),
        targetExitCode: raw.targetExitCode === null ? null : count(raw.targetExitCode, 'target exit code'),
        stopReason: text(raw.stopReason, 'stop reason'),
        captureComplete: flag(raw.captureComplete, 'captureComplete'),
        analysisComplete: flag(raw.analysisComplete, 'analysisComplete'),
        threadBreakdownComplete: schemaVersion >= 2 ? flag(raw.threadBreakdownComplete, 'threadBreakdownComplete') : false,
        callPathAnalysisComplete: schemaVersion === 3 ? flag(raw.callPathAnalysisComplete, 'callPathAnalysisComplete') : false,
        sourceLocationBasis: schemaVersion === 3 ? text(raw.sourceLocationBasis, 'source location basis') : null,
        sourceError: schemaVersion === 3 && raw.sourceError !== null ? text(raw.sourceError, 'source error') : null,
        numaTopologyComplete: schemaVersion === 3 ? flag(raw.numaTopologyComplete, 'numaTopologyComplete') : false,
        numaError: schemaVersion === 3 && raw.numaError !== null ? text(raw.numaError, 'NUMA topology error') : null,
        numaNodes: [],
        eventsLost: raw.eventsLost === null ? null : count(raw.eventsLost, 'lost events'),
        buffersLost: raw.buffersLost === null ? null : count(raw.buffersLost, 'lost buffers'),
        samplePeriodUs: raw.samplePeriodUs, stackHits: count(raw.stackHits, 'stack hits'),
        functions: [], threads: [], warnings: []
    };
    if (profile.samplePeriodUs !== null && (!Number.isFinite(profile.samplePeriodUs) || profile.samplePeriodUs <= 0)) throw new Error('Invalid CPU sample period');
    function normalizeFunctions(rows, hits) {
        if (!Array.isArray(rows) || rows.length > CPU_LIMITS.functions) throw new Error('CPU function count limit exceeded');
        const identities = new Set();
        let selfTotal = 0;
        const functions = [];
        for (const row of rows) {
            const item = { name: text(row.name, 'function name'), address: text(row.address, 'relative address'),
                selfHits: count(row.selfHits, 'self hits'), inclusiveHits: count(row.inclusiveHits, 'inclusive hits') };
            if (schemaVersion === 3) {
                for (const direction of ['callers', 'callees']) {
                    if (!Array.isArray(row[direction])) throw new Error(`Invalid CPU ${direction}`);
                    item[direction] = row[direction].map(edge => {
                        totalCallPathEdges++;
                        if (totalCallPathEdges > CPU_LIMITS.callPathEdges) throw new Error('CPU call-path edge count limit exceeded');
                        return { name: text(edge.name, 'call-path function name'),
                            multiInclusiveHits: count(edge.multiInclusiveHits, 'call-path multi-inclusive hits') };
                    });
                }
                item.sourcePath = row.sourcePath === null ? null : text(row.sourcePath, 'source path');
                item.sourceLine = row.sourceLine === null ? null : count(row.sourceLine, 'source line');
                if ((item.sourcePath === null) !== (item.sourceLine === null) ||
                    (item.sourceLine !== null && item.sourceLine === 0)) throw new Error('Inconsistent CPU source location');
            }
            if (item.selfHits > item.inclusiveHits || item.inclusiveHits > hits) throw new Error('Inconsistent CPU function weights');
            const identity = JSON.stringify([item.name, item.address]);
            if (identities.has(identity)) throw new Error('Duplicate CPU function identity');
            identities.add(identity);
            selfTotal += item.selfHits;
            if (!Number.isSafeInteger(selfTotal)) throw new Error('CPU self total overflow');
            functions.push(item);
        }
        if (selfTotal !== hits) throw new Error('CPU self weights do not match stack-hit total');
        return functions;
    }
    profile.functions = normalizeFunctions(raw.functions, profile.stackHits);
    let totalFunctions = profile.functions.length;
    if (schemaVersion >= 2) {
        if (!Array.isArray(raw.threads) || raw.threads.length > CPU_LIMITS.threads) throw new Error('CPU thread count limit exceeded');
        const threadIds = new Set();
        let threadHits = 0;
        const aggregate = new Map();
        for (const row of profile.functions) aggregate.set(JSON.stringify([row.name, row.address]), [row.selfHits, row.inclusiveHits]);
        for (const rawThread of raw.threads) {
            const threadId = count(rawThread.threadId, 'thread ID');
            const hits = count(rawThread.stackHits, 'thread stack hits');
            if (threadId === 0 || threadId > 0xffffffff || threadIds.has(threadId)) throw new Error('Invalid or duplicate CPU thread ID');
            threadIds.add(threadId);
            const functions = normalizeFunctions(rawThread.functions, hits);
            totalFunctions += functions.length;
            if (totalFunctions > CPU_LIMITS.totalFunctions) throw new Error('CPU total function count limit exceeded');
            threadHits += hits;
            if (!Number.isSafeInteger(threadHits)) throw new Error('CPU thread stack-hit total overflow');
            for (const item of functions) {
                const identity = JSON.stringify([item.name, item.address]);
                const weights = aggregate.get(identity);
                if (!weights || item.selfHits > weights[0] || item.inclusiveHits > weights[1]) throw new Error('Inconsistent CPU thread function weights');
                weights[0] -= item.selfHits;
                weights[1] -= item.inclusiveHits;
            }
            profile.threads.push({ threadId, stackHits: hits, functions });
        }
        if (profile.threadBreakdownComplete) {
            if (threadHits !== profile.stackHits || profile.threads.length === 0) throw new Error('CPU thread totals do not match process total');
            if ([...aggregate.values()].some(([self, inclusive]) => self !== 0 || inclusive !== 0))
                throw new Error('CPU thread function weights do not match process total');
        } else if (profile.analysisComplete) {
            throw new Error('Complete CPU analysis requires complete thread breakdown');
        }
    }
    if (schemaVersion === 3 && profile.sourceLocationBasis !== 'function-start')
        throw new Error('Unsupported CPU source location basis');
    if (schemaVersion === 3) {
        if (!Array.isArray(raw.numaNodes) || raw.numaNodes.length > CPU_LIMITS.numaNodes)
            throw new Error('CPU NUMA node count limit exceeded');
        const nodeIds = new Set(), processors = new Set();
        let processorCount = 0;
        profile.numaNodes = raw.numaNodes.map(rawNode => {
            const id = count(rawNode.id, 'NUMA node ID');
            if (nodeIds.has(id)) throw new Error('Duplicate CPU NUMA node ID');
            nodeIds.add(id);
            if (!Array.isArray(rawNode.processors) || rawNode.processors.length === 0)
                throw new Error('Invalid NUMA node processor list');
            const nodeProcessors = rawNode.processors.map(rawProcessor => {
                processorCount++;
                if (processorCount > CPU_LIMITS.logicalProcessors) throw new Error('CPU logical processor count limit exceeded');
                const group = count(rawProcessor.group, 'processor group');
                const number = count(rawProcessor.number, 'processor number');
                if (group > 0xffff || number > 63) throw new Error('Invalid NUMA logical processor');
                const identity = `${group}:${number}`;
                if (processors.has(identity)) throw new Error('Duplicate NUMA logical processor');
                processors.add(identity);
                return { group, number };
            });
            return { id, processors: nodeProcessors,
                availableMemoryBytes: rawNode.availableMemoryBytes === null ? null : count(rawNode.availableMemoryBytes, 'NUMA available memory') };
        });
        if (profile.numaTopologyComplete
            ? profile.numaNodes.length === 0 || profile.numaError !== null
            : profile.numaNodes.length !== 0 || profile.numaError === null)
            throw new Error('Inconsistent CPU NUMA topology completeness');
    }
    if (profile.targetPid === 0 && (profile.stackHits > 0 || profile.targetRunningAtTraceStop || profile.targetComplete)) throw new Error('CPU target PID is missing');
    if (profile.targetComplete && (profile.targetRunningAtTraceStop || profile.targetExitCode === null)) throw new Error('Inconsistent CPU target completion');
    if (profile.targetRunningAtTraceStop && profile.targetExitCode !== null) throw new Error('Running target cannot have an exit code at trace stop');
    if (profile.captureComplete && (profile.eventsLost !== 0 || profile.buffersLost !== 0)) throw new Error('Complete CPU capture requires verified zero loss');
    if (profile.analysisComplete && (!profile.captureComplete || profile.stackHits === 0 || profile.samplePeriodUs === null ||
        (schemaVersion >= 2 && !profile.threadBreakdownComplete) ||
        (schemaVersion === 3 && !profile.callPathAnalysisComplete))) throw new Error('Incomplete CPU analysis cannot claim completeness');
    if (!profile.captureComplete || !profile.analysisComplete) profile.warnings.push('CPU capture or analysis is incomplete; inspect the saved diagnostics.');
    if (profile.targetRunningAtTraceStop) profile.warnings.push('Target was still running when recording stopped. This does not certify successful execution.');
    else if (!profile.targetComplete) profile.warnings.push('Target completion was not verified.');
    else if (profile.targetExitCode !== 0) profile.warnings.push(`Target exited with code ${profile.targetExitCode}.`);
    if (raw.error !== null) profile.warnings.push(text(raw.error, 'error'));
    profile.warnings.push('Inclusive counts overlap. Stack-hit shares are statistical CPU evidence, not elapsed function times.');
    if (schemaVersion === 3) profile.warnings.push('Caller/callee multi-inclusive counts can overlap and include repeated occurrences.');
    profile.warnings.push('Only the adjacent target PDB is used. System symbols, inline chains, complete stack coverage and source fidelity are not established.');
    if (!profile.threadBreakdownComplete) profile.warnings.push('This report has no complete per-thread breakdown.');
    if (schemaVersion === 3 && !profile.callPathAnalysisComplete) profile.warnings.push('Call-path analysis is incomplete.');
    if (profile.sourceError) profile.warnings.push(`Source locations unavailable: ${profile.sourceError}`);
    else if (schemaVersion === 3) profile.warnings.push('Source references, when present, are function-start mappings, not sampled hot instruction lines.');
    if (schemaVersion === 3) {
        if (profile.numaError) profile.warnings.push(`NUMA topology unavailable: ${profile.numaError}`);
        profile.warnings.push('NUMA topology is system-level context; this profile does not measure thread CPU residency or local/remote memory traffic.');
    }
    return profile;
}

function rankCpuFunctions(profile, metric, threadId) {
    if (metric !== 'self' && metric !== 'inclusive') throw new Error('CPU metric must be self or inclusive');
    let functions = profile.functions, hits = profile.stackHits;
    if (threadId !== undefined) {
        const thread = profile.threads.find(item => item.threadId === threadId);
        if (!thread) throw new Error('CPU thread is not present in this report');
        functions = thread.functions;
        hits = thread.stackHits;
    }
    const key = metric + 'Hits';
    if (hits === 0) return [];
    return functions.filter(row => row[key] > 0)
        .sort((left, right) => right[key] - left[key] || left.name.localeCompare(right.name) || left.address.localeCompare(right.address))
        .slice(0, CPU_LIMITS.displayedFunctions);
}

function compareCpuProfiles(baseline, candidate) {
    for (const [label, profile] of [['baseline', baseline], ['candidate', candidate]]) {
        if (!profile.captureComplete || !profile.analysisComplete || profile.stackHits === 0)
            throw new Error(`The ${label} CPU profile must have complete capture and analysis with sampled stacks`);
    }
    const weights = new Map();
    function accumulate(value, field, hits) {
        const total = value[field] + hits;
        if (!Number.isSafeInteger(total)) throw new Error('CPU profile weights are too large to compare safely');
        value[field] = total;
    }
    for (const row of baseline.functions) {
        const value = weights.get(row.name) || { name: row.name, baselineSelf: 0, candidateSelf: 0,
            baselineInclusive: 0, candidateInclusive: 0 };
        accumulate(value, 'baselineSelf', row.selfHits);
        accumulate(value, 'baselineInclusive', row.inclusiveHits);
        weights.set(row.name, value);
    }
    for (const row of candidate.functions) {
        const value = weights.get(row.name) || { name: row.name, baselineSelf: 0, candidateSelf: 0,
            baselineInclusive: 0, candidateInclusive: 0 };
        accumulate(value, 'candidateSelf', row.selfHits);
        accumulate(value, 'candidateInclusive', row.inclusiveHits);
        weights.set(row.name, value);
    }
    const rows = [...weights.values()].map(row => {
        const baselineSelfPercent = 100 * row.baselineSelf / baseline.stackHits;
        const candidateSelfPercent = 100 * row.candidateSelf / candidate.stackHits;
        const baselineInclusivePercent = 100 * row.baselineInclusive / baseline.stackHits;
        const candidateInclusivePercent = 100 * row.candidateInclusive / candidate.stackHits;
        return {
            ...row,
            baselineSelfPercent,
            candidateSelfPercent,
            selfChangePercentPoints: candidateSelfPercent - baselineSelfPercent,
            baselineInclusivePercent,
            candidateInclusivePercent,
            inclusiveChangePercentPoints: candidateInclusivePercent - baselineInclusivePercent
        };
    });
    const byChange = key => rows.filter(row => row[key] !== 0)
        .sort((left, right) => Math.abs(right[key]) - Math.abs(left[key]) || left.name.localeCompare(right.name))
        .slice(0, CPU_LIMITS.displayedFunctions);
    return {
        baseline,
        candidate,
        rows,
        regressions: rows.filter(row => row.selfChangePercentPoints > 0)
            .sort((left, right) => right.selfChangePercentPoints - left.selfChangePercentPoints || left.name.localeCompare(right.name))
            .slice(0, CPU_LIMITS.displayedFunctions),
        improvements: rows.filter(row => row.selfChangePercentPoints < 0)
            .sort((left, right) => left.selfChangePercentPoints - right.selfChangePercentPoints || left.name.localeCompare(right.name))
            .slice(0, CPU_LIMITS.displayedFunctions),
        inclusiveChanges: byChange('inclusiveChangePercentPoints')
    };
}

module.exports = { CPU_LIMITS, normalizeCpuReport, rankCpuFunctions, compareCpuProfiles };
