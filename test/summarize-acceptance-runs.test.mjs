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

test("summarize-acceptance-runs.py extracts ACCEPTANCE_SUMMARY from .log files and --log-glob", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-logs-"));
  try {
    const logA = path.join(dir, "w118-chrome-d3d9-r2.log");
    const logB = path.join(dir, "w119a-chrome-d3d9-nodraw.log");
    const badLog = path.join(dir, "missing-summary.txt");

    fs.writeFileSync(
      logA,
      [
        "DXVK_CANVAS: {\"nonZero\": 15488}",
        "ACCEPTANCE_SUMMARY: " +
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
              { round: 2, nonBgCount: 15488, pixel_ok: true },
            ],
            gpu_presents: 22,
            failures: [],
          }),
        "ACCEPTANCE_TABLE:",
      ].join("\n"),
      "utf8",
    );

    fs.writeFileSync(
      logB,
      [
        "GPU_STATUS: presents=4",
        "ACCEPTANCE_SUMMARY: " +
          JSON.stringify({
            mode: "accept",
            profile: "d3d9-triangle",
            expect_negative: "no-draw",
            negative_matched: true,
            ok: true,
            app_exit: 0,
            rounds_count: 1,
            rounds: [{ round: 1, nonBgCount: 0, pixel_ok: false }],
            gpu_presents: 4,
            failures: [],
          }),
      ].join("\n"),
      "utf8",
    );

    fs.writeFileSync(badLog, "just plain text without summary\n", "utf8");

    const globRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, "--log-glob", path.join(dir, "*.log"), "--require-all-ok"],
      { encoding: "utf8" },
    );
    assert.equal(globRes.status, 0);
    assert.match(globRes.stdout, /\| w118-chrome-d3d9-r2 \| d3d9-triangle \| accept \| - \| 2 \| 0 \| 22 \| 15488,15488 \| PASS \|/);
    assert.match(globRes.stdout, /\| w119a-chrome-d3d9-nodraw \| d3d9-triangle \| accept \| no-draw \| 1 \| 0 \| 4 \| 0 \| PASS \|/);
    assert.match(globRes.stdout, /\*\*Total:\*\* 2\/2 passed \(0 failed\)/);

    const missingRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, badLog],
      { encoding: "utf8" },
    );
    assert.equal(missingRes.status, 2);
    assert.match(missingRes.stderr, /summarize-acceptance-runs:/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --include-round-details renders per-round breakdown table and JSON", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-rounds-"));
  try {
    const triJson = path.join(dir, "d3d11-2round.json");
    fs.writeFileSync(
      triJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-triangle",
        expect_negative: null,
        ok: false,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 12,
            nonBgCount: 15488,
            nonBgBBox: [40, 40, 216, 216],
            pixel_ok: true,
          },
          {
            round: 2,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 12000,
            nonBgBBox: [40, 40, 200, 200],
            pixel_ok: false,
          },
        ],
        gpu_presents: 22,
        failures: ["round 2: pixel_check failed"],
      }),
      "utf8",
    );

    const mdRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, `d3d11=${triJson}`, "--include-round-details"],
      { encoding: "utf8" },
    );
    assert.equal(mdRes.status, 0);
    assert.match(mdRes.stdout, /## Per-Round Details/);
    assert.match(mdRes.stdout, /\| run \| round \| gpu_presents \| app_exit \| nonBgCount \| nonBgBBox \| pixel_ok \|/);
    assert.match(mdRes.stdout, /\| d3d11 \| 1 \| 12 \| 0 \| 15488 \| \[40, 40, 216, 216\] \| PASS \|/);
    assert.match(mdRes.stdout, /\| d3d11 \| 2 \| 10 \| 0 \| 12000 \| \[40, 40, 200, 200\] \| FAIL \|/);

    const jsonRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, `d3d11=${triJson}`, "--include-round-details", "--json"],
      { encoding: "utf8" },
    );
    assert.equal(jsonRes.status, 0);
    const parsed = JSON.parse(jsonRes.stdout);
    assert.equal(parsed.rows[0].round_details.length, 2);
    assert.equal(parsed.rows[0].round_details[0].pixel_ok, "PASS");
    assert.equal(parsed.rows[0].round_details[1].nonBgBBox, "[40, 40, 200, 200]");
    assert.equal(parsed.rows[0].round_details[1].pixel_ok, "FAIL");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py enforces --expect-profile-rounds and rejects empty --log-glob cleanly", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-expect-"));
  try {
    const d3d9Path = path.join(dir, "d3d9.json");
    const d3d11Path = path.join(dir, "d3d11.json");
    fs.writeFileSync(
      d3d9Path,
      JSON.stringify({ mode: "accept", profile: "d3d9-triangle", ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 20 }),
      "utf8",
    );
    fs.writeFileSync(
      d3d11Path,
      JSON.stringify({ mode: "accept", profile: "d3d11-triangle", ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 24 }),
      "utf8",
    );

    const okRes = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        d3d9Path,
        d3d11Path,
        "--expect-profile-rounds",
        "d3d9-triangle=2",
        "--expect-profile-rounds",
        "d3d11-triangle=2",
      ],
      { encoding: "utf8" },
    );
    assert.equal(okRes.status, 0);

    const missingProfileRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, d3d9Path, "--expect-profile-rounds", "d3d11-triangle=2", "--json"],
      { encoding: "utf8" },
    );
    assert.equal(missingProfileRes.status, 1);
    assert.match(missingProfileRes.stderr, /missing expected profile d3d11-triangle/);
    const aggMissing = JSON.parse(missingProfileRes.stdout);
    assert.equal(aggMissing.all_ok, false);
    assert.equal(aggMissing.expectation_failures.length, 1);

    const emptyGlobRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, "--log-glob", path.join(dir, "*.nonexistent.log")],
      { encoding: "utf8" },
    );
    assert.equal(emptyGlobRes.status, 2);
    assert.match(emptyGlobRes.stderr, /--log-glob matched no files:/);

    const badSpecRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, d3d9Path, "--expect-profile-rounds", "bad-format"],
      { encoding: "utf8" },
    );
    assert.equal(badSpecRes.status, 2);
    assert.match(badSpecRes.stderr, /--expect-profile-rounds must be <profile>(\[:<expect_negative>\])?=<rounds>/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --markdown-out writes Markdown table and expectation status alongside --json", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-mdout-"));
  try {
    const d3d9Path = path.join(dir, "d3d9.json");
    const d3d11Path = path.join(dir, "d3d11.json");
    const mdPassPath = path.join(dir, "nested", "pass-summary.md");
    const mdFailPath = path.join(dir, "nested", "fail-summary.md");

    fs.writeFileSync(
      d3d9Path,
      JSON.stringify({ mode: "accept", profile: "d3d9-triangle", ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 20 }),
      "utf8",
    );
    fs.writeFileSync(
      d3d11Path,
      JSON.stringify({ mode: "accept", profile: "d3d11-triangle", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 12 }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        d3d9Path,
        d3d11Path,
        "--expect-profile-rounds",
        "d3d9-triangle=2",
        "--json",
        "--markdown-out",
        mdPassPath,
      ],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    const passJson = JSON.parse(passRes.stdout);
    assert.equal(passJson.all_ok, true);
    const passMd = fs.readFileSync(mdPassPath, "utf8");
    assert.match(passMd, /\| d3d9 \| d3d9-triangle \| accept \| - \| 2 \| 0 \| 20 \| - \| PASS \|/);
    assert.match(passMd, /\*\*Expectations:\*\* PASS \(d3d9-triangle>=2\)/);

    const failRes = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        d3d9Path,
        d3d11Path,
        "--expect-profile-rounds",
        "d3d11-triangle=2",
        "--json",
        "--markdown-out",
        mdFailPath,
      ],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    const failMd = fs.readFileSync(mdFailPath, "utf8");
    assert.match(failMd, /\*\*Expectations:\*\* FAIL \(d3d11-triangle>=2\)/);
    assert.match(failMd, /## Expectation Failures/);
    assert.match(failMd, /profile d3d11-triangle: no passing run with rounds >= 2 \(best rounds=1\)/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --sort-by orders rows deterministically by ok, profile, rounds, and gpu_presents", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-sort-"));
  try {
    const p1 = path.join(dir, "a.json");
    const p2 = path.join(dir, "b.json");
    const p3 = path.join(dir, "c.json");
    fs.writeFileSync(
      p1,
      JSON.stringify({ mode: "accept", profile: "d3d9-triangle", ok: true, rounds_count: 1, gpu_presents: 8 }),
      "utf8",
    );
    fs.writeFileSync(
      p2,
      JSON.stringify({ mode: "accept", profile: "d3d11-probe", ok: false, rounds_count: 2, gpu_presents: 30 }),
      "utf8",
    );
    fs.writeFileSync(
      p3,
      JSON.stringify({ mode: "accept", profile: "d3d11-triangle", ok: true, rounds_count: 2, gpu_presents: 16 }),
      "utf8",
    );

    const byOk = JSON.parse(
      spawnSync("python3", [SUMMARIZE_PY, p1, p2, p3, "--sort-by", "ok", "--json"], { encoding: "utf8" }).stdout,
    );
    assert.deepEqual(byOk.rows.map((r) => r.run), ["b", "a", "c"]);

    const byProfile = JSON.parse(
      spawnSync("python3", [SUMMARIZE_PY, p1, p2, p3, "--sort-by", "profile", "--json"], { encoding: "utf8" }).stdout,
    );
    assert.deepEqual(byProfile.rows.map((r) => r.profile), ["d3d11-probe", "d3d11-triangle", "d3d9-triangle"]);

    const byPresents = JSON.parse(
      spawnSync("python3", [SUMMARIZE_PY, p1, p2, p3, "--sort-by", "gpu_presents", "--json"], { encoding: "utf8" }).stdout,
    );
    assert.deepEqual(byPresents.rows.map((r) => r.run), ["b", "c", "a"]);

    const byRounds = JSON.parse(
      spawnSync("python3", [SUMMARIZE_PY, p1, p2, p3, "--sort-by", "rounds", "--json"], { encoding: "utf8" }).stdout,
    );
    assert.deepEqual(byRounds.rows.map((r) => r.run), ["b", "c", "a"]);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py supports --out-json and --fail-on-any together with Markdown stdout", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-outjson-"));
  try {
    const passPath = path.join(dir, "pass.json");
    const failPath = path.join(dir, "fail.json");
    const outJsonPass = path.join(dir, "nested", "pass-agg.json");
    const outJsonFail = path.join(dir, "nested", "fail-agg.json");

    fs.writeFileSync(
      passPath,
      JSON.stringify({ mode: "accept", profile: "d3d11-triangle", ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 20 }),
      "utf8",
    );
    fs.writeFileSync(
      failPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 2,
        failures: ["app_exit is 1"],
      }),
      "utf8",
    );

    const passRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, passPath, "--out-json", outJsonPass, "--fail-on-any"],
      { encoding: "utf8" },
    );
    assert.equal(passRes.status, 0);
    assert.match(passRes.stdout, /# DXVK Acceptance Summary/);
    const aggPass = JSON.parse(fs.readFileSync(outJsonPass, "utf8"));
    assert.equal(aggPass.all_ok, true);
    assert.equal(aggPass.passed, 1);

    const failRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, passPath, failPath, "--out-json", outJsonFail, "--fail-on-any"],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    assert.match(failRes.stdout, /\*\*Total:\*\* 1\/2 passed \(1 failed\)/);
    const aggFail = JSON.parse(fs.readFileSync(outJsonFail, "utf8"));
    assert.equal(aggFail.all_ok, false);
    assert.equal(aggFail.failed, 1);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py combines --include-round-details, --markdown-out, and --out-json cleanly", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-combo-"));
  try {
    const d9Path = path.join(dir, "d3d9.json");
    const d11Path = path.join(dir, "d3d11.json");
    const mdOut = path.join(dir, "artifacts", "summary.md");
    const jsonOut = path.join(dir, "artifacts", "summary.json");

    fs.writeFileSync(
      d9Path,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          { round: 1, app_exit: 0, gpu_presents: 10, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
          { round: 2, app_exit: 0, gpu_presents: 12, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
        ],
        gpu_presents: 22,
      }),
      "utf8",
    );
    fs.writeFileSync(
      d11Path,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-triangle",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        rounds: [
          { round: 1, app_exit: 1, gpu_presents: 0, nonBgCount: 0, nonBgBBox: null, pixel_ok: false },
        ],
        gpu_presents: 0,
        failures: ["round 1: DX11_DEVICE_FAIL=0x80004005"],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        d9Path,
        d11Path,
        "--include-round-details",
        "--sort-by",
        "ok",
        "--expect-profile-rounds",
        "d3d9-triangle=2",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(res.stdout, md);
    assert.match(md, /## Per-Round Details/);
    assert.match(md, /\| d3d11 \| 1 \| 0 \| 1 \| 0 \| - \| FAIL \|/);
    assert.match(md, /\| d3d9 \| 2 \| 12 \| 0 \| 15488 \| \[40, 40, 216, 216\] \| PASS \|/);
    assert.match(md, /## Failures/);
    assert.match(md, /\*\*Expectations:\*\* PASS \(d3d9-triangle>=2\)/);
    assert.equal(agg.rows[0].run, "d3d11");
    assert.equal(agg.rows[0].round_details[0].pixel_ok, "FAIL");
    assert.equal(agg.rows[1].round_details.length, 2);

    // Rejects colliding --out-json and --markdown-out path
    const samePath = path.join(dir, "same.out");
    const collideRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, d9Path, "--out-json", samePath, "--markdown-out", samePath],
      { encoding: "utf8" },
    );
    assert.equal(collideRes.status, 2);
    assert.match(collideRes.stderr, /must not point to the same file/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py mixes .log (even with non-UTF-8 noise) and .summary.json with --expect-profile-rounds d3d11-triangle=1 --include-round-details", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-mix-"));
  try {
    const subDir = path.join(dir, "logs", "subdir");
    fs.mkdirSync(subDir, { recursive: true });
    const logPath = path.join(dir, "logs", "w123-d3d11.log");
    const summaryJsonPath = path.join(dir, "w123-d3d9.summary.json");
    const mdOut = path.join(dir, "mixed.md");
    const jsonOut = path.join(dir, "mixed.json");

    const logPrefix = Buffer.from("guest stdout: \xff\xfe binary noise\n", "latin1");
    const logBody = Buffer.from(
      "ACCEPTANCE_SUMMARY: " +
        JSON.stringify({
          mode: "accept",
          profile: "d3d11-triangle",
          expect_negative: null,
          ok: true,
          app_exit: 0,
          rounds_count: 1,
          rounds: [
            { round: 1, app_exit: 0, gpu_presents: 14, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
          ],
          gpu_presents: 14,
          failures: [],
        }) +
        "\n",
      "utf8",
    );
    fs.writeFileSync(logPath, Buffer.concat([logPrefix, logBody]));

    fs.writeFileSync(
      summaryJsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        expect_negative: null,
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          { round: 1, app_exit: 0, gpu_presents: 11, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
          { round: 2, app_exit: 0, gpu_presents: 12, nonBgCount: 15490, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
        ],
        gpu_presents: 23,
        failures: [],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        `d3d9=${summaryJsonPath}`,
        "--log-glob",
        path.join(dir, "logs", "*"),
        "--expect-profile-rounds",
        "d3d11-triangle=1",
        "--include-round-details",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.all_ok, true);
    assert.equal(agg.total, 2);
    assert.match(md, /\| d3d9 \| d3d9-triangle \| accept \| - \| 2 \| 0 \| 23 \| 15488,15490 \| PASS \|/);
    assert.match(md, /\| w123-d3d11 \| d3d11-triangle \| accept \| - \| 1 \| 0 \| 14 \| 15488 \| PASS \|/);
    assert.match(md, /\| w123-d3d11 \| 1 \| 14 \| 0 \| 15488 \| \[40, 40, 216, 216\] \| PASS \|/);
    assert.match(md, /\*\*Expectations:\*\* PASS \(d3d11-triangle>=1\)/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py isolates negative runs from positive --expect-profile-rounds and supports <profile>:<expect_negative>=<n>", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-d9-d11-neg-"));
  try {
    const d9Path = path.join(dir, "d3d9.json");
    const d11PosPath = path.join(dir, "d3d11-pos.json");
    const d11NegPath = path.join(dir, "d3d11-neg.json");
    const mdOut = path.join(dir, "combined.md");

    fs.writeFileSync(
      d9Path,
      JSON.stringify({ mode: "accept", profile: "d3d9-triangle", expect_negative: null, ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 22 }),
      "utf8",
    );
    fs.writeFileSync(
      d11PosPath,
      JSON.stringify({ mode: "accept", profile: "d3d11-triangle", expect_negative: null, ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 24 }),
      "utf8",
    );
    fs.writeFileSync(
      d11NegPath,
      JSON.stringify({ mode: "accept", profile: "d3d11-triangle", expect_negative: "no-draw", negative_matched: true, ok: true, app_exit: 0, rounds_count: 2, gpu_presents: 6 }),
      "utf8",
    );

    // Negative d3d11-triangle:no-draw=2 must NOT satisfy positive d3d11-triangle=2 when positive run is absent
    const maskedRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, d9Path, d11NegPath, "--expect-profile-rounds", "d3d11-triangle=2"],
      { encoding: "utf8" },
    );
    assert.equal(maskedRes.status, 1);
    assert.match(maskedRes.stderr, /missing expected profile d3d11-triangle \(rounds >= 2\)/);

    // Combined D3D9 + D3D11 + negative-test run passes with explicit expectations & --sort-by profile --markdown-out
    const allRes = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        d9Path,
        d11NegPath,
        d11PosPath,
        "--sort-by",
        "profile",
        "--expect-profile-rounds",
        "d3d9-triangle=2",
        "--expect-profile-rounds",
        "d3d11-triangle=2",
        "--expect-profile-rounds",
        "d3d11-triangle:no-draw=2",
        "--markdown-out",
        mdOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(allRes.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\*\*Expectations:\*\* PASS \(d3d9-triangle>=2, d3d11-triangle>=2, d3d11-triangle:no-draw>=2\)/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py handles missing input file, empty rounds array, and output directory/collision guards", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-edge-"));
  try {
    const emptyRoundsPath = path.join(dir, "empty-rounds.json");
    const mdOut = path.join(dir, "report.md");
    const jsonOut = path.join(dir, "report.json");
    fs.writeFileSync(
      emptyRoundsPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-probe",
        ok: true,
        app_exit: 0,
        rounds: [],
        gpu_presents: 4,
      }),
      "utf8",
    );

    // 1. Empty rounds array with --include-round-details --markdown-out --out-json
    const emptyRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, emptyRoundsPath, "--include-round-details", "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(emptyRes.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.doesNotMatch(md, /## Per-Round Details/);
    assert.equal(agg.rows[0].rounds, 0);
    assert.deepEqual(agg.rows[0].round_details, []);

    // 2. Missing input file in input list exits 2 cleanly without traceback
    const missingRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, emptyRoundsPath, path.join(dir, "does-not-exist.json")],
      { encoding: "utf8" },
    );
    assert.equal(missingRes.status, 2);
    assert.match(missingRes.stderr, /^summarize-acceptance-runs:/);
    assert.doesNotMatch(missingRes.stderr, /Traceback/);

    // 3. Directory --out-json and --out == --out-json collision exit 2 cleanly
    const dirOutRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, emptyRoundsPath, "--out-json", dir],
      { encoding: "utf8" },
    );
    assert.equal(dirOutRes.status, 2);
    assert.match(dirOutRes.stderr, /--out-json points to a directory/);

    const collideOutRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, emptyRoundsPath, "--out-json", jsonOut, "--out", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(collideOutRes.status, 2);
    assert.match(collideOutRes.stderr, /--out-json and --out must not point to the same file/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py aggregates d3d9-triangle, d3d11-triangle, and d3d11-cube (with colorsOk/presentColors)", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-multi-profile-"));
  try {
    const d9Path = path.join(dir, "d3d9.json");
    const d11TriPath = path.join(dir, "d3d11-tri.json");
    const d11CubePath = path.join(dir, "d3d11-cube.json");
    const mdOut = path.join(dir, "multi.md");
    const jsonOut = path.join(dir, "multi.json");

    fs.writeFileSync(
      d9Path,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          { round: 1, app_exit: 0, gpu_presents: 10, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
          { round: 2, app_exit: 0, gpu_presents: 12, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
        ],
        gpu_presents: 22,
      }),
      "utf8",
    );
    fs.writeFileSync(
      d11TriPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-triangle",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        rounds: [
          { round: 1, app_exit: 0, gpu_presents: 14, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true },
        ],
        gpu_presents: 14,
      }),
      "utf8",
    );
    fs.writeFileSync(
      d11CubePath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 36269,
            nonBgBBox: [20, 20, 236, 236],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
          },
        ],
        gpu_presents: 10,
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        d9Path,
        d11TriPath,
        d11CubePath,
        "--include-round-details",
        "--sort-by",
        "profile",
        "--expect-profile-rounds",
        "d3d9-triangle=2",
        "--expect-profile-rounds",
        "d3d11-triangle=1",
        "--expect-profile-rounds",
        "d3d11-cube=1",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.all_ok, true);
    assert.equal(agg.total, 3);
    assert.deepEqual(
      agg.rows.map((r) => r.profile),
      ["d3d11-cube", "d3d11-triangle", "d3d9-triangle"],
    );
    assert.equal(agg.rows[0].round_details[0].colorsOk, "PASS");
    assert.deepEqual(agg.rows[0].round_details[0].presentColors, ["red", "green", "blue", "yellow"]);
    assert.match(md, /\| run \| round \| gpu_presents \| app_exit \| nonBgCount \| nonBgBBox \| pixel_ok \| colors \|/);
    assert.match(md, /\| d3d11-cube \| 1 \| 10 \| 0 \| 36269 \| \[20, 20, 236, 236\] \| PASS \| PASS\(red,green,blue,yellow\) \|/);
    assert.match(md, /\*\*Expectations:\*\* PASS \(d3d9-triangle>=2, d3d11-triangle>=1, d3d11-cube>=1\)/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py displays timing_s (xw/exp/app) in Markdown and JSON when summary.timing is present", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-timing-"));
  try {
    const withTimingPath = path.join(dir, "with-timing.json");
    const noTimingPath = path.join(dir, "no-timing.json");
    const mdOut = path.join(dir, "timing.md");
    const jsonOut = path.join(dir, "timing.json");

    fs.writeFileSync(
      withTimingPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 10,
        timing: { xwayland_s: 1.25, explorer_s: 4.5, app_s: 8.75 },
      }),
      "utf8",
    );
    fs.writeFileSync(
      noTimingPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-triangle",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 22,
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, withTimingPath, noTimingPath, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.match(md, /\| run \| profile \| mode \| expect_negative \| rounds \| app_exit \| gpu_presents \| nonBgCount \| timing_s \(xw\/exp\/app\) \| ok \|/);
    assert.match(md, /\| with-timing \| d3d11-cube \| accept \| - \| 1 \| 0 \| 10 \| - \| 1\.25\/4\.50\/8\.75 \| PASS \|/);
    assert.match(md, /\| no-timing \| d3d9-triangle \| accept \| - \| 2 \| 0 \| 22 \| - \| - \| PASS \|/);
    assert.deepEqual(agg.rows[0].timing, { xwayland_s: 1.25, explorer_s: 4.5, app_s: 8.75 });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --boot-compare embeds cold-boot comparison table in Markdown and JSON", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-boot-cmp-"));
  try {
    const runJson = path.join(dir, "d3d11-cube.json");
    const baseLog = path.join(dir, "baseline.log");
    const optLog = path.join(dir, "optimized.log");
    const mdOut = path.join(dir, "report.md");
    const jsonOut = path.join(dir, "report.json");

    fs.writeFileSync(
      runJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 10,
      }),
      "utf8",
    );

    fs.writeFileSync(
      baseLog,
      [
        "[+10.00s] DXVK_TIMING xwayland_s=10.000 explorer_s=40.000 app_s=120.000",
        "[+12.00s] [fex-slow-sys] sys=9 ms=250 mod=wine64",
        "[+13.00s] [fex-spin-sys] mod=ntdll.so syscalls=5000",
        "[+14.00s] [fex-sample] mod=libX11.so dt_ms=100",
        "[+15.00s] [fex-mmap] tid=101 err=-17",
      ].join("\n"),
      "utf8",
    );

    fs.writeFileSync(
      optLog,
      [
        "[+5.00s] DXVK_TIMING xwayland_s=5.000 explorer_s=20.000 app_s=60.000",
        "[+6.00s] [fex-slow-sys] sys=9 ms=100 mod=wine64",
        "[+7.00s] [fex-mmap] tid=101 err=0",
      ].join("\n"),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        runJson,
        "--boot-compare",
        baseLog,
        optLog,
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));

    assert.match(md, /## Boot Profile Comparison:/);
    assert.match(md, /\| Metric \| Baseline \| Optimized \| Delta \| Speedup \|/);
    assert.match(md, /\| `xwayland_s` \| 10\.0s \| 5\.0s \| -5\.00 \| 2\.00x \|/);
    assert.match(md, /\| `explorer_s` \| 40\.0s \| 20\.0s \| -20\.00 \| 2\.00x \|/);
    assert.match(md, /\| `app_s` \| 120\.0s \| 60\.0s \| -60\.00 \| 2\.00x \|/);
    assert.match(md, /\| `slow_sys_ms` \| 250ms \| 100ms \| -150 \| 2\.50x \|/);
    assert.match(md, /\| `mmap_eexist_retries` \| 1retries \| 0retries \| -1 \| - \|/);

    assert.equal(agg.boot_compare.baseline, baseLog);
    assert.equal(agg.boot_compare.optimized, optLog);
    assert.equal(agg.boot_compare.rows.length, 8);
    assert.ok(agg.boot_compare.rows.some((r) => r.metric.startsWith("slow_sys_") && r.metric !== "slow_sys_ms"));
    const appRow = agg.boot_compare.rows.find((r) => r.metric === "app_s");
    assert.equal(appRow.speedup, 2);

    // Missing --boot-compare file exits cleanly with status 2
    const badRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, runJson, "--boot-compare", baseLog, path.join(dir, "missing.log")],
      { encoding: "utf8" },
    );
    assert.equal(badRes.status, 2);
    assert.match(badRes.stderr, /--boot-compare optimized file not found:/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py end-to-end d3d9-cube + d3d11-cube + --boot-compare + --expect-profile-rounds", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-e2e-cube-"));
  try {
    const d9CubeJson = path.join(dir, "d3d9-cube-2r.json");
    const d11CubeJson = path.join(dir, "d3d11-cube-1r.json");
    const baseLog = path.join(dir, "boot-base.log");
    const optLog = path.join(dir, "boot-opt.log");
    const mdOut = path.join(dir, "e2e-summary.md");
    const jsonOut = path.join(dir, "e2e-summary.json");

    fs.writeFileSync(
      d9CubeJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d9-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 12100,
            nonBgBBox: [73, 73, 183, 183],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
          },
          {
            round: 2,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 12120,
            nonBgBBox: [73, 73, 183, 183],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
          },
        ],
        gpu_presents: 20,
        timing: { xwayland_s: 1.5, explorer_s: 5.0, app_s: 9.25 },
      }),
      "utf8",
    );

    fs.writeFileSync(
      d11CubeJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 36269,
            nonBgBBox: [20, 20, 236, 236],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
          },
        ],
        gpu_presents: 10,
        timing: { xwayland_s: 1.25, explorer_s: 4.5, app_s: 8.0 },
      }),
      "utf8",
    );

    fs.writeFileSync(
      baseLog,
      [
        "[+8.00s] DXVK_TIMING xwayland_s=8.000 explorer_s=30.000 app_s=90.000",
        "[+9.00s] [fex-slow-sys] sys=9 ms=300 mod=wine64",
      ].join("\n"),
      "utf8",
    );
    fs.writeFileSync(
      optLog,
      [
        "[+4.00s] DXVK_TIMING xwayland_s=4.000 explorer_s=15.000 app_s=45.000",
        "[+5.00s] [fex-slow-sys] sys=9 ms=100 mod=wine64",
      ].join("\n"),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        `d3d9-cube=${d9CubeJson}`,
        `d3d11-cube=${d11CubeJson}`,
        "--include-round-details",
        "--sort-by",
        "profile",
        "--expect-profile-rounds",
        "d3d9-cube=2",
        "--expect-profile-rounds",
        "d3d11-cube=1",
        "--boot-compare",
        baseLog,
        optLog,
        "--require-all-ok",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0);

    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));

    assert.equal(agg.all_ok, true);
    assert.equal(agg.total, 2);
    assert.equal(agg.passed, 2);
    assert.deepEqual(
      agg.rows.map((r) => r.profile),
      ["d3d11-cube", "d3d9-cube"],
    );
    assert.equal(agg.rows[1].round_details.length, 2);
    assert.equal(agg.rows[1].round_details[0].colorsOk, "PASS");
    assert.equal(agg.boot_compare.rows.find((r) => r.metric === "app_s").speedup, 2);

    assert.match(md, /\| d3d9-cube \| d3d9-cube \| accept \| - \| 2 \| 0 \| 20 \| 12100,12120 \| 1\.50\/5\.00\/9\.25 \| PASS \|/);
    assert.match(md, /\| d3d11-cube \| d3d11-cube \| accept \| - \| 1 \| 0 \| 10 \| 36269 \| 1\.25\/4\.50\/8\.00 \| PASS \|/);
    assert.match(md, /\*\*Expectations:\*\* PASS \(d3d9-cube>=2, d3d11-cube>=1\)/);
    assert.match(md, /## Boot Profile Comparison:/);
    assert.match(md, /\| `app_s` \| 90\.0s \| 45\.0s \| -45\.00 \| 2\.00x \|/);
    assert.match(md, /\| `slow_sys_ms` \| 300ms \| 100ms \| -200 \| 3\.00x \|/);

    // Unmet --expect-profile-rounds d3d9-cube=3 fails cleanly with exit 1 while still embedding boot_compare
    const failRes = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        `d3d9-cube=${d9CubeJson}`,
        `d3d11-cube=${d11CubeJson}`,
        "--expect-profile-rounds",
        "d3d9-cube=3",
        "--boot-compare",
        baseLog,
        optLog,
        "--json",
      ],
      { encoding: "utf8" },
    );
    assert.equal(failRes.status, 1);
    assert.match(failRes.stderr, /profile d3d9-cube: no passing run with rounds >= 3 \(best rounds=2\)/);
    const failAgg = JSON.parse(failRes.stdout);
    assert.equal(failAgg.all_ok, false);
    assert.ok(failAgg.boot_compare);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py aggregates all profiles including wow64-probe, input-probe, and d3d11-scene", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-all-profiles-"));
  try {
    const mkJson = (name, payload) => {
      const p = path.join(dir, `${name}.json`);
      fs.writeFileSync(p, JSON.stringify(payload), "utf8");
      return p;
    };

    const pD9Tri = mkJson("d3d9-triangle", {
      mode: "accept",
      profile: "d3d9-triangle",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 10, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true }],
      gpu_presents: 10,
    });
    const pD9Cube = mkJson("d3d9-cube", {
      mode: "accept",
      profile: "d3d9-cube",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 10, nonBgCount: 36281, nonBgBBox: [20, 20, 236, 236], pixel_ok: true, colorsOk: true, presentColors: ["red", "green", "blue", "yellow"] }],
      gpu_presents: 10,
    });
    const pD11Tri = mkJson("d3d11-triangle", {
      mode: "accept",
      profile: "d3d11-triangle",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 12, nonBgCount: 15488, nonBgBBox: [40, 40, 216, 216], pixel_ok: true }],
      gpu_presents: 12,
    });
    const pD11Cube = mkJson("d3d11-cube", {
      mode: "accept",
      profile: "d3d11-cube",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 10, nonBgCount: 36269, nonBgBBox: [20, 20, 236, 236], pixel_ok: true, colorsOk: true, presentColors: ["red", "green", "blue", "yellow"] }],
      gpu_presents: 10,
    });
    const pD11Scene = mkJson("d3d11-scene", {
      mode: "accept",
      profile: "d3d11-scene",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 10, nonBgCount: 32000, nonBgBBox: [24, 24, 232, 232], pixel_ok: true, colorsOk: true, presentColors: ["red", "green", "blue", "yellow"] }],
      gpu_presents: 10,
    });
    const pWow64 = mkJson("wow64-probe", {
      mode: "accept",
      profile: "wow64-probe",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 0, nonBgCount: null, nonBgBBox: null, pixel_ok: null }],
      gpu_presents: 0,
    });
    const pInput = mkJson("input-probe", {
      mode: "accept",
      profile: "input-probe",
      ok: true,
      app_exit: 0,
      rounds_count: 1,
      rounds: [{ round: 1, app_exit: 0, gpu_presents: 0, nonBgCount: null, nonBgBBox: null, pixel_ok: null }],
      gpu_presents: 0,
    });

    const mdOut = path.join(dir, "all-profiles.md");
    const jsonOut = path.join(dir, "all-profiles.json");
    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        pD9Tri,
        pD9Cube,
        pD11Tri,
        pD11Cube,
        pD11Scene,
        pWow64,
        pInput,
        "--include-round-details",
        "--sort-by",
        "profile",
        "--expect-profile-rounds",
        "d3d9-triangle=1",
        "--expect-profile-rounds",
        "d3d9-cube=1",
        "--expect-profile-rounds",
        "d3d11-triangle=1",
        "--expect-profile-rounds",
        "d3d11-cube=1",
        "--expect-profile-rounds",
        "d3d11-scene=1",
        "--expect-profile-rounds",
        "wow64-probe=1",
        "--expect-profile-rounds",
        "input-probe=1",
        "--require-all-ok",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, `stderr=${res.stderr}`);

    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));

    assert.equal(agg.all_ok, true);
    assert.equal(agg.total, 7);
    assert.equal(agg.passed, 7);
    assert.deepEqual(
      agg.rows.map((r) => r.profile),
      ["d3d11-cube", "d3d11-scene", "d3d11-triangle", "d3d9-cube", "d3d9-triangle", "input-probe", "wow64-probe"],
    );

    const sceneRow = agg.rows.find((r) => r.profile === "d3d11-scene");
    assert.equal(sceneRow.nonBgCount, "32000");
    assert.equal(sceneRow.round_details[0].colorsOk, "PASS");
    assert.deepEqual(sceneRow.round_details[0].presentColors, ["red", "green", "blue", "yellow"]);

    for (const probeName of ["wow64-probe", "input-probe"]) {
      const probeRow = agg.rows.find((r) => r.profile === probeName);
      assert.equal(probeRow.gpu_presents, "0");
      assert.equal(probeRow.nonBgCount, "-");
      assert.equal(probeRow.round_details[0].pixel_ok, "-");
      assert.equal(probeRow.round_details[0].colorsOk, "-");
      assert.match(md, new RegExp(`\\| ${probeName} \\| ${probeName} \\| accept \\| - \\| 1 \\| 0 \\| 0 \\| - \\| PASS \\|`));
      assert.match(md, new RegExp(`\\| ${probeName} \\| 1 \\| 0 \\| 0 \\| - \\| - \\| - \\| - \\|`));
    }

    assert.match(md, /\| d3d11-scene \| d3d11-scene \| accept \| - \| 1 \| 0 \| 10 \| 32000 \| PASS \|/);
    assert.match(md, /\| d3d11-scene \| 1 \| 10 \| 0 \| 32000 \| \[24, 24, 232, 232\] \| PASS \| PASS\(red,green,blue,yellow\) \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py aggregates codeCacheStats, wineserver mode/elapsed, and audio-probe profile", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-w133-"));
  try {
    const baseRun = path.join(dir, "d11-cube-r1.json");
    const warmRun = path.join(dir, "d11-cube-r2-wasm64.json");
    const audioRun = path.join(dir, "audio-probe.json");
    const mdOut = path.join(dir, "w133.md");
    const jsonOut = path.join(dir, "w133.json");

    fs.writeFileSync(
      baseRun,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 36269,
            nonBgBBox: [20, 20, 236, 236],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
            codeCacheStats: { hits: 5, misses: 95, stores: 95, entries: 95 },
          },
        ],
        gpu_presents: 10,
        timing: { xwayland_s: 1.5, explorer_s: 12.0, app_s: 80.0 },
        wineserver: { mode: "x86_64", ready: true, elapsed_s: 0.45 },
      }),
      "utf8",
    );

    fs.writeFileSync(
      warmRun,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 36269,
            nonBgBBox: [20, 20, 236, 236],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
            codeCacheStats: { hits: 10, misses: 90, stores: 90, entries: 90 },
          },
          {
            round: 2,
            app_exit: 0,
            gpu_presents: 10,
            nonBgCount: 36269,
            nonBgBBox: [20, 20, 236, 236],
            pixel_ok: true,
            colorsOk: true,
            presentColors: ["red", "green", "blue", "yellow"],
            codeCacheStats: { hits: 88, misses: 12, stores: 12, entries: 102 },
          },
        ],
        gpu_presents: 20,
        timing: { xwayland_s: 1.2, explorer_s: 4.5, app_s: 28.5 },
        codeCacheStats: { hits: 88, misses: 12, stores: 12, entries: 102 },
        wineserver: { mode: "wasm64", ready: true, elapsed_s: 0.01 },
      }),
      "utf8",
    );

    fs.writeFileSync(
      audioRun,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 0, nonBgCount: null, nonBgBBox: null, pixel_ok: null }],
        gpu_presents: 0,
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        baseRun,
        warmRun,
        audioRun,
        "--include-round-details",
        "--expect-profile-rounds",
        "d3d11-cube=2",
        "--expect-profile-rounds",
        "audio-probe=1",
        "--require-all-ok",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);

    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));

    assert.equal(agg.all_ok, true);
    assert.equal(agg.total, 3);
    assert.deepEqual(agg.rows[0].codeCacheStats, { hits: 5, misses: 95, stores: 95, entries: 95 });
    assert.deepEqual(agg.rows[1].codeCacheStats, { hits: 88, misses: 12, stores: 12, entries: 102 });
    assert.deepEqual(agg.rows[1].wineserver, { mode: "wasm64", ready: true, elapsed_s: 0.01 });
    assert.equal(agg.rows[2].profile, "audio-probe");
    assert.equal(agg.rows[2].gpu_presents, "0");

    assert.match(
      md,
      /\| run \| profile \| mode \| expect_negative \| rounds \| app_exit \| gpu_presents \| nonBgCount \| timing_s \(xw\/exp\/app\) \| code_cache \(h\/m\/s\/e\) \| wineserver \| ok \|/,
    );
    assert.match(md, /\| d11-cube-r1 \| d3d11-cube \| accept \| - \| 1 \| 0 \| 10 \| 36269 \| 1\.50\/12\.00\/80\.00 \| 5\/95\/95\/95 \| x86_64\/0\.45s \| PASS \|/);
    assert.match(md, /\| d11-cube-r2-wasm64 \| d3d11-cube \| accept \| - \| 2 \| 0 \| 20 \| 36269,36269 \| 1\.20\/4\.50\/28\.50 \| 88\/12\/12\/102 \| wasm64\/0\.01s \| PASS \|/);
    assert.match(md, /\| audio-probe \| audio-probe \| accept \| - \| 1 \| 0 \| 0 \| - \| - \| - \| - \| PASS \|/);
    assert.match(md, /\| d11-cube-r2-wasm64 \| 2 \| 10 \| 0 \| 36269 \| \[20, 20, 236, 236\] \| PASS \| PASS\(red,green,blue,yellow\) \| 88\/12\/12\/102 \|/);
    assert.match(md, /\*\*Expectations:\*\* PASS \(d3d11-cube>=2, audio-probe>=1\)/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --baseline-summary computes explorer_s/app_s speedups across all 8 profiles", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-baseline-"));
  try {
    const baselineAgg = path.join(dir, "baseline-agg.json");
    fs.writeFileSync(
      baselineAgg,
      JSON.stringify({
        rows: [
          { profile: "d3d9-triangle", timing: { xwayland_s: 4.0, explorer_s: 20.0, app_s: 100.0 } },
          { profile: "d3d9-cube", timing: { xwayland_s: 4.0, explorer_s: 24.0, app_s: 120.0 } },
          { profile: "d3d11-triangle", timing: { xwayland_s: 4.0, explorer_s: 20.0, app_s: 110.0 } },
          { profile: "d3d11-cube", timing: { xwayland_s: 4.0, explorer_s: 30.0, app_s: 150.0 } },
          { profile: "d3d11-scene", timing: { xwayland_s: 4.0, explorer_s: 32.0, app_s: 160.0 } },
          { profile: "input-probe", timing: { xwayland_s: 2.0, explorer_s: 10.0, app_s: 20.0 } },
          { profile: "wow64-probe", timing: { xwayland_s: 2.0, explorer_s: 10.0, app_s: 25.0 } },
          { profile: "audio-probe", timing: { xwayland_s: 2.0, explorer_s: 10.0, app_s: 18.0 } },
        ],
      }),
      "utf8",
    );

    const mkRun = (profile, explorerS, appS, gpuPresents = 10) => {
      const p = path.join(dir, `${profile}.json`);
      fs.writeFileSync(
        p,
        JSON.stringify({
          mode: "accept",
          profile,
          ok: true,
          app_exit: 0,
          rounds_count: 1,
          gpu_presents: gpuPresents,
          timing: { xwayland_s: 1.5, explorer_s: explorerS, app_s: appS },
        }),
        "utf8",
      );
      return p;
    };

    const inputs = [
      mkRun("d3d9-triangle", 5.0, 25.0),
      mkRun("d3d9-cube", 6.0, 30.0),
      mkRun("d3d11-triangle", 5.0, 27.5),
      mkRun("d3d11-cube", 6.0, 30.0),
      mkRun("d3d11-scene", 8.0, 40.0),
      mkRun("input-probe", 2.5, 5.0, 0),
      mkRun("wow64-probe", 2.5, 5.0, 0),
      mkRun("audio-probe", 2.5, 4.5, 0),
    ];

    const mdOut = path.join(dir, "baseline-cmp.md");
    const jsonOut = path.join(dir, "baseline-cmp.json");
    const res = spawnSync(
      "python3",
      [
        SUMMARIZE_PY,
        ...inputs,
        "--baseline-summary",
        baselineAgg,
        "--require-all-ok",
        "--markdown-out",
        mdOut,
        "--out-json",
        jsonOut,
      ],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);

    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.all_ok, true);
    assert.equal(agg.baseline_comparison.length, 8);

    const d11CubeCmp = agg.baseline_comparison.find((c) => c.profile === "d3d11-cube");
    assert.equal(d11CubeCmp.explorer_speedup, 5);
    assert.equal(d11CubeCmp.app_speedup, 5);

    assert.match(md, /## Baseline Timing Comparison/);
    assert.match(md, /\| run \| profile \| baseline_explorer_s \| explorer_s \| explorer_speedup \| baseline_app_s \| app_s \| app_speedup \|/);
    assert.match(md, /\| d3d11-cube \| d3d11-cube \| 30\.00s \| 6\.00s \| 5\.00x \| 150\.00s \| 30\.00s \| 5\.00x \|/);
    assert.match(md, /\| audio-probe \| audio-probe \| 10\.00s \| 2\.50s \| 4\.00x \| 18\.00s \| 4\.50s \| 4\.00x \|/);

    // Missing --baseline-summary file exits with status 2
    const badRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, inputs[0], "--baseline-summary", path.join(dir, "missing.json")],
      { encoding: "utf8" },
    );
    assert.equal(badRes.status, 2);
    assert.match(badRes.stderr, /--baseline-summary file not found:/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --summary-dir & --glob scan latest summaries and render Category Dashboard", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-dir-"));
  try {
    const scanDir = path.join(dir, "summaries");
    fs.mkdirSync(scanDir, { recursive: true });

    // Unrelated JSON in scanDir should be ignored cleanly
    fs.writeFileSync(path.join(scanDir, "unrelated.json"), JSON.stringify({ hello: "world" }), "utf8");

    // Older failing d3d11-cube vs newer passing d3d11-cube (latest mtime wins)
    const oldCube = path.join(scanDir, "01-d3d11-cube-old.json");
    const newCube = path.join(scanDir, "02-d3d11-cube-new.json");
    fs.writeFileSync(
      oldCube,
      JSON.stringify({ mode: "accept", profile: "d3d11-cube", ok: false, app_exit: 1, rounds_count: 1, gpu_presents: 0 }),
      "utf8",
    );
    fs.utimesSync(oldCube, new Date(1700000000000), new Date(1700000000000));

    fs.writeFileSync(
      newCube,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-cube",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 20,
        timing: { xwayland_s: 1.0, explorer_s: 4.0, app_s: 20.0 },
        codeCacheStats: { hits: 80, misses: 20, stores: 20, entries: 100 },
        wineserver: { mode: "wasm64", ready: true, elapsed_s: 0.01 },
      }),
      "utf8",
    );
    fs.utimesSync(newCube, new Date(1700000100000), new Date(1700000100000));

    fs.writeFileSync(
      path.join(scanDir, "d3d9-cube.json"),
      JSON.stringify({ mode: "accept", profile: "d3d9-cube", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 10 }),
      "utf8",
    );
    fs.writeFileSync(
      path.join(scanDir, "wow64-probe.json"),
      JSON.stringify({ mode: "accept", profile: "wow64-probe", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 0 }),
      "utf8",
    );
    fs.writeFileSync(
      path.join(scanDir, "audio-probe.json"),
      JSON.stringify({ mode: "accept", profile: "audio-probe", ok: false, app_exit: 1, rounds_count: 1, gpu_presents: 0, failures: ["AUDIO_PROBE_OPEN_FAIL=0x2"] }),
      "utf8",
    );

    const mdOut = path.join(dir, "dashboard.md");
    const jsonOut = path.join(dir, "dashboard.json");
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, "--summary-dir", scanDir, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);

    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.total, 4);
    assert.equal(agg.passed, 3);
    assert.equal(agg.failed, 1);

    const byCat = Object.fromEntries(agg.category_dashboard.map((c) => [c.category, c]));
    assert.equal(byCat["Boot / Wineserver / CodeCache"].passed, 1);
    assert.equal(byCat["Boot / Wineserver / CodeCache"].total, 1);
    assert.equal(byCat["Boot / Wineserver / CodeCache"].pass_rate, 100.0);
    assert.equal(byCat["D3D9 3D"].passed, 1);
    assert.equal(byCat["D3D9 3D"].pass_rate, 100.0);
    assert.equal(byCat["D3D11 3D"].passed, 1);
    assert.equal(byCat["D3D11 3D"].pass_rate, 100.0);
    assert.equal(byCat["WoW64 / Input / Audio"].passed, 1);
    assert.equal(byCat["WoW64 / Input / Audio"].failed, 1);
    assert.equal(byCat["WoW64 / Input / Audio"].total, 2);
    assert.equal(byCat["WoW64 / Input / Audio"].pass_rate, 50.0);

    assert.match(md, /## Category Dashboard/);
    assert.match(md, /\| category \| passed \| total \| failed \| pass_rate \| profiles \|/);
    assert.match(md, /\| Boot \/ Wineserver \/ CodeCache \| 1 \| 1 \| 0 \| 100\.0% \| d3d11-cube \|/);
    assert.match(md, /\| D3D9 3D \| 1 \| 1 \| 0 \| 100\.0% \| d3d9-cube \|/);
    assert.match(md, /\| D3D11 3D \| 1 \| 1 \| 0 \| 100\.0% \| d3d11-cube \|/);
    assert.match(md, /\| WoW64 \/ Input \/ Audio \| 1 \| 2 \| 1 \| 50\.0% \| audio-probe, wow64-probe \|/);

    // --glob also matches .json summaries directly
    const globRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, "--glob", path.join(scanDir, "d3d9-*.json"), "--json"],
      { encoding: "utf8" },
    );
    assert.equal(globRes.status, 0, globRes.stderr);
    const globAgg = JSON.parse(globRes.stdout);
    assert.equal(globAgg.total, 1);
    assert.equal(globAgg.rows[0].profile, "d3d9-cube");

    // Sparse round1 defaults + multiline failure string in --summary-dir
    const sparseDir = path.join(dir, "sparse");
    fs.mkdirSync(sparseDir, { recursive: true });
    fs.writeFileSync(
      path.join(sparseDir, "sparse-r1.json"),
      JSON.stringify({
        profile: "d3d11-triangle",
        ok: false,
        rounds: [{}],
        failures: ["line1\nline2\n" + "x".repeat(300)],
      }),
      "utf8",
    );
    const sparseRes = spawnSync(
      "python3",
      [SUMMARIZE_PY, "--summary-dir", sparseDir, "--include-round-details"],
      { encoding: "utf8" },
    );
    assert.equal(sparseRes.status, 0, sparseRes.stderr);
    assert.match(sparseRes.stdout, /\| sparse-r1 \| d3d11-triangle \| - \| - \| 1 \| - \| - \| - \| FAIL \|/);
    assert.match(sparseRes.stdout, /\| sparse-r1 \| 1 \| - \| - \| - \| - \| - \|/);
    assert.match(sparseRes.stdout, /- `sparse-r1`: line1 line2 x+\.\.\.\n/);
    assert.match(sparseRes.stdout, /\| D3D11 3D \| 0 \| 1 \| 1 \| 0\.0% \| d3d11-triangle \|/);
    assert.match(sparseRes.stdout, /\| D3D9 3D \| 0 \| 0 \| 0 \| - \| - \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts audio-probe telemetry and wineserver-wasm64 fields", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-audio-ws-"));
  try {
    const audioWsJson = path.join(dir, "audio-wasm64.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      audioWsJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        wineserver_mode: "wasm64",
        wineserver_pid: 42,
        wineserver_ready: true,
        wineserver_elapsed_s: 0.04,
        audio_status: "state=running frames=128",
        audio_summary: { state: "running", frames: 128 },
        rounds: [
          {
            round: 1,
            app_exit: 0,
            gpu_presents: 0,
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            console_text: "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_WHDR_DONE=1\nAUDIO_PROBE_OK\n",
          },
        ],
      }),
      "utf8",
    );

    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, audioWsJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.wineserver.mode, "wasm64");
    assert.equal(row.wineserver.pid, 42);
    assert.equal(row.wineserver.elapsed_s, 0.04);
    assert.equal(row.audio_probe.open_ok, true);
    assert.equal(row.audio_probe.write_ok, true);
    assert.equal(row.audio_probe.whdr_done, true);
    assert.equal(row.audio_probe.probe_ok, true);
    assert.equal(row.audio_probe.audio_status, "state=running frames=128");
    assert.match(md, /\| audio_probe \| ok \|/);
    assert.match(md, /\| audio-wasm64\.summary \| audio-probe \| accept \| - \| 1 \| 0 \| 0 \| - \| wasm64\/0\.04s \| open\/write\/whdr=1\/ok\/frames=128 \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py renders per-profile badges for d3d11-scene, d3d9-cube, audio-probe, input-probe, and wow64-probe", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-badges-"));
  try {
    const files = [
      ["d3d11-scene.json", { mode: "accept", profile: "d3d11-scene", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 6, bc3: true, dynamicVb: true, rounds: [{ round: 1, nonBgCount: 37102 }] }],
      ["d3d9-cube.json", { mode: "accept", profile: "d3d9-cube", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 9, rounds: [{ round: 1, nonBgCount: 12100 }] }],
      ["audio-probe.json", { mode: "accept", profile: "audio-probe", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 0, audio_summary: { state: "running", frames: 128 }, rounds: [{ round: 1, markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"] }] }],
      ["input-probe.json", { mode: "accept", profile: "input-probe", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 0, input_probe_external: true, input_status: "events=4 state=ok", input_summary: { events: 4 } }],
      ["wow64-probe.json", { mode: "accept", profile: "wow64-probe", ok: true, app_exit: 0, rounds_count: 1, gpu_presents: 0, wow64_mode: "d3d9" }],
    ];
    const paths = files.map(([name, data]) => {
      const p = path.join(dir, name);
      fs.writeFileSync(p, JSON.stringify(data), "utf8");
      return p;
    });
    const jsonOut = path.join(dir, "badges.json");
    const mdOut = path.join(dir, "badges.md");
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, ...paths, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const byProf = Object.fromEntries(agg.profile_badges.map((b) => [b.profile, b]));
    assert.equal(byProf["d3d11-scene"].badge, "d3d11-scene:PASS(presents=6,nonBg=37102,bc3,dynamicVb)");
    assert.equal(byProf["d3d9-cube"].badge, "d3d9-cube:PASS(presents=9,nonBg=12100)");
    assert.equal(byProf["audio-probe"].badge, "audio-probe:PASS(open/write/ok/frames=128)");
    assert.equal(byProf["input-probe"].badge, "input-probe:PASS(events=4,ext)");
    assert.equal(byProf["wow64-probe"].badge, "wow64-probe:PASS(mode=d3d9)");
    assert.match(md, /### Profile Badges/);
    assert.match(md, /`d3d11-scene:PASS\(presents=6,nonBg=37102,bc3,dynamicVb\)`/);
    assert.match(md, /`input-probe:PASS\(events=4,ext\)`/);
    assert.match(md, /`wow64-probe:PASS\(mode=d3d9\)`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts wasm://wasm/... trap stack lines into failure diagnostics", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-wasm-trap-"));
  try {
    const trapJson = path.join(dir, "trap.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      trapJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: false,
        app_exit: -11,
        rounds_count: 1,
        gpu_presents: 0,
        failures: ["round 1: app_exit is -11, expected 0"],
        rounds: [
          {
            round: 1,
            console_text: [
              "RuntimeError: memory access out of bounds",
              "    at libasound-host.so.snd_pcm_info_set_subdevice (wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3)",
              "    at wasm://wasm/daaefef6:wasm-function[1]:0x4f",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, trapJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.deepEqual(agg.rows[0].wasm_traps, [
      "at libasound-host.so.snd_pcm_info_set_subdevice (wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3)",
      "at wasm://wasm/daaefef6:wasm-function[1]:0x4f",
    ]);
    assert.match(md, /  - wasm_trap: `at libasound-host\.so\.snd_pcm_info_set_subdevice \(wasm:\/\/wasm\/libasound-host\.so-00031e2a:wasm-function\[160\]:0x7ba3\)`/);
    assert.match(md, /  - wasm_trap: `at wasm:\/\/wasm\/daaefef6:wasm-function\[1\]:0x4f`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py aggregates 2-round d3d11-scene with audio-probe WASM trap diagnostics", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-scene-trap-"));
  try {
    const sceneJson = path.join(dir, "d3d11-scene-r2.summary.json");
    const audioTrapJson = path.join(dir, "audio-trap.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      sceneJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 12,
        bc3: true,
        dynamicVb: true,
        timing: { xwayland_s: 6.5, explorer_s: 120.0, app_s: 340.0 },
        codeCacheStats: { hits: 1800, misses: 200, stores: 200, entries: 2000 },
        rounds: [
          { round: 1, app_exit: 0, gpu_presents: 6, nonBgCount: 37102, nonBgBBox: [10, 10, 245, 245], pixel_ok: true },
          { round: 2, app_exit: 0, gpu_presents: 6, nonBgCount: 37102, nonBgBBox: [10, 10, 245, 245], pixel_ok: true },
        ],
      }),
      "utf8",
    );
    fs.writeFileSync(
      audioTrapJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: false,
        app_exit: -11,
        rounds_count: 1,
        gpu_presents: 0,
        failures: [],
        log_text: "    at libasound-host.so.snd_pcm_info_set_subdevice (wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3)\n",
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, sceneJson, audioTrapJson, "--include-round-details", "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.total, 2);
    assert.equal(agg.passed, 1);
    assert.equal(agg.failed, 1);
    assert.match(md, /\| d3d11-scene-r2\.summary \| d3d11-scene \| accept \| - \| 2 \| 0 \| 12 \| 37102,37102 \| 6\.50\/120\.00\/340\.00 \| 1800\/200\/200\/2000 \| PASS \|/);
    assert.match(md, /- `audio-trap\.summary`: failed\n  - wasm_trap: `at libasound-host\.so\.snd_pcm_info_set_subdevice/);
    assert.match(md, /`d3d11-scene:PASS\(presents=12,nonBg=37102,37102,bc3,dynamicVb\)`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py renders r2_speedup and lazy_mat columns for 2-round warm-boot summaries", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-r2-lazy-"));
  try {
    const r2Json = path.join(dir, "d3d11-scene-r2.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      r2Json,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 12,
        bc3: true,
        dynamicVb: true,
        timing: { xwayland_s: 6.0, explorer_s: 80.0, app_s: 200.0 },
        timing_delta: { explorer_s_delta: -160.0, explorer_s_speedup: 3.0, app_s_delta: -400.0, app_s_speedup: 3.0 },
        codeCacheStats: { hits: 4000, misses: 100, stores: 100, entries: 4100 },
        codeCacheSummary: { lazyMaterializations: 3800, lazyMaterializeMs: 420.2 },
        rounds: [
          { round: 1, nonBgCount: 37102 },
          { round: 2, nonBgCount: 37102 },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, r2Json, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].timing_delta.app_s_speedup, 3.0);
    assert.equal(agg.rows[0].codeCacheSummary.lazyMaterializations, 3800);
    assert.match(md, /\| r2_speedup \(exp\/app\) \| code_cache \(h\/m\/s\/e\) \| lazy_mat \| ok \|/);
    assert.match(md, /\| 3\.00x\/3\.00x \| 4000\/100\/100\/4100 \| 3800 \(420ms\) \| PASS \|/);
    assert.match(md, /`d3d11-scene:PASS\(presents=12,nonBg=37102,37102,bc3,dynamicVb,r2=3\.00x\)`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py renders host_mem (rss/swap) column and ignores empty timing_delta", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-hostmem-"));
  try {
    const hmJson = path.join(dir, "w164a-scene.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      hmJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 6,
        timing_delta: {},
        host_mem: { peak_chrome_rss_mib: 8809.4, peak_swap_used_mib: 128.0, chrome_rss_mib_delta: 4609.2 },
        rounds: [{ round: 1, nonBgCount: 37102 }],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, hmJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].host_mem.peak_chrome_rss_mib, 8809.4);
    assert.equal(agg.rows[0].timing_delta, undefined);
    assert.doesNotMatch(md, /r2_speedup/);
    assert.match(md, /\| host_mem \(rss\/swap\) \| ok \|/);
    assert.match(md, /\| 8809\(\+4609\)\/128 MiB \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py warns on Round 2+ warm-cache hydration timeout", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-hydrate-warn-"));
  try {
    const warnJson = path.join(dir, "w164a-r2.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      warnJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 18,
        rounds: [
          {
            round: 1,
            nonBgCount: 36323,
            codeCacheStats: [
              { round: 1, phase: "prewarm", hydratedEntries: 0 },
              { round: 1, phase: "live", hydratedEntries: 0 },
              { round: 1, phase: "post-round", hydratedEntries: 0 },
            ],
          },
          {
            round: 2,
            nonBgCount: 36323,
            codeCacheStats: [
              { round: 2, phase: "prewarm", hydratedEntries: 0, hydratedMs: 25.0 },
              { round: 2, phase: "live", hydratedEntries: 0, misses: 6144 },
              { round: 2, phase: "live", hydratedEntries: 0, misses: 9935 },
              { round: 2, phase: "post-round", hydratedEntries: 24576, hydratedMs: 15971.4 },
            ],
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, warnJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].code_cache_warning.hydration_timeout, true);
    assert.equal(agg.rows[0].code_cache_warning.live_workers_zero_hydrated, 2);
    assert.equal(agg.rows[0].code_cache_warning.post_round_hydrated_entries, 24576);
    assert.equal(agg.warnings.length, 1);
    assert.match(md, /## Warnings\n- `w164a-r2\.summary`: warm-cache hydration timeout: 2 live worker\(s\) had hydratedEntries=0 while post-round hydrated 24576 entries in 15971\.4ms/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py renders input_probe, audio_probe, and host_mem columns together", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-all-cols-"));
  try {
    const inpJson = path.join(dir, "input.summary.json");
    const audJson = path.join(dir, "audio.summary.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      inpJson,
      JSON.stringify({
        mode: "accept",
        profile: "input-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        input_status: "events=4 state=ok",
        input_summary: { events: 4, state: "ok" },
        host_mem: { peak_chrome_rss_mib: 5120.0, peak_swap_used_mib: 0.0 },
      }),
      "utf8",
    );
    fs.writeFileSync(
      audJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        audio_status: "state=running frames=128",
        audio_summary: { state: "running", frames: 128 },
        rounds: [{ round: 1, markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"] }],
        host_mem: { peak_chrome_rss_mib: 5400.0, peak_swap_used_mib: 10.0 },
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, inpJson, audJson, "--markdown-out", mdOut], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| host_mem \(rss\/swap\) \| audio_probe \| input_probe \| ok \|/);
    assert.match(md, /\| 5120\/0 MiB \| - \| events=4\/state=ok \| PASS \|/);
    assert.match(md, /\| 5400\/10 MiB \| open\/write\/ok\/frames=128 \| - \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py falls back to rounds[].host_mem, rounds[].audio_status, and rounds[].input_status", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-round-fallback-"));
  try {
    const inpJson = path.join(dir, "inp-r2.summary.json");
    const audJson = path.join(dir, "aud-r1.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      inpJson,
      JSON.stringify({
        mode: "accept",
        profile: "input-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 0,
        rounds: [
          { round: 1, input_status: "events=2 state=ok", host_mem: { chrome_rss_mib: 4000.0, swap_used_mib: 0.0 } },
          { round: 2, input_status: "events=5 state=ok", host_mem: { chrome_rss_mib: 6200.0, swap_used_mib: 32.0 } },
        ],
      }),
      "utf8",
    );
    fs.writeFileSync(
      audJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        rounds: [
          {
            round: 1,
            audio_status: "state=running frames=256",
            markers: ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
            host_mem: { peak_chrome_rss_mib: 5100.0, peak_swap_used_mib: 16.0 },
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, inpJson, audJson, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].host_mem.peak_chrome_rss_mib, 6200.0);
    assert.equal(agg.rows[0].host_mem.chrome_rss_mib_delta, 2200.0);
    assert.equal(agg.rows[0].host_mem.peak_swap_used_mib, 32.0);
    assert.equal(agg.rows[0].host_mem.swap_used_mib_delta, 32.0);
    assert.equal(agg.rows[0].input_status, "events=5 state=ok");
    assert.equal(agg.rows[1].host_mem.peak_chrome_rss_mib, 5100.0);
    assert.equal(agg.rows[1].audio_probe.audio_status, "state=running frames=256");
    assert.match(md, /\| 6200\(\+2200\)\/32\(\+32\) MiB \| - \| events=5 state=ok \| PASS \|/);
    assert.match(md, /\| 5100\/16 MiB \| open\/write\/ok \| - \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py renders warm_cache (hyd/saved) column with hydratedEntries and bytesSaved", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-warm-cache-"));
  try {
    const wcJson = path.join(dir, "w173-r2.summary.json");
    const mdOut = path.join(dir, "agg.md");
    fs.writeFileSync(
      wcJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 18,
        timing_delta: { explorer_s_speedup: 2.5, app_s_speedup: 3.1 },
        codeCacheStats: { hits: 20000, misses: 500, stores: 500, entries: 20500, hydratedEntries: 24576, bytesSaved: 134217728 },
        codeCacheSummary: { hydratedEntries: 24576, lazyMaterializations: 19800, lazyMaterializeMs: 310.0, bytesSaved: 134217728 },
        rounds: [{ round: 1, nonBgCount: 36323 }, { round: 2, nonBgCount: 36323 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, wcJson, "--markdown-out", mdOut], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| r2_speedup \(exp\/app\) \| code_cache \(h\/m\/s\/e\) \| lazy_mat \| warm_cache \(hyd\/saved\) \| ok \|/);
    assert.match(md, /\| 2\.50x\/3\.10x \| 20000\/500\/500\/20500 \| 19800 \(310ms\) \| 24576\/128\.0 MiB \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py aggregates per-round codeCacheStats lists and code_cache_by_round without double-counting", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "w176-cc-by-round-"));
  try {
    const jsonPath = path.join(dir, "w175.summary.json");
    const outJson = path.join(dir, "summary.json");
    const outMd = path.join(dir, "summary.md");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 18,
        rounds: [
          {
            round: 1,
            nonBgCount: 36323,
            codeCacheStats: [
              { round: 1, phase: "prewarm", entries: 0, hydratedEntries: 0 },
              { round: 1, phase: "live", hits: 100, misses: 2000, stores: 2000, totalCompileMs: 1200.0, lazyMaterializations: 0, hydratedEntries: 0 },
              { round: 1, phase: "post-round", entries: 2000, hydratedEntries: 2000 },
            ],
          },
          {
            round: 2,
            nonBgCount: 36323,
            codeCacheStats: [
              { round: 2, phase: "prewarm", entries: 2000, hydratedEntries: 2000 },
              { round: 2, phase: "live", hits: 1900, misses: 100, stores: 100, totalCompileMs: 80.0, lazyMaterializations: 1900, hydratedEntries: 2000 },
              { round: 2, phase: "live", hits: 500, misses: 10, stores: 10, totalCompileMs: 12.0, lazyMaterializations: 500, hydratedEntries: 2000 },
              { round: 2, phase: "post-round", entries: 2110, hydratedEntries: 2110 },
            ],
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, jsonPath, "--out-json", outJson, "--markdown-out", outMd, "--include-round-details"],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(outJson, "utf8"));
    const byRound = agg.rows[0].code_cache_by_round;
    assert.equal(byRound.round1.hits, 100);
    assert.equal(byRound.round1.misses, 2000);
    assert.equal(byRound.round1.totalCompileMs, 1200);
    assert.equal(byRound.round2.hits, 2400);
    assert.equal(byRound.round2.misses, 110);
    assert.equal(byRound.round2.totalCompileMs, 92);
    assert.equal(byRound.round2.lazyMaterializations, 2400);
    assert.equal(byRound.round2.hydratedEntries, 2000);
    const md = fs.readFileSync(outMd, "utf8");
    assert.match(md, /r1_vs_r2_cc \(compile\/hits\/lazy\/hyd\)/);
    assert.match(md, /1200->92ms\/100->2400h\/lm=2400\/hyd=2000/);
    assert.match(md, /2400\/110\/110\/2110/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts and renders startup_split timing and badge", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-startup-split-"));
  try {
    const spJson = path.join(dir, "startup-split.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      spJson,
      JSON.stringify({
        mode: "accept",
        profile: "startup-split",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        startup_split: { ok: true, noop_ms: 17400, win_ms: 33800, win_overhead_ms: 16400 },
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, spJson, "--markdown-out", mdOut, "--out-json", jsonOut], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].startup_split.noop_ms, 17400);
    assert.equal(agg.rows[0].startup_split.win_ms, 33800);
    assert.equal(agg.rows[0].startup_split.win_overhead_ms, 16400);
    const byCat = Object.fromEntries(agg.category_dashboard.map((c) => [c.category, c]));
    assert.ok(byCat["Startup Split"]);
    assert.equal(byCat["Startup Split"].passed, 1);
    assert.ok(agg.profile_badges.some((b) => JSON.stringify(b).includes("startup-split:PASS(noop=17400ms/win=33800ms/ovh=16400ms)")));
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| startup_split \(noop\/win\/ovh\) \| ok \|/);
    assert.match(md, /\| noop=17400ms\/win=33800ms\/ovh=16400ms \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py renders swap_used_mib_delta and host_hydrate (req/idb/sh/rows/ms) column", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-host-hydrate-"));
  try {
    const jsonPath = path.join(dir, "w178a.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 18,
        host_mem: { peak_chrome_rss_mib: 6200.0, chrome_rss_mib_delta: 2200.0, peak_swap_used_mib: 17691.0, swap_used_mib_delta: 17591.0 },
        codeCacheStats: { hits: 1000, misses: 200, stores: 200, entries: 1200 },
        code_cache_by_round: {
          round2: {
            hits: 1000,
            misses: 200,
            totalCompileMs: 85.0,
            lazyMaterializations: 1000,
            hydratedEntries: 24576,
            hostHydrateStats: { requests: 90, idbReads: 1, sharedHits: 89, lastRowCount: 24576, lastHydrateMs: 1850.0 },
          },
        },
        rounds: [{ round: 1, nonBgCount: 36323 }, { round: 2, nonBgCount: 36323 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].host_mem.swap_used_mib_delta, 17591.0);
    assert.equal(agg.rows[0].hostHydrateStats.requests, 90);
    assert.equal(agg.rows[0].hostHydrateStats.lastRowCount, 24576);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| host_mem \(rss\/swap\) \| host_hydrate \(req\/idb\/sh\/rows\/ms\) \| ok \|/);
    assert.match(md, /\| 6200\(\+2200\)\/17691\(\+17591\) MiB \| 90\/1\/89\/24576r\/1850ms \| PASS \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts hostHydrateStats from list-form codeCacheStats", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-cc-list-hh-"));
  try {
    const jsonPath = path.join(dir, "w178a-like.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        codeCacheStats: [
          { round: 1, phase: "live", hits: 100, misses: 200, totalCompileMs: 500.0 },
          {
            round: 1,
            phase: "post-round",
            entries: 24630,
            hydratedEntries: 24630,
            hostHydrateStats: { requests: 90, idbReads: 18, sharedHits: 72, lastRowCount: 24630, lastHydrateMs: 2002.9 },
          },
        ],
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].hostHydrateStats.requests, 90);
    assert.equal(agg.rows[0].hostHydrateStats.lastRowCount, 24630);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| 90\/18\/72\/24630r\/2003ms \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py warns on single-round hostHydrateStats.requests > 0 with live hydratedEntries == 0", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-hydrate-reg-"));
  try {
    const jsonPath = path.join(dir, "w180a-reg.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        codeCacheStats: [
          { round: 1, phase: "live", hits: 108, misses: 9940, entries: 10048, hydratedEntries: 0, hydratedMs: 0 },
          {
            round: 1,
            phase: "post-round",
            entries: 24576,
            hydratedEntries: 0,
            hostHydrateStats: { requests: 21, idbReads: 16, sharedHits: 5, lastRowCount: 24576, lastHydrateMs: 2291.0 },
          },
        ],
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], { encoding: "utf8" });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].code_cache_warning.hydration_timeout, true);
    assert.equal(agg.warnings.length, 1);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /## Warnings/);
    assert.match(md, /warm-cache hydration regression/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py warns when input-probe sees INPUT_PROBE_READY without CDP dispatch or events=0", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-input-stall-"));
  try {
    const stallPath = path.join(dir, "w183a-input.summary.json");
    const nonInputPath = path.join(dir, "w182a-wow64.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      stallPath,
      JSON.stringify({
        mode: "accept",
        profile: "input-probe",
        ok: false,
        app_exit: 3,
        rounds_count: 1,
        gpu_presents: 0,
        input_status: "state=ready rings=40 events=0 keys=0 mouse=0",
        input_summary: { rings: 40, events: 0, keys: 0, mouse: 0 },
        rounds: [
          {
            round: 1,
            app_exit: 3,
            gpu_presents: 0,
            console_tail: "Round 1: [APP] INPUT_PROBE_READY\nRound 1: [APP] INPUT_PROBE_FAIL=timeout",
          },
        ],
      }),
      "utf8",
    );
    fs.writeFileSync(
      nonInputPath,
      JSON.stringify({
        mode: "accept",
        profile: "wow64-probe",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        input_status: "state=ready rings=40 events=0 keys=0 mouse=0",
        input_summary: { rings: 40, events: 0, keys: 0, mouse: 0 },
        rounds: [{ round: 1, app_exit: 1, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, stallPath, nonInputPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const inputRow = agg.rows.find((r) => r.profile === "input-probe");
    const wow64Row = agg.rows.find((r) => r.profile === "wow64-probe");
    assert.equal(inputRow.input_probe_warning.input_probe_stall, true);
    assert.equal(inputRow.input_probe_warning.ready_seen, true);
    assert.equal(inputRow.input_probe_warning.cdp_dispatched, false);
    assert.equal(inputRow.input_probe_warning.events, 0);
    assert.equal(wow64Row.input_probe_warning, undefined);
    assert.equal(agg.warnings.length, 1);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /## Warnings/);
    assert.match(md, /input-probe stall: ready_seen=True, cdp_dispatched=False, events=0/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py computes max_hit_rate, max_lazy_materializations, and retained_bytes_mib", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-cc-peaks-"));
  try {
    const jsonPath = path.join(dir, "w184a-cc.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 10,
        codeCacheStats: [
          { round: 1, phase: "live", hits: 100, misses: 50, hitRate: 0.6667, lazyMaterializations: 120, retainedBytes: 75 * 1024 * 1024 },
          { round: 1, phase: "live", hits: 9456, misses: 544, hitRate: 0.9456, lazyMaterializations: 8948, retainedBytes: 158 * 1024 * 1024 },
        ],
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 10 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.max_hit_rate, 0.9456);
    assert.equal(row.max_lazy_materializations, 8948);
    assert.equal(row.retained_bytes_mib, 158.0);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /cc_peaks \(hit\/lazy\/ret\)/);
    assert.match(md, /hit=94\.56%\/lm=8948\/ret=158\.00MiB/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts host_hydrate idbReads, ttlEvictions, and packedRebuilds", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-hh-ttl-"));
  try {
    const jsonPath = path.join(dir, "w186a-hh.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 9,
        codeCacheStats: [
          {
            round: 1,
            phase: "live",
            hits: 4819015,
            misses: 9994,
            entries: 24577,
            hydratedEntries: 24577,
            hostHydrateStats: {
              requests: 23,
              idbReads: 13,
              sharedHits: 10,
              ttlEvictions: 13,
              packedRebuilds: 9,
              lastRowCount: 24576,
              lastHydrateMs: 2127.2,
            },
          },
        ],
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 9 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.host_hydrate_idb_reads, 13);
    assert.equal(row.host_hydrate_ttl_evictions, 13);
    assert.equal(row.host_hydrate_packed_rebuilds, 9);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| 23\/13\/10\/24576r\/2127ms\/ttl=13\/reb=9 \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts x_errors (X Error / BadWindow) into JSON, Failures, and Warnings", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-xerr-"));
  try {
    const jsonPath = path.join(dir, "w187a-xerr.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "input-probe",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        failures: ["round 1: app_exit is 1, expected 0"],
        rounds: [
          {
            round: 1,
            app_exit: 1,
            gpu_presents: 0,
            console_tail: [
              "Round 1: [APP] X Error of failed request:  BadWindow (invalid Window parameter)",
              "Round 1: [APP]   Major opcode of failed request:  1 (X_CreateWindow)",
              "Round 1: [APP]   Resource id in failed request:  0x400006",
            ].join("\n"),
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.x_errors.length, 1);
    assert.equal(row.x_errors[0].error, "BadWindow (invalid Window parameter)");
    assert.equal(row.x_errors[0].major_opcode, "1 (X_CreateWindow)");
    assert.equal(row.x_errors[0].resource_id, "0x400006");
    assert.equal(row.x_error_warning.bad_window, true);
    assert.ok(agg.warnings.some((w) => w.includes("X Error detected: count=1, first=BadWindow")));
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /x_error: `BadWindow \(invalid Window parameter\)` \(opcode=`1 \(X_CreateWindow\)`, resource=`0x400006`\)/);
    assert.match(md, /## Warnings/);
    assert.match(md, /X Error detected: count=1, first=BadWindow/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py parses x_errors with escaped \\n in failures", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-xerr-esc-"));
  try {
    const jsonPath = path.join(dir, "w189a-xerr.summary.json");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "input-probe",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        failures: [
          "result is 'FAIL: X Error of failed request:  BadWindow (invalid Window parameter)\\n[APP]   Major opcode of failed request:  1 (X_CreateWindow)\\n[APP]   Resource id in failed request:  0x400006\\nDXVK_APP_EXIT=1'",
        ],
        rounds: [{ round: 1, app_exit: 1, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.x_errors.length, 1);
    assert.equal(row.x_errors[0].error, "BadWindow (invalid Window parameter)");
    assert.equal(row.x_errors[0].major_opcode, "1 (X_CreateWindow)");
    assert.equal(row.x_errors[0].resource_id, "0x400006");
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts [fex-jit-trap] into jit_traps, Failures, and Warnings", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-jit-trap-"));
  try {
    const jsonPath = path.join(dir, "w192-jit-trap.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "input-probe",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        failures: [
          "round 1: [fex-jit-trap] firstSlot=1024 ord=6 funcs=12 frame=0x7ffffffedbc8 err=memory access out of bounds\\nDXVK_APP_EXIT=1",
        ],
        rounds: [{ round: 1, app_exit: 1, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.jit_traps.length, 1);
    assert.equal(row.jit_traps[0].first_slot, 1024);
    assert.equal(row.jit_traps[0].ord, 6);
    assert.equal(row.jit_traps[0].funcs, 12);
    assert.equal(row.jit_traps[0].frame, "0x7ffffffedbc8");
    assert.equal(row.jit_traps[0].err, "memory access out of bounds");
    assert.ok(agg.warnings.some((w) => w.includes("JIT trap detected: count=1, firstSlot=1024, ord=6")));
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /jit_trap: `firstSlot=1024 ord=6 funcs=12 frame=0x7ffffffedbc8 err=memory access out of bounds`/);
    assert.match(md, /## Warnings/);
    assert.match(md, /JIT trap detected: count=1, firstSlot=1024, ord=6/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts gcStats, max_lazy_materialize_ms, and total_compile_ms", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-gc-stats-"));
  try {
    const jsonPath = path.join(dir, "w195-gc.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 9,
        codeCacheStats: [
          {
            round: 1,
            phase: "live",
            hits: 900,
            misses: 100,
            hitRate: 0.9,
            totalCompileMs: 400.5,
            lazyMaterializeMs: 120.25,
            retainedBytes: 64 * 1024 * 1024,
            gcStats: { nudges: 2, uncollected: 15, idleModuleDrops: 8 },
          },
          {
            round: 1,
            phase: "live",
            hits: 950,
            misses: 50,
            hitRate: 0.95,
            totalCompileMs: 150.25,
            lazyMaterializeMs: 310.5,
            retainedBytes: 80 * 1024 * 1024,
            gcStats: { nudges: 4, uncollected: 22, idleModuleDrops: 12 },
          },
        ],
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 9 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.max_lazy_materialize_ms, 310.5);
    assert.equal(row.total_compile_ms, 550.75);
    assert.deepEqual(row.gc_stats, { nudges: 4, uncollected: 22, idleModuleDrops: 12 });
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /hit=95\.00%\/ret=80\.00MiB\/gc=4\/22\/12/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py extracts hostHydrateStats sharedHits, compiledModuleShares, and compiledModuleFallbacks", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-mod-share-"));
  try {
    const jsonPath = path.join(dir, "w197-mod-share.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      jsonPath,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 9,
        codeCacheStats: [
          {
            round: 1,
            phase: "live",
            hits: 4800000,
            misses: 1000,
            entries: 24576,
            hydratedEntries: 24576,
            hostHydrateStats: {
              requests: 23,
              idbReads: 1,
              sharedHits: 22,
              ttlEvictions: 0,
              packedRebuilds: 1,
              compiledModuleShares: 1200,
              compiledModuleFallbacks: 2,
              precompiledModules: 256,
              precompileMs: 189.5,
              lastRowCount: 24576,
              lastHydrateMs: 450.0,
            },
          },
        ],
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 9 }],
      }),
      "utf8",
    );
    const res = spawnSync("python3", [SUMMARIZE_PY, jsonPath, "--markdown-out", mdOut, "--out-json", jsonOut], {
      encoding: "utf8",
    });
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.host_hydrate_shared_hits, 22);
    assert.equal(row.host_hydrate_packed_rebuilds, 1);
    assert.equal(row.host_hydrate_compiled_module_shares, 1200);
    assert.equal(row.host_hydrate_compiled_module_fallbacks, 2);
    assert.equal(row.host_hydrate_precompiled_modules, 256);
    assert.equal(row.host_hydrate_precompile_ms, 189.5);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| 23\/1\/22\/24576r\/450ms\/ttl=0\/reb=1\/mod=1200\/2\/pre=256\/preMs=189\.5 \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py --baseline-summary compares peak_chrome_rss_mib and swap_used_mib_delta alongside explorer_s/app_s", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-baseline-mem-"));
  try {
    const baselineAgg = path.join(dir, "baseline-agg.json");
    fs.writeFileSync(
      baselineAgg,
      JSON.stringify({
        rows: [
          {
            profile: "d3d11-scene",
            timing: { xwayland_s: 1.0, explorer_s: 20.0, app_s: 100.0 },
            host_mem: { peak_chrome_rss_mib: 6200.0, swap_used_mib_delta: 500.0 },
          },
        ],
      }),
      "utf8",
    );
    const curSummary = path.join(dir, "d3d11-scene.summary.json");
    fs.writeFileSync(
      curSummary,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 8,
        timing: { xwayland_s: 0.5, explorer_s: 5.0, app_s: 25.0 },
        host_mem: { peak_chrome_rss_mib: 4100.0, swap_used_mib_delta: 100.0 },
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 8 }],
      }),
      "utf8",
    );
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, curSummary, "--baseline-summary", baselineAgg, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const bc = agg.baseline_comparison[0];
    assert.equal(bc.explorer_speedup, 4.0);
    assert.equal(bc.app_speedup, 4.0);
    assert.equal(bc.baseline_peak_chrome_rss_mib, 6200.0);
    assert.equal(bc.peak_chrome_rss_mib, 4100.0);
    assert.equal(bc.peak_chrome_rss_mib_delta, -2100.0);
    assert.equal(bc.baseline_swap_used_mib_delta, 500.0);
    assert.equal(bc.swap_used_mib_delta, 100.0);
    assert.equal(bc.swap_used_mib_delta_change, -400.0);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| peak_chrome_rss_mib \| swap_used_mib_delta \|/);
    assert.match(md, /\| 6200\.0->4100\.0 \(-2100\.0\) \| 500\.0->100\.0 \(-400\.0\) \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py surfaces wine_errors count and first error line for failed runs", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-wine-err-"));
  try {
    const failJson = path.join(dir, "wow64-fail.summary.json");
    const passJson = path.join(dir, "audio-pass.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      failJson,
      JSON.stringify({
        mode: "accept",
        profile: "wow64-probe",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        failures: ["missing required marker: WOW64_CONSOLE_PROBE_OK"],
        rounds: [
          {
            round: 1,
            app_exit: 1,
            gpu_presents: 0,
            wine_errors: [
              "ShellExecuteEx failed: File not found.",
              "0024:err:module:import_dll Library missing.dll",
            ],
          },
        ],
      }),
      "utf8",
    );
    fs.writeFileSync(
      passJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, failJson, passJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const failRow = agg.rows.find((r) => r.profile === "wow64-probe");
    assert.equal(failRow.wine_error_count, 2);
    assert.equal(failRow.first_wine_error, "ShellExecuteEx failed: File not found.");
    assert.deepEqual(failRow.wine_errors, [
      "ShellExecuteEx failed: File not found.",
      "0024:err:module:import_dll Library missing.dll",
    ]);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| wine_errors \| ok \|/);
    assert.match(md, /\| 2: ShellExecuteEx failed: File not found\. \| FAIL \|/);
    assert.match(md, /wine_errors \(2\): first=`ShellExecuteEx failed: File not found\.`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py surfaces wasm_errors count and first error line for failed runs", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-wasm-err-"));
  try {
    const failJson = path.join(dir, "d3d11-fail.summary.json");
    const passJson = path.join(dir, "audio-pass.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      failJson,
      JSON.stringify({
        mode: "accept",
        profile: "d3d11-scene",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        failures: ["page_errors must be empty"],
        rounds: [
          {
            round: 1,
            app_exit: 1,
            gpu_presents: 0,
            wasm_errors: [
              "error running user module: RuntimeError: unreachable",
              "[fex-code-arena] publish failed: CompileError bad signature",
            ],
          },
        ],
      }),
      "utf8",
    );
    fs.writeFileSync(
      passJson,
      JSON.stringify({
        mode: "accept",
        profile: "audio-probe",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 0,
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, failJson, passJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const failRow = agg.rows.find((r) => r.profile === "d3d11-scene");
    assert.equal(failRow.wasm_error_count, 2);
    assert.equal(failRow.first_wasm_error, "error running user module: RuntimeError: unreachable");
    assert.deepEqual(failRow.wasm_errors, [
      "error running user module: RuntimeError: unreachable",
      "[fex-code-arena] publish failed: CompileError bad signature",
    ]);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| wasm_errors \| ok \|/);
    assert.match(md, /\| 2: error running user module: RuntimeError: unreachable \| FAIL \|/);
    assert.match(md, /wasm_errors \(2\): first=`error running user module: RuntimeError: unreachable`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py preserves wow64_probe mode fallback and compile_fail_count badge", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-wow64-modes-"));
  try {
    const pJson = path.join(dir, "wow64-d3d11-draw.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      pJson,
      JSON.stringify({
        mode: "accept",
        profile: "wow64-probe",
        ok: false,
        app_exit: 1,
        rounds_count: 1,
        gpu_presents: 0,
        wow64_probe: {
          mode: "d3d11-draw",
          probe_ok: false,
          d3d11_draw_ok: false,
          compile_fail_count: 3,
          compile_fails: ["tid=1 rip=0x100"],
        },
        rounds: [{ round: 1, app_exit: 1, gpu_presents: 0 }],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, pJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows.find((r) => r.profile === "wow64-probe");
    assert.equal(row.wow64_mode, "d3d11-draw");
    assert.equal(row.wow64_probe.compile_fail_count, 3);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /`wow64-probe:FAIL\(mode=d3d11-draw,cf=3\)`/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py surfaces packed_rebuilds, wineserver_ready_ms, and explorer_stages intervals", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-w318-"));
  try {
    const pJson = path.join(dir, "w318.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      pJson,
      JSON.stringify({
        mode: "accept",
        profile: "startup-split",
        ok: true,
        app_exit: 0,
        rounds_count: 1,
        gpu_presents: 1,
        wineserver_mode: "wasm64",
        wineserver_ready_ms: 420,
        codeCacheSummary: { packedRebuilds: 2, hits: 10, misses: 1 },
        explorer_stages: {
          round1: {
            launch: 5,
            first_trace: 45005,
            desktop_create: 45015,
            display_settings: 94015,
            ready: 110000,
          },
        },
        rounds: [{ round: 1, app_exit: 0, gpu_presents: 1 }],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, pJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.packed_rebuilds, 2);
    assert.equal(row.wineserver_ready_ms, 420);
    assert.deepEqual(row.explorer_stage_intervals, {
      launch_to_first_trace_ms: 45000,
      desktop_to_display_ms: 49000,
      desktop_to_ready_ms: 64985,
    });
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /wasm64\/420ms/);
    assert.match(md, /\| packed_rebuilds \|/);
    assert.match(md, /explorer_stages \(l->ft\/dc->ds\)/);
    assert.match(md, /45000ms\/49000ms/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py surfaces r2_chrome_rss_mib alongside peak_chrome_rss_mib and Wave 318 telemetry", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-sum-w322-"));
  try {
    const pJson = path.join(dir, "w322.summary.json");
    const mdOut = path.join(dir, "agg.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      pJson,
      JSON.stringify({
        mode: "accept",
        profile: "startup-split",
        ok: true,
        app_exit: 0,
        rounds_count: 2,
        gpu_presents: 2,
        wineserver_mode: "wasm64",
        wineserver_ready_ms: 480,
        host_mem: {
          peak_chrome_rss_mib: 2608.4,
          peak_swap_used_mib: 0.0,
          after: { chrome_rss_mib: 2410.2 },
        },
        codeCacheSummary: { packedRebuilds: 1, hits: 100, misses: 2 },
        explorer_stages: {
          round1: { launch: 10, first_trace: 45010, desktop_create: 45020, display_settings: 93020, ready: 105000 },
        },
        rounds: [
          { round: 1, app_exit: 0, gpu_presents: 1 },
          { round: 2, app_exit: 0, gpu_presents: 1 },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, pJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    const row = agg.rows[0];
    assert.equal(row.peak_chrome_rss_mib, 2608.4);
    assert.equal(row.r2_chrome_rss_mib, 2410.2);
    assert.equal(row.packed_rebuilds, 1);
    assert.equal(row.wineserver_ready_ms, 480);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /2608\/0 MiB \(r2=2410\)/);
    assert.match(md, /wasm64\/480ms/);
    assert.match(md, /45000ms\/48000ms/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("summarize-acceptance-runs.py aggregates r2_chrome_rss_mib from rounds[].host_mem without altering Host Mem cell", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-sum-r2rounds-"));
  try {
    const pJson = path.join(dir, "summary.json");
    const mdOut = path.join(dir, "report.md");
    const jsonOut = path.join(dir, "agg.json");
    fs.writeFileSync(
      pJson,
      JSON.stringify({
        profile: "d3d11-minigame",
        status: "passed",
        rounds: [
          {
            round: 1,
            app_exit: 0,
            host_mem: { peak_chrome_rss_mib: 2200.0, peak_swap_used_mib: 0.0 },
          },
          {
            round: 2,
            app_exit: 0,
            host_mem: { chrome_rss_mib: 2050.0, peak_chrome_rss_mib: 2100.0, peak_swap_used_mib: 0.0 },
          },
        ],
      }),
      "utf8",
    );
    const res = spawnSync(
      "python3",
      [SUMMARIZE_PY, pJson, "--markdown-out", mdOut, "--out-json", jsonOut],
      { encoding: "utf8" },
    );
    assert.equal(res.status, 0, res.stderr);
    const agg = JSON.parse(fs.readFileSync(jsonOut, "utf8"));
    assert.equal(agg.rows[0].peak_chrome_rss_mib, 2200.0);
    assert.equal(agg.rows[0].r2_chrome_rss_mib, 2050.0);
    const md = fs.readFileSync(mdOut, "utf8");
    assert.match(md, /\| 2200\(-100\)\/0\(\+0\) MiB \|/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
