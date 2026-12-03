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

test("run-chrome-dxvk-acceptance.py handles --disk-img and --initramfs variants cleanly without touching baseline paths", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-variant-paths-"));
  try {
    const initramfs = path.join(dir, "w119-initramfs.cpio");
    const nodrawExt4 = path.join(dir, "w119-wine-d3d9-nodraw.ext4");
    const d11Ext4 = path.join(dir, "w119-wine-d11.ext4");
    const emptyFile = path.join(dir, "empty.ext4");
    const unalignedFile = path.join(dir, "unaligned.ext4");

    fs.writeFileSync(initramfs, new Uint8Array(1024));
    fs.writeFileSync(nodrawExt4, new Uint8Array(4096));
    fs.writeFileSync(d11Ext4, new Uint8Array(8192));
    fs.writeFileSync(emptyFile, new Uint8Array(0));
    fs.writeFileSync(unalignedFile, new Uint8Array(513));

    const pyCheck = `
import argparse, importlib.util, pathlib
spec = importlib.util.spec_from_file_location("acc", ${JSON.stringify(ACCEPTANCE_PY)})
acc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(acc)

init_p, nodraw_p = acc.resolve_live_paths(pathlib.Path(${JSON.stringify(initramfs)}), pathlib.Path(${JSON.stringify(nodrawExt4)}))
assert init_p == pathlib.Path(${JSON.stringify(initramfs)}).resolve()
assert nodraw_p == pathlib.Path(${JSON.stringify(nodrawExt4)}).resolve()

_, d11_p = acc.resolve_live_paths(pathlib.Path(${JSON.stringify(initramfs)}), pathlib.Path(${JSON.stringify(d11Ext4)}))
assert d11_p == pathlib.Path(${JSON.stringify(d11Ext4)}).resolve()

u_nodraw = acc.build_runner_url(8080, argparse.Namespace(disk_img=nodraw_p, rounds=1, runtime_seconds=900, gpu_trace=False))
u_d11 = acc.build_runner_url(8080, argparse.Namespace(disk_img=d11_p, rounds=2, runtime_seconds=1200, gpu_trace=True))
assert "opfsName=w119-wine-d3d9-nodraw.ext4" in u_nodraw
assert "opfsName=w119-wine-d11.ext4" in u_d11
assert "&gpuTrace=1" in u_d11
assert "w99-wine-d3d9" not in u_nodraw
assert "w99-wine-d3d9" not in u_d11

assets_nodraw = acc.build_static_assets(
    pathlib.Path("/jit"), pathlib.Path("/swarm"), pathlib.Path("/rt"), pathlib.Path("/kern"), init_p, nodraw_p
)
assert assets_nodraw["/initramfs.cpio"][0] == init_p
assert assets_nodraw["/disk.img"][0] == nodraw_p

assets_no_disk = acc.build_static_assets(
    pathlib.Path("/jit"), pathlib.Path("/swarm"), pathlib.Path("/rt"), pathlib.Path("/kern"), init_p, None
)
assert "/disk.img" not in assets_no_disk

# Reject empty initramfs, empty disk, and non-512B-aligned disk
for bad_init, bad_disk in [
    (${JSON.stringify(emptyFile)}, None),
    (${JSON.stringify(initramfs)}, ${JSON.stringify(emptyFile)}),
    (${JSON.stringify(initramfs)}, ${JSON.stringify(unalignedFile)}),
]:
    try:
        acc.resolve_live_paths(pathlib.Path(bad_init), pathlib.Path(bad_disk) if bad_disk else None)
    except ValueError:
        pass
    else:
        raise AssertionError(f"Expected ValueError for {bad_init}, {bad_disk}")
`;
    execFileSync("python3", ["-c", pyCheck], { stdio: "pipe" });

    // CLI exits 2 cleanly on missing or unaligned --disk-img before launching Chrome
    const missingRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--disk-img", path.join(dir, "missing.ext4")],
      { encoding: "utf8" },
    );
    assert.equal(missingRes.status, 2);
    assert.match(missingRes.stderr, /must point to an existing file/);

    const unalignedRes = spawnSync(
      "python3",
      [ACCEPTANCE_PY, "--initramfs", initramfs, "--disk-img", unalignedFile],
      { encoding: "utf8" },
    );
    assert.equal(unalignedRes.status, 2);
    assert.match(unalignedRes.stderr, /512-byte sector-aligned/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
