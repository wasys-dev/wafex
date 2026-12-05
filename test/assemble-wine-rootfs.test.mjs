// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const ASSEMBLE_SCRIPT = path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py");

test("assemble-wine-rootfs.py prunes non-DejaVu external registry fonts while keeping .fon and DejaVu for preseeded prefixes", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-assemble-reg-fonts-"));
  try {
    const preseedDir = path.join(tmpDir, "preseed");
    const rootfsDir = path.join(tmpDir, "rootfs");
    fs.mkdirSync(path.join(preseedDir, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "drive_c/windows/system32/kernel32.dll"), "MZ");

    const userReg = [
      "WINE REGISTRY Version 2",
      "",
      "[Software\\\\Wine\\\\Fonts\\\\External Fonts] 1700000000",
      '"DejaVu Sans"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSans.ttf"',
      '"Noto Sans CJK"="Z:\\\\usr\\\\share\\\\fonts\\\\opentype\\\\noto\\\\NotoSansCJK-Regular.ttc"',
      '"Liberation Serif"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\liberation\\\\LiberationSerif-Regular.ttf"',
      '"VGA System"="Z:\\\\usr\\\\share\\\\fonts\\\\X11\\\\misc\\\\vgasys.fon"',
      "",
    ].join("\n");

    const systemReg = [
      "WINE REGISTRY Version 2",
      "",
      "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Fonts] 1700000000",
      '"VGA System (120)"="vgasys.fon"',
      '"DejaVu Sans Mono (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSansMono.ttf"',
      '"TeX Gyre (OpenType)"="Z:\\\\usr\\\\share\\\\texmf\\\\fonts\\\\opentype\\\\public\\\\tex-gyre\\\\texgyreheros-regular.otf"',
      "",
      "[Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\Fonts] 1700000000",
      '"Courier (All res)"="coure.fon"',
      '"DejaVu Serif (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSerif.ttf"',
      '"FreeSans (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\freefont\\\\FreeSans.ttf"',
      "",
    ].join("\n");

    fs.writeFileSync(path.join(preseedDir, "user.reg"), userReg, "utf8");
    fs.writeFileSync(path.join(preseedDir, "system.reg"), systemReg, "utf8");

    const res = JSON.parse(
      execFileSync(
        "python3",
        [
          "-c",
          `import importlib.util, json, pathlib
spec = importlib.util.spec_from_file_location("awr", ${JSON.stringify(ASSEMBLE_SCRIPT)})
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
m.stage_preseed_prefix(pathlib.Path(${JSON.stringify(rootfsDir)}), pathlib.Path(${JSON.stringify(preseedDir)}))
staged = pathlib.Path(${JSON.stringify(rootfsDir)}) / "tmp/wineprefix"
print(json.dumps({
    "user_reg": (staged / "user.reg").read_text(encoding="utf-8"),
    "system_reg": (staged / "system.reg").read_text(encoding="utf-8"),
}))`,
        ],
        { encoding: "utf8" },
      ),
    );

    assert.match(res.user_reg, /DejaVuSans\.ttf/);
    assert.match(res.user_reg, /vgasys\.fon/);
    assert.doesNotMatch(res.user_reg, /NotoSansCJK/);
    assert.doesNotMatch(res.user_reg, /LiberationSerif/);

    assert.match(res.system_reg, /vgasys\.fon/);
    assert.match(res.system_reg, /coure\.fon/);
    assert.match(res.system_reg, /DejaVuSansMono\.ttf/);
    assert.match(res.system_reg, /DejaVuSerif\.ttf/);
    assert.doesNotMatch(res.system_reg, /texgyreheros/);
    assert.doesNotMatch(res.system_reg, /FreeSans\.ttf/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
