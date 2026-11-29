// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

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
