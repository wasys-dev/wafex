// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, "..");

const WEB_DEVICES_SRC = path.join(
  path.dirname(fileURLToPath(import.meta.resolve("@wasys-dev/web-devices/package.json"))),
  "src",
);

test("All @wasys-dev/web-devices {gpu,display,audio,wayland} .d.ts declarations match .js exports", async () => {
  const dirs = [
    "audio",
    "display",
    "gpu",
    "wayland",
  ];
  let checked = 0;
  for (const relDir of dirs) {
    const absDir = path.join(WEB_DEVICES_SRC, relDir);
    for (const file of fs.readdirSync(absDir)) {
      if (!file.endsWith(".d.ts")) continue;
      const base = file.slice(0, -5);
      const jsPath = path.join(absDir, `${base}.js`);
      const dtsPath = path.join(absDir, file);
      assert.ok(fs.existsSync(jsPath), `Missing .js for ${relDir}/${file}`);

      const mod = await import(pathToFileURL(jsPath).href);
      const jsExports = new Set(Object.keys(mod));
      const dts = fs.readFileSync(dtsPath, "utf8");
      const dtsExports = new Set();
      for (const m of dts.matchAll(/^export\s+(?:declare\s+)?(?:function|const|let|var|class)\s+([A-Za-z0-9_$]+)/gm)) {
        dtsExports.add(m[1]);
      }

      const missingInDts = [...jsExports].filter((name) => !dtsExports.has(name));
      const extraInDts = [...dtsExports].filter((name) => !jsExports.has(name));
      assert.deepEqual(missingInDts, [], `${relDir}/${file} missing JS exports`);
      assert.deepEqual(extraInDts, [], `${relDir}/${file} has extra exports not in ${base}.js`);
      checked += 1;
    }
  }
  assert.equal(checked, 15);
});
