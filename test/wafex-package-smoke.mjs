// SPDX-License-Identifier: MIT
// Package smoke validator for packaged wafex ExternalMM compiler/runtime dirs.
// Usage:
//   node test/wafex-package-smoke.mjs --pkg <DIR> [--allow-missing-manifest]
//                                     [--codecache-obj <FILE>] [--require-v3]
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

function parseArgs(argv) {
  const opts = {
    pkg: null,
    allowMissingManifest: false,
    codecacheObj: null,
    requireV3: false,
  };
  for (let i = 0; i < argv.length; ++i) {
    const a = argv[i];
    if (a === '--pkg' && i + 1 < argv.length) {
      opts.pkg = path.resolve(argv[++i]);
    } else if (a === '--allow-missing-manifest') {
      opts.allowMissingManifest = true;
    } else if (a === '--codecache-obj' && i + 1 < argv.length) {
      opts.codecacheObj = path.resolve(argv[++i]);
    } else if (a === '--require-v3') {
      opts.requireV3 = true;
    } else {
      throw new Error(`unknown argument: ${a}`);
    }
  }
  if (!opts.pkg) {
    throw new Error('--pkg <DIR> is required');
  }
  return opts;
}

function sha256File(filePath) {
  const h = crypto.createHash('sha256');
  h.update(fs.readFileSync(filePath));
  return h.digest('hex');
}

const REQUIRED_MANIFEST_KEYS = [
  'wafex_int_commit',
  'fex_commit',
  'hooks_version',
  'compiler_wasm_sha256',
  'codecache_o_sha256',
  'dispatch_o_sha256',
  'memory_o_sha256',
  'helper_shims_o_sha256',
  'profile',
  'built_at',
];

const HASH_FILE_MAP = [
  ['compiler_wasm_sha256', 'compiler.wasm'],
  ['codecache_o_sha256', 'codecache.o'],
  ['dispatch_o_sha256', 'dispatch.o'],
  ['memory_o_sha256', 'memory.o'],
  ['helper_shims_o_sha256', 'helper_shims.o'],
];

const BASE_CODECACHE_EXPORTS = [
  'WafexExtCacheInit',
  'WafexExtCacheSetEnabled',
  'WafexExtCachePrepareBlock',
  'WafexExtCachePopulateHooks',
  'WafexExtCacheBindDispatchBridge',
  'WafexExtCacheLookupBlock',
  'WafexExtCacheInstallBlock',
  'WafexExtCacheReleaseBlock',
  'WafexExtCacheReleaseAll',
  'WafexExtCacheSyncInvalidation',
  'WafexExtCacheOnDataCacheFlush',
  'WafexExtCacheInvalidatePhysRange',
];

const V3_CODECACHE_EXPORTS = [
  'WafexExtCachePrepareBlockHook',
  'WafexExtCacheCompileSnapshotHook',
  'WafexExtCacheTakeEvictionsHook',
];

function verifyManifest(pkg, allowMissing) {
  const manifestPath = path.join(pkg, 'MANIFEST.json');
  if (!fs.existsSync(manifestPath)) {
    if (allowMissing) {
      return { status: 'missing_allowed', hooksVersion: null };
    }
    throw new Error(`MANIFEST.json missing in ${pkg}`);
  }
  const m = JSON.parse(fs.readFileSync(manifestPath, 'utf8'));
  for (const key of REQUIRED_MANIFEST_KEYS) {
    assert(Object.prototype.hasOwnProperty.call(m, key), `MANIFEST.json missing key: ${key}`);
  }
  for (const [key, filename] of HASH_FILE_MAP) {
    const expected = m[key];
    const full = path.join(pkg, filename);
    if (expected === null) {
      assert(!fs.existsSync(full), `MANIFEST.json has null ${key} but ${filename} exists`);
      continue;
    }
    assert(typeof expected === 'string' && /^[0-9a-f]{64}$/.test(expected),
      `MANIFEST.json invalid sha256 for ${key}: ${expected}`);
    assert(fs.existsSync(full), `MANIFEST.json references missing file: ${filename}`);
    const actual = sha256File(full);
    assert.equal(actual, expected, `SHA-256 mismatch for ${filename}`);
  }
  return { status: 'verified', hooksVersion: m.hooks_version, profile: m.profile };
}

