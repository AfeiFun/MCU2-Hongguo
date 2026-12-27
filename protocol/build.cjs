const fs = require('node:fs');
const path = require('node:path');
const esbuild = require('esbuild');

const root = __dirname;
// Optional sync source for upstream protocol modules. The vendored copies under
// ./upstream are committed, so a normal build needs no external checkout.
const upstreamSrc = process.env.HONGGUO_UPSTREAM || '';
const upstreamDir = path.join(root, 'upstream');
const distDir = path.join(root, 'dist');

// Copy minimal upstream native protocol files when HONGGUO_UPSTREAM is provided.
if (upstreamSrc && fs.existsSync(upstreamSrc)) {
  fs.mkdirSync(upstreamDir, { recursive: true });
  const required = [
    'app-source.js',
    'catalog.js',
    'child-env.js',
    'cover-url.js',
    'download-quality.js',
    'error-text.js',
    'hongguo-app-catalog.js',
    'hongguo-app-search.js',
    'playback-device.js',
    'playback-signature.js',
    'playback-v5.js',
    'request-signal.js',
    'sdk-playback.js',
    'sm3.js',
    'source-policy.js',
    'upstream-probe.js',
    'web-media-guard.js',
    'quality-options.json',
  ];
  for (const name of required) {
    const src = path.join(upstreamSrc, name);
    if (fs.existsSync(src)) {
      fs.copyFileSync(src, path.join(upstreamDir, name));
    }
  }
}

fs.mkdirSync(distDir, { recursive: true });

const stub = path.join(root, 'shims/stubs.cjs');
const result = esbuild.buildSync({
  entryPoints: [path.join(root, 'entry.js')],
  outfile: path.join(distDir, 'protocol.js'),
  bundle: true,
  format: 'iife',
  platform: 'browser',
  target: ['es2020'],
  inject: [path.join(root, 'shims/globals.js')],
  minify: true,
  metafile: true,
  alias: {
    'axios': path.join(root, 'shims/axios.cjs'),
    'node:crypto': path.join(root, 'shims/crypto.js'),
    'crypto': path.join(root, 'shims/crypto.js'),
    'node:zlib': path.join(root, 'shims/zlib.js'),
    'zlib': path.join(root, 'shims/zlib.js'),
    'node:url': path.join(root, 'shims/url.cjs'),
    'url': path.join(root, 'shims/url.cjs'),
    'node:timers/promises': path.join(root, 'shims/timers.cjs'),
    'node:fs': stub, 'fs': stub,
    'node:fs/promises': stub, 'fs/promises': stub,
    'node:path': stub, 'path': stub,
    'node:os': stub, 'os': stub,
    'node:net': stub, 'net': stub,
    'node:dns': stub, 'dns': stub,
    'node:child_process': stub, 'child_process': stub,
    'node:http': stub, 'http': stub,
    'node:https': stub, 'https': stub,
    'electron': stub,
  },
});

const outPath = path.join(distDir, 'protocol.js');
const stat = fs.statSync(outPath);
const inputs = Object.keys(result.metafile.inputs).filter(p => p.includes('upstream/'));
console.log(`Built ${outPath} (${(stat.size / 1024).toFixed(1)} KB) from ${inputs.length} upstream files:`);
for (const f of inputs.sort()) console.log('  -', f);
