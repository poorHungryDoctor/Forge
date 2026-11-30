import { select } from 'd3';
import flamegraph from 'd3-flame-graph/src/flamegraph.js';
import { createIcons, X, Maximize2, ChevronLeft, ChevronRight } from 'lucide';
import { buildFlameTree, METRICS } from '../memoryProfile.js';

const vscode = acquireVsCodeApi();
const element = id => document.getElementById(id);
const palette = ['#55b9bd', '#e6ba57', '#df888c', '#88b96c', '#7eadd5'];
const pageSize = 60;
let profile;
let metric = 'traffic';
let chart;
let tree;
let zoomKeys = [];
let search = '';
let sort = 'traffic';
let descending = true;
let page = 0;
let requestId;
let received = false;

function bytes(value) {
    if (value === undefined) return '--';
    const units = ['B', 'KiB', 'MiB', 'GiB', 'TiB', 'PiB'];
    let unit = 0;
    while (value >= 1024 && unit < units.length - 1) { value /= 1024; ++unit; }
    return `${value.toLocaleString(undefined, { maximumFractionDigits: unit ? 2 : 0 })} ${units[unit]}`;
}

function weight(value, selected = metric) {
    return selected === 'requests' ? `${value.toLocaleString()} requests` : bytes(value);
}

function nodeDetails(node) {
    const frame = node.data;
    return [frame.name, weight(frame.value), frame.module, frame.offset ? `Offset ${frame.offset}` : '',
        frame.pc ? `PC ${frame.pc}` : '', frame.file ? `${frame.file}${frame.line ? ':' + frame.line : ''}` : ''].filter(Boolean).join('\n');
}

function showTooltip(text, anchor) {
    const tooltip = element('tooltip');
    tooltip.textContent = text;
    tooltip.hidden = false;
    const bounds = anchor.getBoundingClientRect();
    tooltip.style.left = `${Math.max(8, Math.min(bounds.left, innerWidth - tooltip.offsetWidth - 8))}px`;
    tooltip.style.top = `${Math.max(8, Math.min(bounds.bottom + 6, innerHeight - tooltip.offsetHeight - 8))}px`;
}

function hideTooltip() { element('tooltip').hidden = true; }

function updateBreadcrumbs(node) {
    const path = node ? node.ancestors().reverse() : [];
    zoomKeys = path.slice(1).map(entry => entry.data.key);
    const nav = element('breadcrumbs');
    nav.replaceChildren();
    for (const entry of path) {
        const button = document.createElement('button');
        button.textContent = entry.depth ? entry.data.name : 'All stacks';
        button.title = nodeDetails(entry);
        button.addEventListener('click', () => { chart.zoomTo(entry); refreshFrameAccess(); });
        nav.append(button);
    }
    element('resetZoom').disabled = path.length < 2;
    page = 0;
    renderHotspots();
}

function refreshFrameAccess() {
    select(element('flame')).selectAll('g.frame').attr('role', 'button')
        .attr('tabindex', node => node.data.hide ? -1 : 0)
        .attr('aria-label', nodeDetails)
        .on('keydown', (event, node) => {
            if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); chart.zoomTo(node); refreshFrameAccess(); }
            if (event.key === 'Escape') { chart.resetZoom(); refreshFrameAccess(); }
        }).on('focus', (event, node) => showTooltip(nodeDetails(node), event.currentTarget))
        .on('blur', hideTooltip);
}

function renderFlame() {
    hideTooltip();
    chart?.destroy();
    zoomKeys = [];
    tree = buildFlameTree(profile, metric);
    document.body.dataset.total = String(tree.value);
    element('metricTotal').textContent = weight(tree.value);
    element('emptyMetric').hidden = tree.value !== 0;
    element('emptyMetric').textContent = metric === 'live' ? 'No observed allocations live at captured boundary' : 'No observed requests for this metric';
    const tooltip = () => {};
    tooltip.show = (node, anchor) => showTooltip(nodeDetails(node), anchor);
    tooltip.hide = hideTooltip;
    chart = flamegraph().width(Math.max(240, element('flame').clientWidth)).cellHeight(23)
        .transitionDuration(0).inverted(true).selfValue(false).minFrameSize(0)
        .tooltip(tooltip).sort((left, right) => right.data.value - left.data.value)
        .setLabelHandler(nodeDetails).setDetailsHandler(() => {}).setSearchHandler(() => {})
        .setSearchMatch((node, term) => !!term && node.data.name.toLowerCase().includes(term.toLowerCase()))
        .setColorMapper(node => {
            if (node.highlight) return '#f1da76';
            let hash = 0;
            for (const character of node.data.name) hash = (hash * 31 + character.charCodeAt(0)) | 0;
            return palette[Math.abs(hash) % palette.length];
        }).onClick(node => { updateBreadcrumbs(node); refreshFrameAccess(); });
    select(element('flame')).datum(tree).call(chart);
    element('flame').hidden = tree.value === 0;
    chart.search(search);
    updateBreadcrumbs(chart.findById(0));
    refreshFrameAccess();
    for (const button of document.querySelectorAll('[data-metric]')) button.setAttribute('aria-pressed', String(button.dataset.metric === metric));
}

