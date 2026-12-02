// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const ACCEPTANCE_PY = path.join(REPO_ROOT, "scripts", "run-chrome-dxvk-acceptance.py");
const GUEST_RUNNER_C = path.join(REPO_ROOT, "scripts", "dxvk-guest-runner.c");
const RUNNER_HTML = path.join(REPO_ROOT, "test", "fex-browser-runner.html");

function runSelfTestEval(payload, extraArgs = []) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-accept-test-"));
  const jsonPath = path.join(dir, "eval.json");
  try {
    fs.writeFileSync(jsonPath, JSON.stringify(payload), "utf8");
    return spawnSync("python3", [ACCEPTANCE_PY, "--self-test-eval", jsonPath, ...extraArgs], {
      encoding: "utf8",
    });
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

function makePassingPayload() {
  return {
    result: "PASS",
    app_exit: 0,
    timed_out: false,
    stalled: false,
    console_text: [
      "DXVK_CREATEWIN_OK",
      "DXVK_D3D11_DEVICE_OK",
      "DXVK_D3D11_SWAPCHAIN_OK",
      "DXVK_PRESENT_FRAME0_OK",
      "DXVK_PRESENT_FRAMES_OK",
      "::vm-test::pass",
    ].join("\n"),
    gpu_status: "gpu: webgpu presents=3 draws=12",
    canvas_non_zero: 4096,
    page_errors: [],
  };
}

test("run-chrome-dxvk-acceptance.py --self-test-eval passes when all strict criteria are met", () => {
  const res = runSelfTestEval(makePassingPayload());
  assert.equal(res.status, 0, res.stderr);
  const summary = JSON.parse(res.stdout);
  assert.equal(summary.ok, true);
  assert.equal(summary.gpu_presents, 3);
});

test("run-chrome-dxvk-acceptance.py --self-test-eval rejects missing DXVK_PRESENT_FRAMES_OK, timeout, non-zero exit, gpu_presents==0, page_errors, and non-PASS", () => {
  // 1. Missing DXVK_PRESENT_FRAMES_OK
  const missingMarker = makePassingPayload();
  missingMarker.console_text = missingMarker.console_text.replace("DXVK_PRESENT_FRAMES_OK", "");
  assert.notEqual(runSelfTestEval(missingMarker).status, 0);

  // 2. Timeout
  const timedOut = makePassingPayload();
  timedOut.timed_out = true;
  assert.notEqual(runSelfTestEval(timedOut).status, 0);

  // 3. Non-zero app_exit
  const nonZeroExit = makePassingPayload();
  nonZeroExit.app_exit = 125;
  assert.notEqual(runSelfTestEval(nonZeroExit).status, 0);

  // 4. gpu_presents == 0
  const zeroPresents = makePassingPayload();
  zeroPresents.gpu_status = "gpu: webgpu presents=0 draws=0";
  assert.notEqual(runSelfTestEval(zeroPresents).status, 0);

  // 5. page_errors non-empty
  const withPageErr = makePassingPayload();
  withPageErr.page_errors = ["Uncaught ReferenceError: foo"];
  assert.notEqual(runSelfTestEval(withPageErr).status, 0);

  // 6. Did not wait for PASS (still RUNNING)
  const stillRunning = makePassingPayload();
  stillRunning.result = "RUNNING";
  assert.notEqual(runSelfTestEval(stillRunning).status, 0);

  // 7. canvas_non_zero == 0
  const blankCanvas = makePassingPayload();
  blankCanvas.canvas_non_zero = 0;
  assert.notEqual(runSelfTestEval(blankCanvas).status, 0);
});

test("dxvk-guest-runner.c compiles cleanly with gcc -static -O2 -Wall -Wextra", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-guest-runner-bin-"));
  const outBin = path.join(dir, "dxvk-guest-runner");
  try {
    execFileSync("gcc", ["-static", "-O2", "-Wall", "-Wextra", "-Werror", GUEST_RUNNER_C, "-o", outBin], {
      stdio: "pipe",
    });
    assert.ok(fs.existsSync(outBin));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("fex-browser-runner.html supports ?rounds=1|2 with default 2", () => {
  const html = fs.readFileSync(RUNNER_HTML, "utf8");
  assert.match(html, /params\.get\("rounds"\)\s*\?\?\s*"2"/);
  assert.match(html, /roundsArgument !== "1" && roundsArgument !== "2"/);
  assert.match(html, /if\s*\(rounds >= 2\)/);
});
