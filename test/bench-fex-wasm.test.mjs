// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import { clearRgbaBuffer, drawTrianglesToRgbaBuffer } from "../runtime/private-gpu/SoftwareRasterizer.js";

const BENCH_SCRIPT = fileURLToPath(new URL("../scripts/bench-fex-wasm.mjs", import.meta.url));

test("bench-fex-wasm.mjs supports --samples N median sampling, display_buffer_reuse, and --compare", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-bench-test-"));
  const beforePath = path.join(tmpDir, "before.json");
  const afterPath = path.join(tmpDir, "after.json");
  try {
    const out1 = execFileSync(
      process.execPath,
      [BENCH_SCRIPT, "--suite", "node", "--samples", "3", "--output", beforePath],
      { encoding: "utf8" },
    );
    const report1 = JSON.parse(out1);
    assert.equal(report1.samples, 3);
    assert.ok(report1.benchmarks.display_buffer_reuse);
    assert.equal(report1.benchmarks.display_buffer_reuse.metric, "display_buffer_reuse_speedup");
    assert.equal(report1.benchmarks.display_buffer_reuse.unit, "x");
    assert.ok(report1.benchmarks.display_buffer_reuse.value > 0);
    assert.ok(report1.benchmarks.display_swizzle_throughput);
    assert.equal(report1.benchmarks.display_swizzle_throughput.metric, "display_swizzle_throughput");
    assert.equal(report1.benchmarks.display_swizzle_throughput.unit, "MiB/s");
    assert.ok(report1.benchmarks.display_swizzle_throughput.value > 0);
    assert.ok(report1.benchmarks.gpu_submit_batch_latency);
    assert.equal(report1.benchmarks.gpu_submit_batch_latency.metric, "gpu_submit_batch_latency");
    assert.equal(report1.benchmarks.gpu_submit_batch_latency.unit, "us/batch");
    assert.ok(report1.benchmarks.gpu_submit_batch_latency.value > 0);
    assert.ok(report1.benchmarks.audio_pcm_ring_throughput);
    assert.equal(report1.benchmarks.audio_pcm_ring_throughput.metric, "audio_pcm_ring_throughput");
    assert.equal(report1.benchmarks.audio_pcm_ring_throughput.unit, "MiB/s");
    assert.ok(report1.benchmarks.audio_pcm_ring_throughput.value > 0);
    assert.ok(report1.benchmarks.audio_pcm_ring_wrap_throughput);
    assert.equal(report1.benchmarks.audio_pcm_ring_wrap_throughput.metric, "audio_pcm_ring_wrap_throughput");
    assert.equal(report1.benchmarks.audio_pcm_ring_wrap_throughput.unit, "MiB/s");
    assert.ok(report1.benchmarks.audio_pcm_ring_wrap_throughput.value > 0);
    assert.ok(report1.benchmarks.persistent_code_cache_sab_hydrate);
    assert.equal(report1.benchmarks.persistent_code_cache_sab_hydrate.metric, "sab_hydrate_rate");
    assert.equal(report1.benchmarks.persistent_code_cache_sab_hydrate.unit, "entries/s");
    assert.ok(report1.benchmarks.persistent_code_cache_sab_hydrate.value > 0);
    assert.ok(report1.benchmarks.software_rasterizer_throughput);
    assert.equal(report1.benchmarks.software_rasterizer_throughput.metric, "software_rasterizer_throughput");
    assert.equal(report1.benchmarks.software_rasterizer_throughput.unit, "MiB/s");
    assert.ok(report1.benchmarks.software_rasterizer_throughput.value > 0);

    for (const [name, entry] of Object.entries(report1.benchmarks)) {
      assert.equal(entry.details.medianOf, 3, `${name} should record medianOf=3`);
      assert.equal(entry.details.samples.length, 3, `${name} should record 3 samples`);
      assert.equal(entry.value, entry.details.samples[1], `${name} value should equal median`);
    }

    execFileSync(
      process.execPath,
      [BENCH_SCRIPT, "--suite", "node", "--samples", "3", "--output", afterPath],
      { encoding: "utf8" },
    );
    const table = execFileSync(
      process.execPath,
      [BENCH_SCRIPT, "--compare", beforePath, afterPath],
      { encoding: "utf8" },
    );
    assert.match(table, /\| Benchmark \| Metric \| Before \| After \| Delta \|/);
    assert.match(table, /\| display_buffer_reuse \|/);
    assert.match(table, /\| code_arena_module_cache \|/);

    const mdCompare = execFileSync(
      process.execPath,
      [BENCH_SCRIPT, "--suite", "node", "--samples", "1", "--compare", beforePath, "--summary-markdown"],
      { encoding: "utf8" },
    );
    assert.match(mdCompare, /\| Benchmark \| Metric \| Before \| After \| Delta \|/);
    assert.match(mdCompare, /\| gpu_submit_batch_latency \|/);
    assert.match(mdCompare, /\| audio_pcm_ring_throughput \|/);

    const mdStandalone = execFileSync(
      process.execPath,
      [BENCH_SCRIPT, "--suite", "node", "--samples", "1", "--summary-markdown"],
      { encoding: "utf8" },
    );
    assert.match(mdStandalone, /\| Benchmark \| Metric \| Value \|/);
    assert.match(mdStandalone, /\| gpu_submit_batch_latency \|/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("SoftwareRasterizer clearRgbaBuffer and drawTrianglesToRgbaBuffer handle aligned/unaligned buffers and sub-viewports", () => {
  const width = 16;
  const height = 16;
  const fb = new Uint8Array(width * height * 4);
  clearRgbaBuffer(fb, width, height, null, 0, 0, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 0, 0, 255]);

  // Sub-viewport clear leaves outside pixels untouched
  clearRgbaBuffer(fb, width, height, { x: 4, y: 4, width: 4, height: 4 }, 1, 0, 0, 1);
  assert.deepEqual(Array.from(fb.subarray(0, 4)), [0, 0, 0, 255]);
  const insideOff = (4 * width + 4) * 4;
  assert.deepEqual(Array.from(fb.subarray(insideOff, insideOff + 4)), [255, 0, 0, 255]);

  // Unaligned byteOffset fallback
  const backing = new Uint8Array(width * height * 4 + 1);
  const unalignedFb = backing.subarray(1);
  clearRgbaBuffer(unalignedFb, width, height, null, 0, 1, 0, 1);
  assert.deepEqual(Array.from(unalignedFb.subarray(0, 4)), [0, 255, 0, 255]);

  // Rasterize default triangle in center and verify center pixel is shaded with alpha 255
  drawTrianglesToRgbaBuffer(fb, width, height, { x: 0, y: 0, width, height }, { count: 3 });
  const centerOff = (8 * width + 8) * 4;
  assert.equal(fb[centerOff + 3], 255);
  assert.ok(fb[centerOff] > 0 || fb[centerOff + 1] > 0 || fb[centerOff + 2] > 0);
});

test("bench-fex-wasm.mjs rejects missing flag values, non-numeric --samples, and unknown arguments", () => {
  const cases = [
    [["--suite"], /Missing value for --suite/],
    [["--output"], /Missing value for --output/],
    [["--compare"], /Missing value for --compare/],
    [["--browser-json"], /Missing value for --browser-json/],
    [["--samples"], /Missing value for --samples/],
    [["--samples", "5abc"], /Invalid --samples: 5abc/],
    [["--samples", "0"], /Invalid --samples: 0/],
    [["--suite", "bogus"], /Invalid --suite: bogus/],
    [["--unknown-flag"], /Unknown argument: --unknown-flag/],
  ];
  for (const [args, pattern] of cases) {
    assert.throws(
      () => execFileSync(process.execPath, [BENCH_SCRIPT, ...args], { encoding: "utf8", stdio: "pipe" }),
      (err) => pattern.test(String(err.stderr || err.message)),
      `Expected ${args.join(" ")} to match ${pattern}`,
    );
  }
});

test("bench-fex-wasm.mjs --compare handles non-numeric/null values, missing benchmarks object, and directory --output", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-bench-cmp-"));
  try {
    const basePath = path.join(tmpDir, "base.json");
    const targetPath = path.join(tmpDir, "target.json");
    const badJsonPath = path.join(tmpDir, "bad.json");
    const noBenchPath = path.join(tmpDir, "no-bench.json");

    fs.writeFileSync(
      basePath,
      JSON.stringify({
        benchmarks: {
          metric_a: { metric: "lat", unit: "ms", value: null },
          metric_b: { metric: "bw", unit: "MiB/s", value: 100 },
        },
      }),
      "utf8",
    );
    fs.writeFileSync(
      targetPath,
      JSON.stringify({
        benchmarks: {
          metric_a: { metric: "lat", unit: "ms", value: 12.5 },
          metric_b: { metric: "bw", unit: "MiB/s", value: 150 },
        },
      }),
      "utf8",
    );
    fs.writeFileSync(badJsonPath, "{not-json", "utf8");
    fs.writeFileSync(noBenchPath, JSON.stringify({ schemaVersion: 1 }), "utf8");

    const table = execFileSync(process.execPath, [BENCH_SCRIPT, "--compare", basePath, targetPath], {
      encoding: "utf8",
    });
    assert.match(table, /\| metric_a \| lat \(ms\) \| N\/A \| 12\.50 \| N\/A \|/);
    assert.match(table, /\| metric_b \| bw \(MiB\/s\) \| 100\.00 \| 150\.00 \| \+50\.00% \|/);

    for (const [args, pattern] of [
      [["--compare", path.join(tmpDir, "missing.json"), targetPath], /Failed to read --compare baseline/],
      [["--compare", badJsonPath, targetPath], /Invalid JSON in --compare baseline/],
      [["--compare", noBenchPath, targetPath], /missing benchmarks object/],
      [["--output", tmpDir], /Invalid --output .* path is a directory/],
    ]) {
      assert.throws(
        () => execFileSync(process.execPath, [BENCH_SCRIPT, ...args], { encoding: "utf8", stdio: "pipe" }),
        (err) => pattern.test(String(err.stderr || err.message)),
        `Expected ${args.join(" ")} to match ${pattern}`,
      );
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