function renderHotspots() {
    if (!profile?.attribution) return;
    const candidates = profile.groups.filter(group =>
        zoomKeys.every((key, index) => group.frames[index]?.key === key) &&
        (!search || group.frames.some(frame => frame.name.toLowerCase().includes(search.toLowerCase()))));
    candidates.sort((left, right) => {
        const delta = sort === 'name' ? left.frames.at(-1).name.localeCompare(right.frames.at(-1).name)
            : (left[METRICS[sort]] ?? -1) - (right[METRICS[sort]] ?? -1);
        return descending ? -delta : delta;
    });
    page = Math.min(page, Math.max(0, Math.ceil(candidates.length / pageSize) - 1));
    const start = page * pageSize;
    const body = element('hotspots');
    body.replaceChildren();
    for (const group of candidates.slice(start, start + pageSize)) {
        const row = document.createElement('tr');
        const leaf = document.createElement('td');
        const button = document.createElement('button');
        button.className = 'leaf';
        button.textContent = group.frames.at(-1).name;
        button.title = group.frames.map(frame => [frame.name, frame.module, frame.file ? `${frame.file}${frame.line ? ':' + frame.line : ''}` : ''].filter(Boolean).join(' | ')).join('\n');
        button.addEventListener('click', () => {
            let node = chart.findById(0);
            for (const frame of group.frames) {
                const next = node.children?.find(child => child.data.key === frame.key);
                if (!next) break;
                node = next;
            }
            chart.zoomTo(node);
            refreshFrameAccess();
        });
        leaf.append(button);
        row.append(leaf);
        for (const selected of ['traffic', 'requests', 'live']) {
            const cell = document.createElement('td');
            const value = group[METRICS[selected]];
            cell.textContent = value === undefined ? '--' : selected === 'requests' ? value.toLocaleString() : bytes(value);
            row.append(cell);
        }
        body.append(row);
    }
    element('rows').textContent = candidates.length ? `${start + 1}-${Math.min(start + pageSize, candidates.length)} / ${candidates.length}` : '0 stacks';
    element('previousPage').disabled = page === 0;
    element('nextPage').disabled = start + pageSize >= candidates.length;
    for (const heading of document.querySelectorAll('[data-sort]')) heading.setAttribute('aria-sort', heading.dataset.sort === sort ? descending ? 'descending' : 'ascending' : 'none');
}

function timelineGeometry() {
    const canvas = element('timeline');
    const width = Math.max(240, canvas.clientWidth);
    const height = canvas.clientHeight;
    const first = profile.samples[0]?.timeMs ?? 0;
    const last = profile.samples.at(-1)?.timeMs ?? 0;
    const min = Math.min(0, first, profile.window?.startMs ?? first);
    const max = Math.max(min + 1, last, profile.window?.endMs ?? last);
    return { width, height, min, max, x: time => 58 + (time - min) / (max - min) * (width - 72) };
}

