'use strict';

const LIMITS = Object.freeze({ reportBytes: 16 * 1024 * 1024, groups: 10000, frames: 128, nodes: 60000, samples: 100000, string: 4096 });
const METRICS = Object.freeze({ traffic: 'trafficBytes', requests: 'allocationCount', live: 'liveBytes' });

function object(value, label) {
    if (!value || typeof value !== 'object' || Array.isArray(value)) throw new Error(`Invalid ${label}: expected an object`);
    return value;
}

function number(value, label, optional = false) {
    if (optional && (value === undefined || value === null)) return undefined;
    if (!Number.isSafeInteger(value) || value < 0) throw new Error(`Invalid ${label}: expected a nonnegative safe integer`);
    return value;
}

function text(value, label) {
    if (value === undefined || value === null) return '';
    if (typeof value !== 'string' || value.length > LIMITS.string) throw new Error(`Invalid or oversized ${label}`);
    return value;
}

function array(value, label, limit) {
    if (value === undefined) return [];
    if (!Array.isArray(value) || value.length > limit) throw new Error(`Invalid or oversized ${label} (limit ${limit})`);
    return value;
}

function add(total, value) {
    const result = total + value;
    if (!Number.isSafeInteger(result)) throw new Error('Aggregate exceeds safe numeric range');
    return result;
}

function flag(value, label) {
    if (value !== undefined && typeof value !== 'boolean') throw new Error(`Invalid ${label}: expected a boolean`);
    return value;
}

