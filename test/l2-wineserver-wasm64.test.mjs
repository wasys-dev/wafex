// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const SCRIPT_PATH = path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py");

function setupFakeSdk(tmpDir, { missingHeader = null } = {}) {
  const sdkRoot = path.join(tmpDir, "sdk");
  const binDir = path.join(sdkRoot, "bin");
  const incSys = path.join(sdkRoot, "sysroot/usr/include/sys");
  fs.mkdirSync(binDir, { recursive: true });
  fs.mkdirSync(incSys, { recursive: true });
  const ccPath = path.join(binDir, "wasm-linux-dlopen-cc");
  fs.writeFileSync(ccPath, "#!/bin/sh\nexit 0\n");
  fs.chmodSync(ccPath, 0o755);
  for (const h of ["epoll.h", "eventfd.h", "signalfd.h"]) {
    if (h !== missingHeader) {
      fs.writeFileSync(path.join(incSys, h), `/* ${h} */\n`);
    }
  }
  if (missingHeader !== "socket.h") {
    fs.writeFileSync(path.join(incSys, "socket.h"), "#define SCM_RIGHTS 1\n");
  }
  return sdkRoot;
}

function setupFakeWineSrc(tmpDir, { wineserverPayload = "\\000asm\\001\\000\\000\\000" } = {}) {
  const wineSrc = path.join(tmpDir, "wine-src");
  fs.mkdirSync(path.join(wineSrc, "include"), { recursive: true });
  fs.writeFileSync(
    path.join(wineSrc, "include/winnt.h"),
    `#if defined(__x86_64__) || defined(__i386__)
    for (;;) __asm__ __volatile__("int $0x29");
#endif
#if defined(__x86_64__) && !defined(__arm64ec__)
    unsigned char ret;
    __asm__ __volatile__("lock cmpxchg16b");
#endif
`,
  );
  const configurePath = path.join(wineSrc, "configure");
  fs.writeFileSync(
    configurePath,
    `#!/bin/sh
echo "$*" >> configure_args.log
mkdir -p server
cat > Makefile << 'EOF'
__tooldeps__:
\ttouch tools_ready
EOF
cat > server/Makefile << 'EOF'
wineserver:
\tprintf '${wineserverPayload}' > wineserver
EOF
`,
  );
  fs.chmodSync(configurePath, 0o755);
  return wineSrc;
}

