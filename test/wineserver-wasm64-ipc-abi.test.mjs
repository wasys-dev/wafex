import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { execFileSync } from "node:child_process";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const SCRIPT_PATH = path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py");

test("build-l2-wineserver-wasm64.py enforces unpacked 16-byte epoll_event and LP64 SCM_RIGHTS ABI in compat header and report", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w139-ws-abi-"));
  try {
    const sdkRoot = path.join(tmpDir, "sdk");
    const incDir = path.join(sdkRoot, "include/sys");
    fs.mkdirSync(path.join(sdkRoot, "bin"), { recursive: true });
    fs.mkdirSync(incDir, { recursive: true });
    fs.writeFileSync(path.join(sdkRoot, "bin/wasm-linux-dlopen-cc"), "#!/bin/sh\nexit 0\n", { mode: 0o755 });
    for (const hdr of ["epoll.h", "eventfd.h", "signalfd.h", "socket.h"]) {
      fs.writeFileSync(path.join(incDir, hdr), hdr === "socket.h" ? "#define SCM_RIGHTS 1\n" : "/* ok */\n");
    }

    const dryJson = JSON.parse(
      execFileSync("python3", [SCRIPT_PATH, "--sdk-root", sdkRoot, "--dry-run"], { encoding: "utf8" }),
    );
    assert.deepEqual(dryJson.ipcAbiContract, {
      epollEventBytes: 16,
      epollEventDataOffset: 8,
      msghdrBytes: 56,
      cmsghdrBytes: 16,
      scmRightsCmsgLenInt: 20,
      scmRightsCmsgSpaceInt: 24,
    });

    const compatCheck = execFileSync(
      "python3",
      [
        "-c",
        [
          "import importlib.util, pathlib, tempfile",
          `spec = importlib.util.spec_from_file_location('b', ${JSON.stringify(SCRIPT_PATH)})`,
          "mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)",
          "with tempfile.TemporaryDirectory() as td:",
          "  p = pathlib.Path(td)",
          "  hdr = mod.prepare_wasm64_server_overlay(p / 'wine', p, p / 'out')",
          "  print(hdr.read_text())",
        ].join("\n"),
      ],
      { encoding: "utf8" },
    );
    assert.match(compatCheck, /sizeof\(struct epoll_event\) == 16/);
    assert.match(compatCheck, /offsetof\(struct epoll_event, data\) == 8/);
    assert.match(compatCheck, /sizeof\(struct msghdr\) == 56/);
    assert.match(compatCheck, /sizeof\(struct cmsghdr\) == 16/);
    assert.match(compatCheck, /CMSG_LEN\(sizeof\(int\)\) == 20/);
    assert.match(compatCheck, /CMSG_SPACE\(sizeof\(int\)\) == 24/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
