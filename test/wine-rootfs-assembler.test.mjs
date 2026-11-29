// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("assemble-wine-rootfs.py --dry-run writes valid manifest and rejects unsafe work-dir", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-rootfs-test-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const thunkDir = path.join(tmpDir, "thunks");
    const hostDir = path.join(thunkDir, "HostThunks");
    const guestDir = path.join(thunkDir, "GuestThunks");
    fs.mkdirSync(hostDir, { recursive: true });
    fs.mkdirSync(guestDir, { recursive: true });
    fs.writeFileSync(path.join(hostDir, "libvulkan-host.so"), "");
    fs.writeFileSync(path.join(guestDir, "libvulkan.so.1"), "");
    fs.writeFileSync(path.join(guestDir, "libwayland-client.so.0"), "");

    const outExt4 = path.join(tmpDir, "wine.ext4");
    const manifestPath = path.join(tmpDir, "wine-rootfs-manifest.json");
    const stdout = execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--dry-run",
        "--work-dir",
        workDir,
        "--thunk-dir",
        thunkDir,
        "--output-ext4",
        outExt4,
        "--size-mib",
        "256",
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.schemaVersion, 1);
    assert.equal(manifest.dryRun, true);
    assert.equal(manifest.sizeMib, 256);
    assert.equal(manifest.shTarget, "dash");
    assert.deepEqual(manifest.hostThunks, ["usr/local/lib/fex-emu/HostThunks/libvulkan-host.so"]);
    assert.deepEqual(manifest.guestThunks, [
      "usr/lib/x86_64-linux-gnu/libvulkan.so.1",
      "usr/lib/x86_64-linux-gnu/libwayland-client.so.0",
    ]);
    assert.equal(JSON.parse(stdout).sizeMib, 256);

    assert.throws(() => {
      execFileSync(
        "python3",
        [
          path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
          "--dry-run",
          "--work-dir",
          path.join(REPO_ROOT, "bad-work-dir"),
        ],
        { stdio: "pipe" },
      );
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("bench-fex-wasm.mjs --suite node produces JSON report and --compare prints Markdown table", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-bench-test-"));
  try {
    const beforePath = path.join(tmpDir, "before.json");
    const afterPath = path.join(tmpDir, "after.json");

    execFileSync(
      "node",
      [path.join(REPO_ROOT, "scripts/bench-fex-wasm.mjs"), "--suite", "node", "--output", beforePath],
      { encoding: "utf8" },
    );
    execFileSync(
      "node",
      [path.join(REPO_ROOT, "scripts/bench-fex-wasm.mjs"), "--suite", "node", "--output", afterPath],
      { encoding: "utf8" },
    );

    const before = JSON.parse(fs.readFileSync(beforePath, "utf8"));
    assert.equal(before.schemaVersion, 1);
    assert.equal(before.suite, "node");
    for (const key of [
      "wasm_js_boundary_latency",
      "opfs_block_device_io",
      "gpu_command_ring_throughput",
      "naga_spirv_bridge_compile",
      "display_imports_blit",
    ]) {
      assert.ok(before.benchmarks[key], `missing benchmark ${key}`);
      assert.ok(Number.isFinite(before.benchmarks[key].value) && before.benchmarks[key].value > 0);
    }

    const markdown = execFileSync(
      "node",
      [path.join(REPO_ROOT, "scripts/bench-fex-wasm.mjs"), "--compare", beforePath, afterPath],
      { encoding: "utf8" },
    );
    assert.match(markdown, /\| Benchmark \| Metric \| Before \| After \| Delta \|/);
    assert.match(markdown, /wasm_js_boundary_latency/);
    assert.match(markdown, /opfs_block_device_io/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