test("build-l2-wineserver-wasm64.py generates out-of-tree wasm64 compat header and winnt.h overlay", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-l2-wineserver-test-"));
  try {
    const sdkRoot = setupFakeSdk(tmpDir);
    const wineSrc = setupFakeWineSrc(tmpDir);

    const buildDir = path.join(tmpDir, "build");
    const outJson = path.join(tmpDir, "report.json");
    execFileSync(
      "python3",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--wine-source",
        wineSrc,
        "--build-dir",
        buildDir,
        "--output-json",
        outJson,
      ],
      { encoding: "utf8" },
    );

    const report = JSON.parse(fs.readFileSync(outJson, "utf8"));
    assert.equal(report.buildSucceeded, true);
    assert.equal(report.wasmMagicValid, true);
    assert.equal(report.stages.hostTools.status, "ok");
    assert.equal(report.stages.wasm64Server.status, "ok");
    assert.equal(report.wineserverBinary, path.join(buildDir, "wasm64-server/server/wineserver"));
    assert.match(report.fileOutput, /WebAssembly/i);

    const compatHeader = fs.readFileSync(path.join(buildDir, "wasm64-server-compat.h"), "utf8");
    assert.match(compatHeader, /u_debugreg\[8\]/);
    assert.match(compatHeader, /fork\(void\)/);
    assert.match(compatHeader, /fex_wasm64_sync_user_shared_data\(timeout != 0\)/);
    assert.match(compatHeader, /4000000ULL/);
    assert.match(compatHeader, /16000000ULL/);

    const winntOverlay = fs.readFileSync(path.join(buildDir, "wasm64-server/include/winnt.h"), "utf8");
    assert.match(winntOverlay, /defined\(__wasm__\)/);
    assert.match(winntOverlay, /__builtin_trap\(\)/);

    const stage2Args = fs.readFileSync(path.join(buildDir, "wasm64-server/configure_args.log"), "utf8");
    assert.match(stage2Args, /wasm64-server-compat\.h/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-l2-wineserver-wasm64.py --dry-run validates SDK headers without running configure", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-l2-wineserver-dry-"));
  try {
    const sdkOk = setupFakeSdk(path.join(tmpDir, "ok"));
    const wineSrc = setupFakeWineSrc(tmpDir);
    const buildDir = path.join(tmpDir, "build");
    const outOk = path.join(tmpDir, "dry-ok.json");

    execFileSync(
      "python3",
      [
        SCRIPT_PATH,
        "--dry-run",
        "--sdk-root",
        sdkOk,
        "--wine-source",
        wineSrc,
        "--build-dir",
        buildDir,
        "--output-json",
        outOk,
      ],
      { encoding: "utf8" },
    );
    const reportOk = JSON.parse(fs.readFileSync(outOk, "utf8"));
    assert.equal(reportOk.dryRun, true);
    assert.equal(reportOk.ready, true);
    assert.equal(fs.existsSync(path.join(buildDir, "wasm64-server/configure_args.log")), false);

    const sdkBad = setupFakeSdk(path.join(tmpDir, "bad"), { missingHeader: "epoll.h" });
    const outBad = path.join(tmpDir, "dry-bad.json");
    const res = spawnSync(
      "python3",
      [
        SCRIPT_PATH,
        "--dry-run",
        "--sdk-root",
        sdkBad,
        "--wine-source",
        wineSrc,
        "--build-dir",
        buildDir,
        "--output-json",
        outBad,
      ],
      { encoding: "utf8" },
    );
    assert.notEqual(res.status, 0);
    const reportBad = JSON.parse(fs.readFileSync(outBad, "utf8"));
    assert.equal(reportBad.ready, false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-l2-wineserver-wasm64.py rejects unsafe in-repo --build-dir", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-l2-wineserver-unsafe-"));
  try {
    const sdkRoot = setupFakeSdk(tmpDir);
    const wineSrc = setupFakeWineSrc(tmpDir);
    const unsafeBuildDir = path.join(REPO_ROOT, "unsafe-build-dir-test");
    const res = spawnSync(
      "python3",
      [
        SCRIPT_PATH,
        "--dry-run",
        "--sdk-root",
        sdkRoot,
        "--wine-source",
        wineSrc,
        "--build-dir",
        unsafeBuildDir,
      ],
      { encoding: "utf8" },
    );
    assert.notEqual(res.status, 0);
    assert.match(res.stderr, /must be under \.swarm-tmp\/ or outside the repository/i);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-l2-wineserver-wasm64.py fails when wineserver is not a valid WebAssembly v1 binary", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-l2-wineserver-badmagic-"));
  try {
    const sdkRoot = setupFakeSdk(tmpDir);
    const wineSrc = setupFakeWineSrc(tmpDir, { wineserverPayload: "\\177ELF\\002\\001\\001\\000" });
    const buildDir = path.join(tmpDir, "build");
    const outJson = path.join(tmpDir, "report.json");
    const res = spawnSync(
      "python3",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--wine-source",
        wineSrc,
        "--build-dir",
        buildDir,
        "--output-json",
        outJson,
      ],
      { encoding: "utf8" },
    );
    assert.notEqual(res.status, 0);
    const report = JSON.parse(fs.readFileSync(outJson, "utf8"));
    assert.equal(report.buildSucceeded, false);
    assert.equal(report.wasmMagicValid, false);
    assert.match(report.errorTail, /not a valid WebAssembly v1 binary/i);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
