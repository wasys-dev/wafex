// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const SCRIPT_PATH = path.join(REPO_ROOT, "scripts", "build-l2-wineserver-wasm64.py");

test("patch_wineserver_process_sigkill patches overlay server/process.c to 30s and rewrites Makefile without mutating wine_src", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "wineserver-sigkill-"));
  const wineSrc = path.join(dir, "wine-src");
  const wasmServerDir = path.join(dir, "wasm64-server");
  const srcServerDir = path.join(wineSrc, "server");
  fs.mkdirSync(srcServerDir, { recursive: true });
  fs.mkdirSync(wasmServerDir, { recursive: true });

  const origProcessC = `/* callback for process sigkill timeout */
static void process_sigkill( void *private )
{
    struct process *process = private;
    int signal = 0;

    process->sigkill_delay *= 2;
    if (process->sigkill_delay >= TICKS_PER_SEC / 2)
        signal = SIGKILL;

    if (!kill( process->unix_pid, signal ) && !signal)
        process->sigkill_timeout = add_timeout_user( -process->sigkill_delay, process_sigkill, process );
    else
    {
        process->sigkill_delay = TICKS_PER_SEC / 64;
        process->sigkill_timeout = NULL;
        process_died( process );
    }
}
`;
  const srcProcessPath = path.join(srcServerDir, "process.c");
  fs.writeFileSync(srcProcessPath, origProcessC, "utf8");

  const makefilePath = path.join(wasmServerDir, "Makefile");
  const origMakefile = [
    `server/process.o: ${srcProcessPath}`,
    `\t$(CC) -c -o $@ ${srcProcessPath} \\`,
    `  -Iserver $(CFLAGS)`,
    `server/process.o: include/config.h`,
  ].join("\n");
  fs.writeFileSync(makefilePath, origMakefile, "utf8");

  const pyCode = `
import importlib.util
from pathlib import Path
spec = importlib.util.spec_from_file_location("b", ${JSON.stringify(SCRIPT_PATH)})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
ok = mod.patch_wineserver_process_sigkill(Path(${JSON.stringify(wineSrc)}), Path(${JSON.stringify(wasmServerDir)}), Path(${JSON.stringify(makefilePath)}))
assert ok is True
`;
  try {
    execFileSync("python3", ["-c", pyCode], { stdio: "pipe" });

    // wine_src must remain untouched
    assert.equal(fs.readFileSync(srcProcessPath, "utf8"), origProcessC);

    const dstProcessC = fs.readFileSync(path.join(wasmServerDir, "server", "process.c"), "utf8");
    assert.match(dstProcessC, /\(timeout_t\)TICKS_PER_SEC \* 30/);
    assert.match(dstProcessC, /process->sigkill_delay \+= TICKS_PER_SEC \/ 2;/);
    assert.match(dstProcessC, /timeout_t step = process->sigkill_delay < TICKS_PER_SEC \/ 2 \? process->sigkill_delay : TICKS_PER_SEC \/ 2;/);
    assert.match(dstProcessC, /add_timeout_user\( -step, process_sigkill, process \)/);

    const patchedMk = fs.readFileSync(makefilePath, "utf8");
    assert.match(patchedMk, /^server\/process\.o: server\/process\.c$/m);
    assert.match(patchedMk, /^\t\$\(CC\) -c -o \$@ server\/process\.c \\$/m);
    assert.doesNotMatch(patchedMk, new RegExp(srcProcessPath.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