function normalizeReport(raw) {
    object(raw, 'memory profile');
    if (raw.schemaVersion !== undefined && raw.schemaVersion !== 1) throw new Error('Unsupported memory profile schemaVersion');
    if (!['monitor', 'window', 'launch'].includes(raw.mode)) throw new Error('Unsupported memory profile mode');
    const warnings = [];
    const quality = {};
    const checkQuality = (value, label, field) => {
        quality[label] = flag(value, field);
        if (value !== true) warnings.push(`${label}: ${value === false ? 'incomplete' : 'not reported'}`);
    };
    if (raw.mode !== 'launch' || raw.monitor !== undefined) checkQuality(raw.monitoringComplete, 'Monitoring', 'monitoringComplete');
    if (raw.mode !== 'monitor') {
        checkQuality(raw.captureComplete, 'Capture', 'captureComplete');
        checkQuality(raw.accountingComplete, 'Accounting', 'accountingComplete');
        if (flag(raw.aggregatesPartial, 'aggregatesPartial') === true) warnings.push('Aggregates are partial');
        for (const field of ['eventsLost', 'logBuffersLost']) {
            const count = number(raw[field], field, true);
            if (count === undefined) warnings.push(`${field}: not reported`);
            else if (count) warnings.push(`${field}: ${count}`);
        }
        if (raw.gaps !== undefined) {
            const gaps = object(raw.gaps, 'gaps');
            if (Object.keys(gaps).length > 64) throw new Error('Too many accounting gap fields');
            for (const [field, value] of Object.entries(gaps)) {
                text(field, 'gap name');
                if (field === 'unsupportedOpcodes') {
                    for (const opcode of array(value, field, 256)) {
                        object(opcode, 'opcode');
                        const code = number(opcode.opcode, 'opcode');
                        const count = number(opcode.count, 'opcode count');
                        if (count) warnings.push(`Unsupported opcode ${code}: ${count}`);
                    }
                } else if (number(value, field)) warnings.push(`${field}: ${value}`);
            }
        } else warnings.push('Accounting gaps: not reported');
        if (raw.localSymbols !== undefined) {
            const symbols = object(raw.localSymbols, 'localSymbols');
            if (flag(symbols.matchingPdb, 'matchingPdb') !== true) warnings.push('Local symbols: matching PDB not verified');
            for (const field of ['unresolvedExeFrames', 'unmappedFrames']) {
                const count = number(symbols[field], field, true);
                if (count) warnings.push(`${field}: ${count}`);
            }
        } else warnings.push('Local symbols: not reported');
    }
    const error = text(raw.error, 'error');
    if (error) warnings.push(error);
    const liveField = raw.mode === 'window' ? 'windowEndObservedLiveBytes' : 'endObservedLiveBytes';
    let frameCount = 0;
    let unnamedFrames = 0;
    const entries = array(raw.allocationStackGroups, 'allocationStackGroups', LIMITS.groups);
    const groups = (raw.mode === 'monitor' ? [] : entries).map((entry, index) => {
        object(entry, `group ${index}`);
        const frames = array(entry.frames, 'frames', LIMITS.frames).map(frame => {
            object(frame, 'frame');
            if (++frameCount > LIMITS.nodes) throw new Error(`Frame/node limit exceeded (${LIMITS.nodes})`);
            const module = text(frame.module, 'module');
            const offset = text(frame.moduleOffset ?? frame.exeRelativePc ?? frame.pc, 'frame offset');
            const symbol = text(frame.symbol, 'symbol');
            if (!symbol) ++unnamedFrames;
            const source = frame.source === undefined ? undefined : object(frame.source, 'source');
            const file = text(source?.file ?? frame.sourceFile, 'source file');
            const line = number(source?.line ?? frame.sourceLine, 'source line', true);
            return { name: symbol || `${module || 'Unmapped frame'}${offset ? ' + ' + offset : ''}`, module, offset,
                pc: text(frame.pc, 'pc'), file, line, key: JSON.stringify([module, offset, symbol]) };
        }).reverse();
        if (!frames.length) frames.push({ name: 'Unattributed stack', key: 'unattributed', module: '', offset: '', pc: '', file: '' });
        return { frames, trafficBytes: number(entry.trafficBytes, 'trafficBytes'),
            allocationCount: number(entry.allocationCount, 'allocationCount'),
            liveBytes: number(entry[liveField], liveField, true) };
    });
    const totals = { traffic: 0, requests: 0, live: 0 };
    for (const group of groups) for (const [metric, field] of Object.entries(METRICS)) {
        totals[metric] = add(totals[metric], group[field] ?? 0);
    }
    const liveAvailable = groups.length > 0 && groups.every(group => group.liveBytes !== undefined);
    if (unnamedFrames) warnings.push(`Unnamed frames: ${unnamedFrames}; module + offset fallback`);
    if (raw.mode !== 'monitor') {
        if (!groups.length) warnings.push('No observed allocation stacks');
        if (!liveAvailable) warnings.push('End-live attribution: unavailable');
        const traffic = number(raw.cumulativeAllocatedBytes, 'cumulativeAllocatedBytes', true);
        const live = number(raw[liveField], liveField, true);
        number(raw.peakObservedLiveBytes, 'peakObservedLiveBytes', true);
        if (traffic !== undefined && traffic !== totals.traffic) warnings.push(`Traffic group total ${totals.traffic} differs from report total ${traffic}`);
        if (liveAvailable && live !== undefined && live !== totals.live) warnings.push(`End-live group total ${totals.live} differs from report total ${live}`);
        if (raw.counts !== undefined) {
            const counts = object(raw.counts, 'counts');
            const allocations = number(counts.alloc, 'counts.alloc', true);
            const reallocations = number(counts.realloc, 'counts.realloc', true);
            if (allocations !== undefined && reallocations !== undefined && add(allocations, reallocations) !== totals.requests) {
                warnings.push('Request group total differs from report alloc + realloc count');
            }
        }
    }
    const monitor = raw.monitor === undefined ? {} : object(raw.monitor, 'monitor');
    if (monitor.monitoringComplete !== undefined && flag(monitor.monitoringComplete, 'monitor.monitoringComplete') === false) warnings.push('Process monitoring: incomplete');
    const timeline = array(monitor.timeline, 'timeline', LIMITS.samples);
    const frequency = number(monitor.qpcFrequency, 'qpcFrequency', true);
    const origin = number(monitor.originQpc, 'originQpc', true);
    if ((frequency !== undefined && !frequency) || (timeline.length && (!frequency || origin === undefined))) throw new Error('Invalid qpcFrequency/originQpc for timeline');
    const elapsed = qpc => frequency && origin !== undefined && qpc !== undefined ? (qpc - origin) * 1000 / frequency : undefined;
    let previous = -1;
    const samples = timeline.map(sample => {
        object(sample, 'sample');
        const start = number(sample.queryStartQpc, 'queryStartQpc');
        const end = number(sample.queryEndQpc, 'queryEndQpc');
        if (end < start || start < origin || start < previous) throw new Error('Invalid or unordered query span');
        previous = start;
        return { timeMs: elapsed(start), queryMs: (end - start) * 1000 / frequency,
            phase: text(sample.phase, 'phase'), privateCommitBytes: number(sample.privateCommitBytes, 'privateCommitBytes'),
            workingSetBytes: number(sample.workingSetBytes, 'workingSetBytes') };
    });
    const reportedCount = number(monitor.sampleCount, 'sampleCount', true);
    if (reportedCount !== undefined && reportedCount !== samples.length) warnings.push(`Monitor sample count ${reportedCount} differs from retained samples ${samples.length}`);
    if (samples.length < 2) warnings.push(`Monitor sample count: ${samples.length}; ${samples.length ? 'single query, no continuous timeline' : 'timeline unavailable'}`);
    let window;
    let windowScope = '';
    if (raw.window !== undefined && raw.mode === 'window') {
        const boundary = object(raw.window, 'window');
        const start = number(boundary.traceReadyQpc, 'traceReadyQpc', true);
        const end = number(boundary.stopReturnedQpc, 'stopReturnedQpc', true);
        const resume = number(boundary.resumeQpc, 'resumeQpc', true);
        const stop = number(boundary.stopRequestedQpc, 'stopRequestedQpc', true);
        const last = number(boundary.lastObservedQpc, 'lastObservedQpc', true);
        if (start && end && end < start) throw new Error('Invalid trace boundary span');
        windowScope = text(boundary.timingScope, 'timingScope');
        if (start && end && frequency && origin !== undefined) {
            window = { startMs: elapsed(start), endMs: elapsed(end), resumeMs: resume ? elapsed(resume) : undefined,
                stopRequestedMs: stop ? elapsed(stop) : undefined, lastObservedMs: last ? elapsed(last) : undefined,
                requestedDurationMs: number(boundary.requestedDurationMs, 'requestedDurationMs', true), endReason: text(boundary.endReason, 'endReason') };
        } else warnings.push('Actual trace window boundaries: unavailable');
    } else if (raw.mode === 'window') warnings.push('Actual trace window boundaries: unavailable');
    const queryTotalMs = samples.reduce((total, sample) => total + sample.queryMs, 0);
    const missedIntervals = number(monitor.missedIntervals, 'missedIntervals', true);
    if (missedIntervals) warnings.push(`Missed monitor intervals: ${missedIntervals}`);
    const gapMs = monitor.runningGapMaxMs;
    if (gapMs !== undefined && (typeof gapMs !== 'number' || !Number.isFinite(gapMs) || gapMs < 0)) throw new Error('Invalid runningGapMaxMs');
    return { mode: raw.mode, target: text(raw.targetPath, 'targetPath'), pid: number(raw.childPid, 'childPid', true),
        groups, totals, liveAvailable, attribution: raw.mode !== 'monitor' && groups.length > 0,
        warnings, quality, samples, window, windowScope, qpcFrequency: frequency, queryTotalMs, gapMs, missedIntervals,
        scope: raw.mode === 'window' ? 'Observed startup prefix through STOP / flush' : raw.mode === 'launch' ? 'Observed allocations through captured process end' : 'Process counters only; no allocation attribution',
        byteScope: text(raw.byteScope, 'byteScope'),
        timelineScope: 'Process private commit and working set. Sampled peaks are lower bounds; between-query spikes may be missed. Last query is not a final exit counter. preResume is suspended, not an initialized baseline.' };
}

function buildFlameTree(profile, metric = 'traffic') {
    const field = METRICS[metric];
    if (!field) throw new Error('Unknown memory metric');
    if (metric === 'live' && !profile.liveAvailable) throw new Error('End-live attribution is unavailable');
    const root = { name: 'All observed stacks', value: 0, children: [], key: 'root' };
    const maps = new Map([[root, new Map()]]);
    let nodeCount = 1;
    for (const group of profile.groups) {
        const weight = group[field] ?? 0;
        if (!weight) continue;
        root.value = add(root.value, weight);
        let parent = root;
        for (const frame of group.frames) {
            const children = maps.get(parent);
            let child = children.get(frame.key);
            if (!child) {
                if (++nodeCount > LIMITS.nodes) throw new Error('Flame node limit exceeded');
                child = { ...frame, value: 0, children: [] };
                children.set(frame.key, child);
                parent.children.push(child);
                maps.set(child, new Map());
            }
            child.value = add(child.value, weight);
            parent = child;
        }
    }
    return root;
}

module.exports = { LIMITS, METRICS, normalizeReport, buildFlameTree };