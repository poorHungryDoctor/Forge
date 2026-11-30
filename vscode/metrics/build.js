'use strict';

const fs = require('node:fs/promises');
const path = require('node:path');
const esbuild = require('esbuild');

async function build() {
    const root = __dirname;
    const media = path.join(root, 'media');
    await fs.mkdir(media, { recursive: true });
    const result = await esbuild.build({ absWorkingDir: root, entryPoints: ['webview/memoryProfile.js'],
        outfile: 'media/memoryProfile.js', bundle: true, minify: false, format: 'iife', platform: 'browser',
        target: 'chrome120', legalComments: 'inline', metafile: true });
    await fs.copyFile(path.join(root, 'webview/memoryProfile.css'), path.join(media, 'memoryProfile.css'));
    const packages = new Set();
    for (const input of Object.keys(result.metafile.inputs)) {
        const match = input.replaceAll('\\', '/').match(/node_modules\/((?:@[^/]+\/)?[^/]+)/);
        if (match) packages.add(match[1]);
    }
    const notices = ['Third-party runtime notices. Modules are bundled unminified by esbuild; no upstream source edits.'];
    for (const name of [...packages].sort()) {
        const directory = path.join(root, 'node_modules', name);
        const manifest = JSON.parse(await fs.readFile(path.join(directory, 'package.json'), 'utf8'));
        const entries = await fs.readdir(directory);
        const licenses = entries.filter(entry => /^(license|copying|notice)(\.|$)/i.test(entry));
        if (!licenses.length) throw new Error(`No license text found for bundled package ${name}`);
        notices.push(`\n${name} ${manifest.version} (${manifest.license})\n`);
        for (const license of licenses) notices.push(await fs.readFile(path.join(directory, license), 'utf8'));
    }
    await fs.writeFile(path.join(media, 'THIRD-PARTY-NOTICES.txt'), notices.join('\n'), 'utf8');
    console.log(`Bundled ${packages.size} packages; runtime assets and license notices in media/`);
}

build().catch(error => { console.error(error); process.exitCode = 1; });