function verifyCodecacheObject(objPath, requireV3) {
  assert(fs.existsSync(objPath), `codecache.o missing: ${objPath}`);
  const undefRaw = execFileSync('llvm-nm-22', ['-u', objPath], { encoding: 'utf8' });
  const badUndef = undefRaw
    .split('\n')
    .map((l) => l.trim())
    .filter((l) => l.length > 0)
    .filter((l) => !/^U (__indirect_function_table|__stack_pointer)$/.test(l));
  assert.equal(badUndef.length, 0, `unexpected undefined symbols in ${objPath}: ${badUndef.join(', ')}`);

  const defRaw = execFileSync('llvm-nm-22', ['--defined-only', objPath], { encoding: 'utf8' });
  const defined = new Set(
    defRaw
      .split('\n')
      .map((l) => l.trim().split(/\s+/).pop())
      .filter(Boolean),
  );
  const missingBase = BASE_CODECACHE_EXPORTS.filter((s) => !defined.has(s));
  const missingV3 = V3_CODECACHE_EXPORTS.filter((s) => !defined.has(s));
  if (requireV3) {
    assert.equal(missingBase.length, 0, `missing base exports in ${objPath}: ${missingBase.join(', ')}`);
    assert.equal(missingV3.length, 0, `missing v3 exports in ${objPath}: ${missingV3.join(', ')}`);
  }
  return {
    objPath,
    sizeBytes: fs.statSync(objPath).size,
    undefSymbols: 0,
    baseExportsOk: missingBase.length === 0,
    v3ExportsOk: missingV3.length === 0,
    missingBase,
    missingV3,
  };
}

async function verifyCompilerSmoke(pkg) {
  const compilerPath = path.join(pkg, 'compiler.wasm');
  const mjsPath = path.join(pkg, 'snapshot-compiler.mjs');
  assert(fs.existsSync(compilerPath), `missing compiler.wasm in ${pkg}`);
  assert(fs.existsSync(mjsPath), `missing snapshot-compiler.mjs in ${pkg}`);
  const mod = new WebAssembly.Module(fs.readFileSync(compilerPath));
  const { createSnapshotCompiler } = await import(pathToFileURL(mjsPath).href);

  // mov rax, rdi; add rax, rsi; ret
  const sample = Buffer.from('4889f84801f0c3', 'hex');
  const results = [];
  for (const warmup of [false, true]) {
    const compiler = createSnapshotCompiler(mod, {
      dispatch: true,
      memoryProvider: 'external',
      externalProfile: 'general',
      warmup,
    });
    try {
      const out = compiler.compile(0x400000n, sample, 32, 4096);
      assert(out && out.block && out.telemetry, 'compile() returned invalid result');
      assert(WebAssembly.validate(out.block), 'compiled block failed WebAssembly.validate');
      results.push({ warmup, blockBytes: out.block.length, decoded: out.telemetry.decoded });
    } finally {
      compiler.close();
    }
  }
  return results;
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const manifest = verifyManifest(opts.pkg, opts.allowMissingManifest);
  const requireV3 = opts.requireV3 || (manifest.hooksVersion !== null && manifest.hooksVersion >= 3);
  const objPath = opts.codecacheObj ?? path.join(opts.pkg, 'codecache.o');
  const codecache = verifyCodecacheObject(objPath, requireV3);
  const compiler = await verifyCompilerSmoke(opts.pkg);
  console.log(JSON.stringify({
    status: 'PASS',
    pkg: opts.pkg,
    manifest,
    codecache,
    compiler,
  }, null, 2));
}

main().catch((err) => {
  console.error(JSON.stringify({ status: 'FAIL', error: err.message }));
  process.exit(1);
});