function drawTimeline() {
    if (!profile) return;
    const canvas = element('timeline');
    const { width, height, min, max, x } = timelineGeometry();
    const ratio = devicePixelRatio || 1;
    canvas.width = Math.round(width * ratio);
    canvas.height = Math.round(height * ratio);
    const context = canvas.getContext('2d');
    context.scale(ratio, ratio);
    const theme = getComputedStyle(document.body);
    const foreground = theme.getPropertyValue('--vscode-foreground').trim() || '#cccccc';
    const border = theme.getPropertyValue('--vscode-panel-border').trim() || '#666666';
    const peak = profile.samples.reduce((value, sample) => Math.max(value, sample.privateCommitBytes, sample.workingSetBytes), 1);
    const y = value => height - 28 - value / peak * (height - 50);
    if (profile.window) {
        context.fillStyle = '#55b9bd28';
        context.fillRect(x(profile.window.startMs), 10, Math.max(1, x(profile.window.endMs) - x(profile.window.startMs)), height - 38);
        for (const [time, color] of [[profile.window.startMs, '#55b9bd'], [profile.window.endMs, '#55b9bd'],
            [profile.window.resumeMs, '#88b96c'], [profile.window.stopRequestedMs, '#df888c']]) {
            if (time === undefined) continue;
            context.strokeStyle = color;
            context.setLineDash([3, 3]);
            context.beginPath(); context.moveTo(x(time), 10); context.lineTo(x(time), height - 28); context.stroke();
        }
        context.setLineDash([]);
    }
    context.font = '11px sans-serif';
    for (let tick = 0; tick <= 3; ++tick) {
        const value = peak * tick / 3;
        const position = y(value);
        context.strokeStyle = border; context.globalAlpha = 0.35;
        context.beginPath(); context.moveTo(58, position); context.lineTo(width - 14, position); context.stroke();
        context.globalAlpha = 1; context.fillStyle = foreground;
        context.fillText(bytes(value), 1, position + 4, 54);
    }
    for (const [field, color] of [['privateCommitBytes', '#55b9bd'], ['workingSetBytes', '#e6ba57']]) {
        context.strokeStyle = color; context.lineWidth = 1.7; context.beginPath();
        profile.samples.forEach((sample, index) => { if (index) context.lineTo(x(sample.timeMs), y(sample[field])); else context.moveTo(x(sample.timeMs), y(sample[field])); });
        context.stroke();
        context.fillStyle = color;
        for (const sample of profile.samples) {
            context.fillRect(x(sample.timeMs) - 1.5, y(sample[field]) - 1.5, 3, 3);
            context.fillRect(x(sample.timeMs), height - (field === 'privateCommitBytes' ? 26 : 22), Math.max(1, x(sample.timeMs + sample.queryMs) - x(sample.timeMs)), 2);
        }
    }
    context.fillStyle = foreground;
    const ticks = width < 420 ? 2 : 4;
    for (let tick = 0; tick <= ticks; ++tick) {
        const time = min + (max - min) * tick / ticks;
        context.textAlign = tick === 0 ? 'left' : tick === ticks ? 'right' : 'center';
        context.fillText(`${time.toFixed(1)} ms`, x(time), height - 5);
    }
    context.textAlign = 'left';
    if (!profile.samples.length) context.fillText('No process counter samples', 64, height / 2);
    const privatePeak = profile.samples.reduce((value, sample) => Math.max(value, sample.privateCommitBytes), 0);
    const workingPeak = profile.samples.reduce((value, sample) => Math.max(value, sample.workingSetBytes), 0);
    canvas.setAttribute('aria-label', `Process memory, ${profile.samples.length} queries; sampled peak private commit ${bytes(privatePeak)}, sampled peak working set ${bytes(workingPeak)}. ${profile.timelineScope}`);
}

