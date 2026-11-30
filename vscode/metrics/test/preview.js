'use strict';

const http = require('node:http');
const fs = require('node:fs/promises');
const path = require('node:path');
const { normalizeReport, LIMITS } = require('../memoryProfile');
const { memoryProfileHtml } = require('../memoryViewer');

async function main() {
    const root = path.resolve(__dirname, '..');
    const input = path.resolve(process.argv[2] || path.join(__dirname, 'fixtures/memoryWindow.json'));
    const stat = await fs.stat(input);
    if (stat.size > LIMITS.reportBytes) throw new Error('Preview report exceeds viewer byte limit');
    const profile = normalizeReport(JSON.parse(await fs.readFile(input, 'utf8')));
    const payload = JSON.stringify({ type: 'profile', requestId: '0123456789abcdef0123456789abcdef', profile });
    if (Buffer.byteLength(payload) > LIMITS.reportBytes) throw new Error('Preview payload exceeds viewer byte limit');
    const nonce = 'forgePreview';
    const shim = `<script nonce="${nonce}">globalThis.previewMessages=[];globalThis.acquireVsCodeApi=()=>({postMessage:message=>globalThis.previewMessages.push(message)});</script>
<style nonce="${nonce}">body { --vscode-font-family: 'Segoe UI', sans-serif; --vscode-font-size: 13px; --vscode-foreground: #d4d4d4; --vscode-editor-background: #1e1e1e; --vscode-panel-border: #454545; --vscode-descriptionForeground: #b5b5b5; --vscode-focusBorder: #75b7dc; }</style>`;
    const html = memoryProfileHtml({ nonce, cspSource: "'self'", scriptUri: '/media/memoryProfile.js', styleUri: '/media/memoryProfile.css' }).replace('</head>', `${shim}</head>`);
    const server = http.createServer(async (request, response) => {
        try {
            if (request.url === '/') { response.setHeader('Content-Type', 'text/html; charset=utf-8'); response.end(html); }
            else if (request.url === '/profile') { response.setHeader('Content-Type', 'application/json'); response.end(payload); }
            else if (['/media/memoryProfile.js', '/media/memoryProfile.css'].includes(request.url)) {
                response.setHeader('Content-Type', request.url.endsWith('.js') ? 'text/javascript' : 'text/css');
                response.end(await fs.readFile(path.join(root, request.url.slice(1))));
            } else { response.statusCode = 404; response.end(); }
        } catch (error) { response.statusCode = 500; response.end(error.message); }
    });
    server.listen(Number(process.argv[3]) || 0, '127.0.0.1', () => console.log(`Preview: http://127.0.0.1:${server.address().port}/; GET /profile externally, then dispatch through window MessageEvent after ready`));
}

main().catch(error => { console.error(error); process.exitCode = 1; });