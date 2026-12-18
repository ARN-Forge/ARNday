// Bundles the page and the orb worker into dist/ (two classic scripts, no
// modules), so the result loads from a WebView2 virtual host, a WebKitGTK
// file/custom scheme, or any static server without a dev server.
import { build } from 'esbuild';
import { cp, mkdir, rm } from 'node:fs/promises';
import { fileURLToPath } from 'node:url';
import path from 'node:path';

const root = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const dist = path.join(root, 'dist');

await rm(dist, { recursive: true, force: true });
await mkdir(dist, { recursive: true });

const common = {
    bundle: true,
    format: 'iife',
    target: ['chrome110', 'safari16'],
    minify: true,
    sourcemap: true,
    legalComments: 'none',
    logLevel: 'info',
};

await build({ ...common, entryPoints: [path.join(root, 'src/main.ts')], outfile: path.join(dist, 'main.js') });
await build({ ...common, entryPoints: [path.join(root, 'src/orb/worker.ts')], outfile: path.join(dist, 'orb-worker.js') });
await cp(path.join(root, 'public'), dist, { recursive: true });
console.log('built ->', dist);