function renderProfile() {
    element('target').textContent = profile.target || 'Saved memory profile';
    element('scope').textContent = profile.scope;
    element('process').textContent = `${profile.mode.toUpperCase()}${profile.pid ? ' | PID ' + profile.pid : ''}`;
    element('qualityState').textContent = Object.entries(profile.quality).map(([label, complete]) => `${label}: ${complete === true ? 'complete' : complete === false ? 'incomplete' : 'unknown'}`).join(' | ');
    element('quality').classList.toggle('warning', !!profile.warnings.length);
    element('warnings').replaceChildren(...profile.warnings.map(warning => { const item = document.createElement('li'); item.textContent = warning; return item; }));
    element('timelineScope').textContent = profile.timelineScope;
    element('windowScope').hidden = !profile.window;
    if (profile.window) element('windowScope').textContent = `Trace return boundaries ${profile.window.startMs.toFixed(3)}-${profile.window.endMs.toFixed(3)} ms; resume ${profile.window.resumeMs?.toFixed(3) ?? '--'} ms; stop request ${profile.window.stopRequestedMs?.toFixed(3) ?? '--'} ms; last observed event ${profile.window.lastObservedMs?.toFixed(3) ?? '--'} ms. ${profile.windowScope || 'QPC observation boundaries, not exact event coverage. STOP flushing may extend the prefix.'}`;
    element('windowLegend').hidden = !profile.window;
    element('timelineStats').textContent = `${profile.samples.length.toLocaleString()} queries | QPC ${profile.qpcFrequency?.toLocaleString() ?? '--'} Hz | query total ${profile.queryTotalMs.toFixed(3)} ms | max running gap ${profile.gapMs?.toFixed(3) ?? '--'} ms`;
    element('attribution').hidden = !profile.attribution;
    element('noAttribution').hidden = profile.attribution;
    element('noAttribution').textContent = profile.mode === 'monitor' ? 'Process counters only; allocation attribution not captured' : 'No observed allocation stack groups in this report';
    element('liveMetric').textContent = profile.mode === 'window' ? 'Live at window end' : 'Live at captured process end';
    element('liveMetric').disabled = !profile.liveAvailable;
    element('liveSort').disabled = !profile.liveAvailable;
    element('byteScope').textContent = [profile.byteScope || 'Observed requested heap bytes; traffic includes alloc/realloc requests, not process commit or working set.',
        profile.mode === 'window' ? 'All captured prefix groups; window-end live bytes are not leaks.' : 'All captured groups; end-live bytes are not leaks.'].join(' ');
    drawTimeline();
    if (profile.attribution) renderFlame();
    element('viewer').setAttribute('aria-busy', 'false');
    document.body.dataset.rendered = 'true';
    document.body.dataset.total = String(tree?.value ?? 0);
    requestAnimationFrame(() => {
        const hierarchy = profile.attribution ? select(element('flame')).datum() : undefined;
        const nodes = hierarchy ? hierarchy.descendants().length : 1;
        const rects = element('flame').querySelectorAll('g.frame rect').length;
        vscode.postMessage({ type: 'rendered', requestId, total: hierarchy?.value ?? 0, nodes, rects, samples: profile.samples.length, mode: profile.mode });
    });
}

createIcons({ icons: { X, Maximize2, ChevronLeft, ChevronRight } });
for (const button of document.querySelectorAll('[data-metric]')) button.addEventListener('click', () => { metric = button.dataset.metric; renderFlame(); });
element('search').addEventListener('input', event => { search = event.target.value; page = 0; chart?.search(search); renderHotspots(); });
element('clearSearch').addEventListener('click', () => { search = ''; element('search').value = ''; chart?.clear(); page = 0; renderHotspots(); element('search').focus(); });
element('resetZoom').addEventListener('click', () => { chart?.resetZoom(); refreshFrameAccess(); });
for (const heading of document.querySelectorAll('[data-sort]')) heading.querySelector('button').addEventListener('click', () => {
    descending = sort === heading.dataset.sort ? !descending : heading.dataset.sort !== 'name';
    sort = heading.dataset.sort; page = 0; renderHotspots();
});
element('previousPage').addEventListener('click', () => { --page; renderHotspots(); });
element('nextPage').addEventListener('click', () => { ++page; renderHotspots(); });
element('timeline').addEventListener('pointermove', event => {
    if (!profile?.samples.length) return;
    const canvas = element('timeline');
    const geometry = timelineGeometry();
    const position = event.clientX - canvas.getBoundingClientRect().left;
    const sample = profile.samples.reduce((nearest, value) => Math.abs(geometry.x(value.timeMs) - position) < Math.abs(geometry.x(nearest.timeMs) - position) ? value : nearest);
    element('sampleDetails').textContent = `${sample.phase} | ${sample.timeMs.toFixed(3)} ms | query ${sample.queryMs.toFixed(3)} ms | private ${bytes(sample.privateCommitBytes)} | working ${bytes(sample.workingSetBytes)}`;
});
element('timeline').addEventListener('pointerleave', () => { element('sampleDetails').textContent = ''; });
new ResizeObserver(() => {
    drawTimeline();
    if (chart && profile?.attribution) { chart.width(Math.max(240, element('flame').clientWidth)).update(); refreshFrameAccess(); }
}).observe(element('viewer'));
new MutationObserver(drawTimeline).observe(document.body, { attributes: true, attributeFilter: ['class', 'style'] });
window.addEventListener('message', event => {
    const message = event.data;
    if (received || !message || Object.keys(message).length !== 3 || message.type !== 'profile' ||
        typeof message.requestId !== 'string' || !/^[a-f0-9]{32}$/.test(message.requestId) || !message.profile) return;
    received = true;
    profile = message.profile;
    requestId = message.requestId;
    try { renderProfile(); }
    catch (error) { element('qualityState').textContent = `Memory profile cannot render: ${error.message}`; element('quality').classList.add('warning'); }
});
vscode.postMessage({ type: 'ready' });