// Builds the shell frontend.
//   node scripts/build.mjs        -> dist/          production: native shell transports only,
//                                                   mock backend compiled out
//                                 -> dist-selftest/ the e2e self-test page (test builds copy
//                                                   it next to dist; never shipped)
//   node scripts/build.mjs --dev  -> dist-dev/      development: falls back to the in-page
//                                                   mock backend outside the native shell
import { build } from 'esbuild';
import { cp, mkdir, readFile, rm } from 'node:fs/promises';
import { fileURLToPath } from 'node:url';
import path from 'node:path';

const root = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const dev = process.argv.includes('--dev');
const out = path.join(root, dev ? 'dist-dev' : 'dist');

await rm(out, { recursive: true, force: true });
await mkdir(out, { recursive: true });

const common = {
    bundle: true,
    format: 'iife',
    target: ['chrome110', 'safari16'], // WebView2 (Chromium) and WebKitGTK (WebKit)
    minify: !dev,
    sourcemap: dev,
    legalComments: 'none',
    logLevel: 'warning',
    define: { __ARNDAY_MOCK__: dev ? 'true' : 'false' },
};

await build({ ...common, entryPoints: [path.join(root, 'src/main.ts')], outfile: path.join(out, 'main.js') });
await cp(path.join(root, 'public'), out, { recursive: true });
if (!dev) {
    const st = path.join(root, 'dist-selftest');
    await rm(st, { recursive: true, force: true });
    await mkdir(st, { recursive: true });
    await build({ ...common, entryPoints: [path.join(root, 'src/selftest.ts')], outfile: path.join(st, 'selftest.js') });
    await cp(path.join(root, 'selftest'), st, { recursive: true });
}

if (!dev) {
    // The production bundle must not contain the browser mock backend.
    const main = await readFile(path.join(out, 'main.js'), 'utf8');
    if (main.includes('Mock (browser)') || main.includes('confirm-mock-')) {
        throw new Error('production bundle contains the mock backend');
    }
    // M3: the whole bundle (our code AND the Markdown lexer) has no HTML-string
    // or code-evaluation sink.
    for (const sink of ['innerHTML', 'outerHTML', 'insertAdjacentHTML', 'document.write', 'eval(', 'new Function(']) {
        if (main.includes(sink)) throw new Error(`production bundle contains "${sink}"`);
    }
}
console.log(`built -> ${out}`);
