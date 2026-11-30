'use strict';

const fs = require('node:fs');
const { execFileSync } = require('node:child_process');

// The test runs Node with the production arguments, so `similar` is a script in its fixture CWD.
if (require.main === module) {
    const args = process.argv.slice(2);
    if (process.env.FORGE_REVIEW_CLI_LOG) {
        fs.appendFileSync(process.env.FORGE_REVIEW_CLI_LOG, JSON.stringify({ cwd: process.cwd(), args }) + '\n');
    }
    const [mode, value] = args;
    const git = (...argv) => execFileSync('git', argv, { encoding: 'utf8' }).trim();
    const range = (file, first) => ({ file, first, last: first });
    const group = (...occurrences) => ({ bits: 132, tokens: 28, occurrences });
    const existing = range('base-only.txt', 2);
    let response;
    switch (mode) {
        case '--base': {
            if (git('status', '--porcelain', '--untracked-files=no')) {
                fs.writeSync(2, 'A clean tracked working tree is required for --base.\n');
                process.exit(2);
            }
            const head = git('rev-parse', 'HEAD');
            response = { base: value, head, mergeBase: git('merge-base', value, head),
                groups: [{ ...group(existing, range('../escape.cpp', 1)), here: [range('edit.txt', 2)] }] };
            break;
        }
        case '--all':
            response = { groups: [group(existing, range('edit.txt', 1)), group(existing, range('new name.txt', 1))] };
            break;
        case '--find':
            if (value === 'overflow') {
                process.stdout.write(Buffer.alloc(8 * 1024 * 1024 + 1), () => process.exit());
                break;
            }
            if (value === 'malformed') {
                fs.writeSync(1, 'not JSON');
                process.exit();
            }
            if (value === 'slow') {
                setInterval(() => {}, 1000);
                break;
            }
            response = { results: [{ ...existing, name: 'reusableHelper', lang: 'cpp', score: 9.25, signature: 'int reusableHelper()' }] };
            break;
        default:
            fs.writeSync(2, 'Unexpected fixture arguments.\n');
            process.exit(2);
    }
    if (response) {
        fs.writeSync(1, JSON.stringify(response) + '\n');
        process.exit();
    }
}
