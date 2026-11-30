'use strict';

const assert = require('node:assert/strict');
const test = require('node:test');
const fixture = require('./fixtures/memoryWindow.json');
const { LIMITS, normalizeReport, buildFlameTree } = require('../memoryProfile');

test('legacy window flame totals use requested traffic, requests or end-live, never group peaks', () => {
    const profile = normalizeReport(structuredClone(fixture));
    for (const [metric, expected] of [['traffic', 150], ['requests', 3], ['live', 30]]) {
        const tree = buildFlameTree(profile, metric);
        assert.equal(tree.value, expected);
        assert.equal(tree.children.length, 1);
        assert.equal(tree.children[0].name, 'main');
        assert.equal(tree.children[0].value, expected);
        assert.equal(tree.children[0].children.reduce((total, child) => total + child.value, 0), expected);
        assert.match(tree.children[0].children[1].name, /app\.exe.*0x22/);
    }
});

test('normalizes QPC query spans and actual window boundaries without substituting last event', () => {
    const profile = normalizeReport(fixture);
    assert.deepEqual(profile.window, { startMs: 100, endMs: 200, resumeMs: 102, stopRequestedMs: 198, lastObservedMs: 199, requestedDurationMs: 100, endReason: 'duration' });
    assert.equal(profile.samples[1].timeMs, 150);
    assert.equal(profile.samples[1].queryMs, 2);
    assert.equal(profile.samples[0].phase, 'preResume');
    assert.match(profile.timelineScope, /lower bounds/);
});

test('monitor-only, empty and single-sample reports never manufacture stack attribution', () => {
    const monitor = { mode: 'monitor', monitoringComplete: true, monitor: fixture.monitor };
    assert.equal(normalizeReport(monitor).attribution, false);
    assert.deepEqual(normalizeReport(monitor).groups, []);
    assert.equal(normalizeReport({ mode: 'monitor', monitoringComplete: false }).samples.length, 0);
    const single = structuredClone(monitor);
    single.monitor.timeline = single.monitor.timeline.slice(0, 1);
    assert.equal(normalizeReport(single).samples.length, 1);
    assert.match(normalizeReport(single).warnings.join('\n'), /sample count/);
});

test('incomplete, lost-event and missing-symbol quality are prominent and not assumed complete', () => {
    const partial = structuredClone(fixture);
    partial.captureComplete = false;
    partial.accountingComplete = false;
    partial.eventsLost = 2;
    partial.gaps.unmatchedFree = 3;
    partial.localSymbols.matchingPdb = false;
    partial.error = 'partial report';
    const warnings = normalizeReport(partial).warnings.join('\n');
    for (const pattern of [/capture/i, /accounting/i, /eventsLost.*2/, /unmatchedFree.*3/, /symbol/i, /partial report/]) assert.match(warnings, pattern);
    const unknown = structuredClone(fixture);
    delete unknown.accountingComplete;
    assert.match(normalizeReport(unknown).warnings.join('\n'), /accounting.*not reported/i);
});

test('accepts legacy and explicit schema 1, rejects future schemas and malformed numeric data', () => {
    assert.equal(normalizeReport({ ...fixture, schemaVersion: 1 }).mode, 'window');
    for (const version of [0, 2, '1', null]) assert.throws(() => normalizeReport({ ...fixture, schemaVersion: version }), /schemaVersion/);
    for (const value of [-1, 0.1, '4', Infinity, Number.MAX_SAFE_INTEGER + 1]) {
        const bad = structuredClone(fixture);
        bad.allocationStackGroups[0].trafficBytes = value;
        assert.throws(() => normalizeReport(bad), /trafficBytes/);
    }
    const bad = structuredClone(fixture);
    bad.monitor.qpcFrequency = 0;
    assert.throws(() => normalizeReport(bad), /qpcFrequency/);
    bad.monitor = structuredClone(fixture.monitor);
    bad.monitor.timeline[0].queryEndQpc = 999;
    assert.throws(() => normalizeReport(bad), /query.*span/i);
    bad.monitor = structuredClone(fixture.monitor);
    bad.captureComplete = 'true';
    assert.throws(() => normalizeReport(bad), /captureComplete/);
});

test('rejects bounds instead of silently truncating and retains hostile/source names as text', () => {
    const malicious = '</script><iframe src="https://evil.test"><img onerror=alert(1)>';
    const report = structuredClone(fixture);
    report.allocationStackGroups[0].frames[0].symbol = malicious;
    report.allocationStackGroups[0].frames[0].source = { file: '<b>source.cpp</b>', line: 12 };
    const frame = normalizeReport(report).groups[0].frames.at(-1);
    assert.equal(frame.name, malicious);
    assert.equal(frame.file, '<b>source.cpp</b>');
    assert.equal(frame.line, 12);
    report.targetPath = 'x'.repeat(LIMITS.string + 1);
    assert.throws(() => normalizeReport(report), /targetPath/);
    report.targetPath = '';
    report.allocationStackGroups = Array(LIMITS.groups + 1).fill(fixture.allocationStackGroups[0]);
    assert.throws(() => normalizeReport(report), /allocationStackGroups/);
    report.allocationStackGroups = [{ ...fixture.allocationStackGroups[0], frames: Array(LIMITS.frames + 1).fill({}) }];
    assert.throws(() => normalizeReport(report), /frames/);
    assert.throws(() => normalizeReport({ mode: 'monitor', monitor: { timeline: Array(LIMITS.samples + 1).fill({}) } }), /timeline/);
});

test('launch uses endObservedLiveBytes and missing optional end-live is unavailable, not zero', () => {
    const launch = structuredClone(fixture);
    launch.mode = 'launch';
    delete launch.window;
    for (const group of launch.allocationStackGroups) { group.endObservedLiveBytes = group.windowEndObservedLiveBytes; delete group.windowEndObservedLiveBytes; }
    assert.equal(buildFlameTree(normalizeReport(launch), 'live').value, 30);
    delete launch.allocationStackGroups[0].endObservedLiveBytes;
    assert.throws(() => buildFlameTree(normalizeReport(launch), 'live'), /unavailable/);
});