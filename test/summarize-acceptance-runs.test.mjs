// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const SUMMARIZE_PY = path.join(REPO_ROOT, "scripts", "summarize-acceptance-runs.py");

test("summarize-acceptance-runs.py aggregates D3D9 2-round, Negative Test A, and D3D11 --json-out summaries into Markdown", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-summarize-"));
  try {
    const d3d9Path = path.join(dir, "d3d9-2round.json");
    const negPath = path.join(dir, "neg-nodraw.json");
    const d3d11Path = path.join(dir, "d3d11-triangle.json");
    const mdOutPath = path.join(dir, "out", "report.md");

    fs.writeFileSync(
      d3d9Path,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        expect_negative: null,
        negative_matched: false,
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          { round: 1, nonBgCount: 15488, pixel_ok: true },
          { round: 2, nonBgCount: 15490, pixel_ok: true },
        ],
        gpu_presents: 24,
        failures: [],
      }),
      "utf8",
    );

    fs.writeFileSync(
      negPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        expect_negative: "no-draw",
        negative_matched: true,
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        rounds: [{ round: 1, nonBgCount: 0, pixel_ok: false }],
        gpu_presents: 5,
        failures: [],
      }),
      "utf8",
    );

    fs.writeFileSync(
      d3d11Path,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-triangle",
        expect_negative: null,
        negative_matched: false,
        ok: false,
        app_exit: 0,
        rounds_count: 1,
        rounds: [{ round: 1, nonBgCount: 12000, pixel_ok: false }],
        gpu_presents: 10,
        failures: ["round 1: pixel_check failed (d3d11-triangle): reasons=missing-right_green"],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, `d3d9=${d3d9Path}`, `neg-a=${negPath}`, d3d11Path, "--out", mdOutPath],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);
    assert.equal(res.stdout, fs.readFileSync(mdOutPath, "utf8"));
    assert.match(res.stdout, /\| run \| profile \| mode \| expect_negative \| rounds \| app_exit \| gpu_presents \| nonBgCount \| ok \|/);
    assert.match(res.stdout, /\| d3d9 \| d3d9-triangle \| accept \| - \| 2 \| 0 \| 24 \| 15488,15490 \| PASS \|/);
    assert.match(res.stdout, /\| neg-a \| d3d9-triangle \| accept \| no-draw \| 1 \| 0 \| 5 \| 0 \| PASS \|/);
    assert.match(res.stdout, /\| d3d11-triangle \| d3d11-triangle \| accept \| - \| 1 \| 0 \| 10 \| 12000 \| FAIL \|/);
    assert.match(res.stdout, /\*\*Total:\*\* 2\/3 passed \(1 failed\)/);
    assert.match(res.stdout, /`d3d11-triangle`: round 1: pixel_check failed/);

    // --require-all-ok exits 1 when any run failed, and 0 when all passed
    const failCheck = spawnSync(
      "python3",
      [SUMMARIZE_PY, d3d9Path, d3d11Path, "--require-all-ok", "--json"],
      { encoding: "utf8" },
    );
    assert.equal(failCheck.status, 1);
    const aggFail = JSON.parse(failCheck.stdout);
    assert.equal(aggFail.all_ok, false);
    assert.equal(aggFail.passed, 1);
    assert.equal(aggFail.failed, 1);

    const passCheck = spawnSync(
      "python3",
      [SUMMARIZE_PY, d3d9Path, negPath, "--require-all-ok", "--json"],
      { encoding: "utf8" },
    );
    assert.equal(passCheck.status, 0);
    const aggPass = JSON.parse(passCheck.stdout);
    assert.equal(aggPass.all_ok, true);
    assert.equal(aggPass.passed, 2);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
