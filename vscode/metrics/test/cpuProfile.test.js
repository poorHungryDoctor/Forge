'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const { normalizeCpuReport, rankCpuFunctions, compareCpuProfiles, CPU_LIMITS } = require('../cpuProfile');

function report() {
    return { schemaVersion: 1, mode: 'cpu', targetPath: 'C:\\work\\mesh.exe', targetPid: 42,
        targetComplete: false, targetRunningAtTraceStop: true, targetExitCode: null, stopReason: 'duration',
        captureComplete: true, analysisComplete: true, eventsLost: 0, buffersLost: 0,
        samplePeriodUs: 1000, stackHits: 10, error: null,
        functions: [
            { name: 'mesh.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 10 },
            { name: 'mesh.exe!std::vector<double>::resize', address: '0x2000', selfHits: 6, inclusiveHits: 6 },
            { name: 'mesh.exe!operator<', address: '0x3000', selfHits: 4, inclusiveHits: 4 }
        ] };
}

test('CPU self weights are additive; inclusive weights are overlapping and template names remain literal', () => {
    const profile = normalizeCpuReport(report());
    assert.equal(profile.stackHits, 10);
    assert.equal(profile.functions.reduce((sum, row) => sum + row.selfHits, 0), 10);
    assert.equal(profile.functions.reduce((sum, row) => sum + row.inclusiveHits, 0), 20);
    assert.equal(rankCpuFunctions(profile, 'self')[0].name, 'mesh.exe!std::vector<double>::resize');
    assert.equal(rankCpuFunctions(profile, 'inclusive')[0].name, 'mesh.exe!main');
    assert.match(profile.warnings.join('\n'), /still running/);
    assert.match(profile.warnings.join('\n'), /not.*successful execution/);
    assert.equal(profile.targetRunningAtTraceStop, true);
});

test('CPU report rejects invalid count shapes, unsupported schemas, and false complete claims', () => {
    for (const mutate of [
        value => { value.schemaVersion = 3; },
        value => { value.mode = 'window'; },
        value => { value.stackHits = Number.MAX_SAFE_INTEGER + 1; },
        value => { value.functions[1].selfHits = -1; },
        value => { value.functions[1].inclusiveHits = 5; },
        value => { value.functions[1].inclusiveHits = 11; },
        value => { value.functions[1].selfHits = 5; },
        value => { value.captureComplete = true; value.eventsLost = 1; },
        value => { value.targetComplete = true; },
        value => { value.targetPid = 0; },
        value => { value.functions[0].name = 'a'.repeat(CPU_LIMITS.text + 1); },
        value => { value.functions = Array(CPU_LIMITS.functions + 1).fill(value.functions[0]); }
    ]) {
        const value = report(); mutate(value);
        assert.throws(() => normalizeCpuReport(value));
    }
    assert.throws(() => rankCpuFunctions(normalizeCpuReport(report()), 'bytes'));
});

test('CPU failure evidence remains explicitly incomplete instead of inventing samples', () => {
    const value = { ...report(), captureComplete: false, analysisComplete: false, eventsLost: null,
        buffersLost: null, samplePeriodUs: null, stackHits: 0, functions: [], targetPid: 0,
        targetRunningAtTraceStop: false, stopReason: 'error', error: 'WPR unavailable' };
    const profile = normalizeCpuReport(value);
    assert.equal(rankCpuFunctions(profile, 'self').length, 0);
    assert.match(profile.warnings.join('\n'), /WPR unavailable/);
    assert.match(profile.warnings.join('\n'), /incomplete/i);
});

test('schema-2 CPU reports preserve per-thread weights and validate their aggregate', () => {
    const value = report();
    value.schemaVersion = 2;
    value.threadBreakdownComplete = true;
    value.threads = [
        { threadId: 101, stackHits: 6, functions: [
            { name: 'mesh.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 6 },
            { name: 'mesh.exe!std::vector<double>::resize', address: '0x2000', selfHits: 6, inclusiveHits: 6 }
        ] },
        { threadId: 202, stackHits: 4, functions: [
            { name: 'mesh.exe!main', address: '0x1000', selfHits: 0, inclusiveHits: 4 },
            { name: 'mesh.exe!operator<', address: '0x3000', selfHits: 4, inclusiveHits: 4 }
        ] }
    ];
    const profile = normalizeCpuReport(value);
    assert.equal(profile.threadBreakdownComplete, true);
    assert.deepEqual(profile.threads.map(thread => thread.threadId), [101, 202]);
    assert.equal(rankCpuFunctions(profile, 'self', 101)[0].name, 'mesh.exe!std::vector<double>::resize');
    assert.equal(rankCpuFunctions(profile, 'self', 202)[0].name, 'mesh.exe!operator<');
    assert.throws(() => rankCpuFunctions(profile, 'self', 303), /not present/);

    for (const mutate of [
        input => { input.threads[1].threadId = 101; },
        input => { input.threads[0].threadId = 0x100000000; },
        input => { input.threads[0].stackHits = 7; },
        input => { input.threads[0].functions[1].selfHits = 5; },
        input => { input.threads[0].functions[0].inclusiveHits = 7; },
        input => { input.threadBreakdownComplete = false; input.analysisComplete = true; },
        input => { input.threads = Array(CPU_LIMITS.threads + 1).fill(input.threads[0]); }
    ]) {
        const invalid = structuredClone(value); mutate(invalid);
        assert.throws(() => normalizeCpuReport(invalid));
    }
});

test('schema-3 CPU reports validate call paths and function-entry source locations', () => {
    const value = report();
    value.schemaVersion = 3;
    value.threadBreakdownComplete = true;
    value.callPathAnalysisComplete = true;
    value.sourceLocationBasis = 'function-start';
    value.sourceError = null;
    value.numaTopologyComplete = true;
    value.numaError = null;
    value.numaNodes = [{ id: 0, processors: [{ group: 0, number: 0 }, { group: 0, number: 1 }],
        availableMemoryBytes: 1024 }];
    const annotate = rows => rows.map((row, index) => ({ ...row,
        callers: index ? [{ name: 'mesh.exe!main', multiInclusiveHits: row.inclusiveHits }] : [],
        callees: index ? [] : [{ name: 'mesh.exe!std::vector<double>::resize', multiInclusiveHits: 6 }],
        sourcePath: index ? 'C:\\work\\mesh.cpp' : null,
        sourceLine: index ? 120 : null
    }));
    value.functions = annotate(value.functions);
    value.threads = [{ threadId: 101, stackHits: 10, functions: annotate(value.functions) }];
    const profile = normalizeCpuReport(value);
    assert.equal(profile.callPathAnalysisComplete, true);
    assert.deepEqual(profile.functions[0].callees, [{ name: 'mesh.exe!std::vector<double>::resize', multiInclusiveHits: 6 }]);
    assert.equal(profile.functions[1].sourceLine, 120);
    assert.deepEqual(profile.numaNodes[0].processors, [{ group: 0, number: 0 }, { group: 0, number: 1 }]);
    assert.match(profile.warnings.join('\n'), /function-start mappings/);
    assert.match(profile.warnings.join('\n'), /does not measure thread CPU residency/);

    const overlapping = structuredClone(value);
    overlapping.functions[0].callees[0].multiInclusiveHits = 16;
    overlapping.threads[0].functions[0].callees[0].multiInclusiveHits = 16;
    assert.equal(normalizeCpuReport(overlapping).functions[0].callees[0].multiInclusiveHits, 16);

    for (const [label, mutate] of [
        ['call paths', input => { input.callPathAnalysisComplete = false; }],
        ['unsafe edge counts', input => { input.functions[0].callees[0].multiInclusiveHits = Number.MAX_SAFE_INTEGER + 1; }],
        ['incomplete source location', input => { input.functions[1].sourceLine = null; }],
        ['missing nested call paths', input => { delete input.threads[0].functions[0].callers; }],
        ['incomplete NUMA topology', input => { input.numaTopologyComplete = false; }],
        ['duplicate processor', input => { input.numaNodes[0].processors[1].number = 0; }]
    ]) {
        const invalid = structuredClone(value); mutate(invalid);
        assert.throws(() => normalizeCpuReport(invalid), label);
    }
});

test('CPU run comparison ranks self-share changes and reports inclusive changes separately', () => {
    const baseline = normalizeCpuReport(report());
    const candidateData = report();
    candidateData.stackHits = 20;
    candidateData.functions = [
        { name: 'mesh.exe!main', address: '0x1100', selfHits: 0, inclusiveHits: 20 },
        { name: 'mesh.exe!std::vector<double>::resize', address: '0x2100', selfHits: 15, inclusiveHits: 15 },
        { name: 'mesh.exe!operator<', address: '0x3100', selfHits: 5, inclusiveHits: 5 }
    ];
    const candidate = normalizeCpuReport(candidateData);
    const comparison = compareCpuProfiles(baseline, candidate);
    assert.deepEqual(comparison.regressions.map(row => row.name), ['mesh.exe!std::vector<double>::resize']);
    assert.deepEqual(comparison.improvements.map(row => row.name), ['mesh.exe!operator<']);
    assert.equal(comparison.regressions[0].selfChangePercentPoints, 15);
    assert.equal(comparison.improvements[0].selfChangePercentPoints, -15);
    assert.equal(comparison.inclusiveChanges.find(row => row.name === 'mesh.exe!std::vector<double>::resize').inclusiveChangePercentPoints, 15);

    const incomplete = normalizeCpuReport({ ...report(), analysisComplete: false, captureComplete: false,
        eventsLost: null, buffersLost: null });
    assert.throws(() => compareCpuProfiles(incomplete, candidate), /baseline CPU profile must have complete/);
});
