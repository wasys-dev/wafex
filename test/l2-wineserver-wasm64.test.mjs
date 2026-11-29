// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("build-l2-wineserver-wasm64.py generates out-of-tree wasm64 compat header and winnt.h overlay", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-l2-wineserver-test-"));
  try {
    const sdkRoot = path.join(tmpDir, "sdk");
    const binDir = path.join(sdkRoot, "bin");
    const incSys = path.join(sdkRoot, "sysroot/usr/include/sys");
    fs.mkdirSync(binDir, { recursive: true });
    fs.mkdirSync(incSys, { recursive: true });
    const ccPath = path.join(binDir, "wasm-linux-dlopen-cc");
    fs.writeFileSync(ccPath, "#!/bin/sh\nexit 0\n");
    fs.chmodSync(ccPath, 0o755);
    for (const h of ["epoll.h", "eventfd.h", "signalfd.h"]) {
      fs.writeFileSync(path.join(incSys, h), `/* ${h} */\n`);
    }
    fs.writeFileSync(path.join(incSys, "socket.h"), "#define SCM_RIGHTS 1\n");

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
\tprintf '\\000asm\\001\\000\\000\\000' > wineserver
EOF
`,
    );
    fs.chmodSync(configurePath, 0o755);

    const buildDir = path.join(tmpDir, "build");
    const outJson = path.join(tmpDir, "report.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py"),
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
    assert.equal(report.stages.hostTools.status, "ok");
    assert.equal(report.stages.wasm64Server.status, "ok");
    assert.equal(report.wineserverBinary, path.join(buildDir, "wasm64-server/server/wineserver"));
    assert.match(report.fileOutput, /WebAssembly/i);

    const compatHeader = fs.readFileSync(path.join(buildDir, "wasm64-server-compat.h"), "utf8");
    assert.match(compatHeader, /u_debugreg\[8\]/);
    assert.match(compatHeader, /fork\(void\)/);

    const winntOverlay = fs.readFileSync(path.join(buildDir, "wasm64-server/include/winnt.h"), "utf8");
    assert.match(winntOverlay, /defined\(__wasm__\)/);
    assert.match(winntOverlay, /__builtin_trap\(\)/);

    const stage2Args = fs.readFileSync(path.join(buildDir, "wasm64-server/configure_args.log"), "utf8");
    assert.match(stage2Args, /wasm64-server-compat\.h/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
