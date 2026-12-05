// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

test("assemble-wine-rootfs.py --dry-run writes valid manifest and rejects unsafe work-dir", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-rootfs-test-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const thunkDir = path.join(tmpDir, "thunks");
    const hostDir = path.join(thunkDir, "HostThunks");
    const guestDir = path.join(thunkDir, "GuestThunks");
    fs.mkdirSync(hostDir, { recursive: true });
    fs.mkdirSync(guestDir, { recursive: true });
    fs.writeFileSync(path.join(hostDir, "libvulkan-host.so"), "");
    fs.writeFileSync(path.join(guestDir, "libvulkan.so.1"), "");
    fs.writeFileSync(path.join(guestDir, "libwayland-client.so.0"), "");

    const outExt4 = path.join(tmpDir, "wine.ext4");
    const manifestPath = path.join(tmpDir, "wine-rootfs-manifest.json");
    const stdout = execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--dry-run",
        "--work-dir",
        workDir,
        "--thunk-dir",
        thunkDir,
        "--output-ext4",
        outExt4,
        "--size-mib",
        "256",
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.schemaVersion, 1);
    assert.equal(manifest.dryRun, true);
    assert.equal(manifest.sizeMib, 256);
    assert.equal(manifest.shTarget, "/usr/bin/dash");
    assert.deepEqual(manifest.hostThunks, ["usr/local/lib/fex-emu/HostThunks/libvulkan-host.so"]);
    assert.deepEqual(manifest.guestThunks, [
      "usr/lib/x86_64-linux-gnu/libvulkan.so.1",
      "usr/lib/x86_64-linux-gnu/libwayland-client.so.0",
    ]);
    assert.equal(JSON.parse(stdout).sizeMib, 256);

    assert.throws(() => {
      execFileSync(
        "python3",
        [
          path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
          "--dry-run",
          "--work-dir",
          path.join(REPO_ROOT, "bad-work-dir"),
        ],
        { stdio: "pipe" },
      );
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("bench-fex-wasm.mjs --suite node produces JSON report and --compare prints Markdown table", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-bench-test-"));
  try {
    const beforePath = path.join(tmpDir, "before.json");
    const afterPath = path.join(tmpDir, "after.json");

    execFileSync(
      "node",
      [path.join(REPO_ROOT, "scripts/bench-fex-wasm.mjs"), "--suite", "node", "--output", beforePath],
      { encoding: "utf8" },
    );
    execFileSync(
      "node",
      [path.join(REPO_ROOT, "scripts/bench-fex-wasm.mjs"), "--suite", "node", "--output", afterPath],
      { encoding: "utf8" },
    );

    const before = JSON.parse(fs.readFileSync(beforePath, "utf8"));
    assert.equal(before.schemaVersion, 1);
    assert.equal(before.suite, "node");
    for (const key of [
      "wasm_js_boundary_latency",
      "opfs_block_device_io",
      "gpu_command_ring_throughput",
      "naga_spirv_bridge_compile",
      "display_imports_blit",
    ]) {
      assert.ok(before.benchmarks[key], `missing benchmark ${key}`);
      assert.ok(Number.isFinite(before.benchmarks[key].value) && before.benchmarks[key].value > 0);
    }

    const markdown = execFileSync(
      "node",
      [path.join(REPO_ROOT, "scripts/bench-fex-wasm.mjs"), "--compare", beforePath, afterPath],
      { encoding: "utf8" },
    );
    assert.match(markdown, /\| Benchmark \| Metric \| Before \| After \| Delta \|/);
    assert.match(markdown, /wasm_js_boundary_latency/);
    assert.match(markdown, /opfs_block_device_io/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py filters :i386/virtual apt tokens and creates multiarch .so.N symlinks", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-symlinks-test-"));
  try {
    const pyOut = execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, json, pathlib
spec = importlib.util.spec_from_file_location("asm", ${JSON.stringify(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"))})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

pkgs = mod.parse_apt_depends_output("""
wine64
  Depends: libc6
  Depends: libwine:i386
  Depends: i386
  Depends: <virtual-pkg>
  Depends: dash:any
 |Depends: foo:i386
""")

rootfs = pathlib.Path(${JSON.stringify(tmpDir)})
for rel in ("usr/lib/x86_64-linux-gnu", "lib/x86_64-linux-gnu"):
    (rootfs / rel).mkdir(parents=True, exist_ok=True)
(rootfs / "usr/lib/x86_64-linux-gnu/libfoo.so.1.2.3").write_bytes(b"")
(rootfs / "lib/x86_64-linux-gnu/libbar.so.2.0").write_bytes(b"")
created = mod.ensure_multiarch_soname_symlinks(rootfs)
print(json.dumps({"pkgs": pkgs, "created": created}))
        `,
      ],
      { encoding: "utf8" },
    );
    const parsed = JSON.parse(pyOut);
    assert.deepEqual(parsed.pkgs, ["wine64", "libc6", "dash"]);
    assert.ok(fs.lstatSync(path.join(tmpDir, "usr/lib/x86_64-linux-gnu/libfoo.so.1")).isSymbolicLink());
    assert.ok(fs.lstatSync(path.join(tmpDir, "lib/x86_64-linux-gnu/libbar.so.2")).isSymbolicLink());
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py creates wine launcher symlinks, ld.so.conf, and exact SONAME thunks", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-launchers-test-"));
  try {
    const thunkDir = path.join(tmpDir, "thunks");
    fs.mkdirSync(thunkDir, { recursive: true });
    fs.writeFileSync(path.join(thunkDir, "libdecor-0-guest.so"), "");
    fs.writeFileSync(path.join(thunkDir, "libwayland-egl-guest.so"), "");

    const pyOut = execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, json, pathlib
spec = importlib.util.spec_from_file_location("asm", ${JSON.stringify(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"))})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

rootfs = pathlib.Path(${JSON.stringify(path.join(tmpDir, "rootfs"))})
(rootfs / "usr/lib/wine").mkdir(parents=True, exist_ok=True)
for name in ("wine64", "wineserver64", "wineapploader"):
    (rootfs / "usr/lib/wine" / name).write_bytes(b"")
_, guest_thunks = mod.discover_thunks(pathlib.Path(${JSON.stringify(thunkDir)}))
_, staged_guest = mod.stage_rootfs(rootfs, [], guest_thunks)
created = mod.ensure_wine_launcher_symlinks(rootfs)
ld_conf = (rootfs / "etc/ld.so.conf").read_text(encoding="utf-8")
print(json.dumps({"staged_guest": staged_guest, "created": created, "ld_conf": ld_conf}))
        `,
      ],
      { encoding: "utf8" },
    );
    const parsed = JSON.parse(pyOut);
    assert.deepEqual(parsed.staged_guest, [
      "usr/lib/x86_64-linux-gnu/libdecor-0.so.0",
      "usr/lib/x86_64-linux-gnu/libwayland-egl.so.1",
    ]);
    assert.equal(parsed.created.length, 5);
    assert.match(parsed.ld_conf, /\/usr\/lib\/x86_64-linux-gnu/);
    assert.ok(fs.lstatSync(path.join(tmpDir, "rootfs/usr/bin/wine64")).isSymbolicLink());
    assert.ok(fs.lstatSync(path.join(tmpDir, "rootfs/usr/bin/wineserver")).isSymbolicLink());
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py stages --preseed-prefix and generates wine-fast-run wrapper", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-preseed-test-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const preseedDir = path.join(tmpDir, "preseed");
    fs.mkdirSync(path.join(preseedDir, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "system.reg"), "WINE REGISTRY Version 2\n");
    fs.writeFileSync(path.join(preseedDir, "drive_c/windows/system32/kernel32.dll"), "MZ");

    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseedDir,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.wineFastRun, "usr/local/bin/wine-fast-run");
    assert.deepEqual(manifest.preseededTargets, ["tmp/wineprefix"]);

    const fastRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const fastRunText = fs.readFileSync(fastRunPath, "utf8");
    assert.match(fastRunText, /WINEDLLOVERRIDES=.*mscoree,mshtml,winebus\.sys,wineusb\.sys,mountmgr\.sys,winedevice\.exe,services\.exe,plugplay\.exe,rpcss\.exe,svchost\.exe,winemenubuilder\.exe,winedbg\.exe=/);
    assert.match(fastRunText, /LD_LIBRARY_PATH=/);
    assert.match(fastRunText, /WINELOADER=/);
    assert.match(fastRunText, /WINESERVER=/);
    assert.match(fastRunText, /WINEDLLPATH=/);
    assert.ok((fs.statSync(fastRunPath).mode & 0o111) !== 0);

    assert.equal(fs.readlinkSync(path.join(workDir, "rootfs/bin/sh")), "/usr/bin/dash");
    assert.equal(fs.readlinkSync(path.join(workDir, "rootfs/root/.wine")), "/tmp/wineprefix");
    assert.equal(
      fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/system.reg"), "utf8"),
      "WINE REGISTRY Version 2\n",
    );
    assert.equal(
      fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/.update-timestamp"), "utf8"),
      "disable\n",
    );

    // Re-running with --preseed-prefix must be idempotent (no Errno 17).
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseedDir,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );
    assert.equal(fs.readlinkSync(path.join(workDir, "rootfs/root/.wine")), "/tmp/wineprefix");

    const helpOut = execFileSync(
      "python3",
      [path.join(REPO_ROOT, "scripts/serve-fex-browser.py"), "--help"],
      { encoding: "utf8" },
    );
    assert.match(helpOut, /--clipboard TEXT/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-l2-wineserver-wasm64.py --dry-run probes SDK compiler + IPC headers and runner exposes __fexConsoleLog", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wineserver-sdk-test-"));
  try {
    const sdkRoot = path.join(tmpDir, "sdk");
    const binDir = path.join(sdkRoot, "bin");
    const incSys = path.join(sdkRoot, "sysroot/usr/include/sys");
    fs.mkdirSync(binDir, { recursive: true });
    fs.mkdirSync(incSys, { recursive: true });
    fs.writeFileSync(path.join(binDir, "wasm-linux-dlopen-cc"), "#!/bin/sh\nexit 0\n");
    fs.writeFileSync(path.join(incSys, "epoll.h"), "/* epoll */\n");
    fs.writeFileSync(path.join(incSys, "eventfd.h"), "/* eventfd */\n");
    fs.writeFileSync(path.join(incSys, "signalfd.h"), "/* signalfd */\n");
    fs.writeFileSync(path.join(incSys, "socket.h"), "#define SCM_RIGHTS 1\n");

    const outJson = path.join(tmpDir, "sdk-probe.json");
    const stdout = execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py"),
        "--dry-run",
        "--sdk-root",
        sdkRoot,
        "--output-json",
        outJson,
      ],
      { encoding: "utf8" },
    );

    const report = JSON.parse(fs.readFileSync(outJson, "utf8"));
    assert.equal(report.schemaVersion, 1);
    assert.equal(report.dryRun, true);
    assert.equal(report.compilerFound, true);
    assert.equal(report.allHeadersFound, true);
    assert.equal(report.scmRightsFound, true);
    assert.equal(report.ready, true);
    assert.equal(JSON.parse(stdout).ready, true);

    const runnerHtml = fs.readFileSync(path.join(REPO_ROOT, "test/fex-browser-runner.html"), "utf8");
    assert.match(runnerHtml, /globalThis\.__fexConsoleLog\s*=\s*\[\]/);
    assert.match(runnerHtml, /globalThis\.__fexConsoleLog\.length\s*>\s*4000/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-l2-wineserver-wasm64.py falls back to executable compiler preprocessor probe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wineserver-cc-probe-"));
  try {
    const sdkRoot = path.join(tmpDir, "sdk");
    const binDir = path.join(sdkRoot, "bin");
    fs.mkdirSync(binDir, { recursive: true });
    const ccPath = path.join(binDir, "wasm-linux-dlopen-cc");
    fs.writeFileSync(
      ccPath,
      `#!/bin/sh
cat >/dev/null
echo '# 1 "/nix/store/mock-musl/include/sys/epoll.h"'
echo '# 1 "/nix/store/mock-musl/include/sys/eventfd.h"'
echo '# 1 "/nix/store/mock-musl/include/sys/signalfd.h"'
echo '# 1 "/nix/store/mock-musl/include/sys/socket.h"'
exit 0
`,
    );
    fs.chmodSync(ccPath, 0o755);

    const outJson = path.join(tmpDir, "probe.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py"),
        "--dry-run",
        "--sdk-root",
        sdkRoot,
        "--output-json",
        outJson,
      ],
      { encoding: "utf8" },
    );

    const report = JSON.parse(fs.readFileSync(outJson, "utf8"));
    assert.equal(report.ready, true);
    assert.equal(report.allHeadersFound, true);
    assert.equal(report.scmRightsFound, true);
    assert.equal(report.headers["sys/epoll.h"], "/nix/store/mock-musl/include/sys/epoll.h");
    assert.ok(report.includeDirs.includes("/nix/store/mock-musl/include"));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py stages DXVK DLLs into usr/share/dxvk/x64 and preseeded prefix system32", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-dxvk-test-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const preseedDir = path.join(tmpDir, "preseed");
    const dxvkSrc = path.join(tmpDir, "dxvk-src");
    const dxvkX64 = path.join(dxvkSrc, "dxvk-2.4.1/x64");
    fs.mkdirSync(preseedDir, { recursive: true });
    fs.mkdirSync(dxvkX64, { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "system.reg"), "REG\n");
    for (const dll of ["d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"]) {
      fs.writeFileSync(path.join(dxvkX64, dll), `MZ-${dll}`);
    }
    const tarball = path.join(tmpDir, "dxvk-2.4.1.tar.gz");
    execFileSync("tar", ["-czf", tarball, "-C", dxvkSrc, "dxvk-2.4.1"]);

    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseedDir,
        "--dxvk-tarball",
        tarball,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.deepEqual(manifest.dxvkDlls, [
      "usr/share/dxvk/x64/d3d9.dll",
      "usr/share/dxvk/x64/d3d10core.dll",
      "usr/share/dxvk/x64/d3d11.dll",
      "usr/share/dxvk/x64/dxgi.dll",
    ]);

    for (const dll of ["d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"]) {
      assert.equal(
        fs.readFileSync(path.join(workDir, "rootfs/usr/share/dxvk/x64", dll), "utf8"),
        `MZ-${dll}`,
      );
      assert.equal(
        fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/drive_c/windows/system32", dll), "utf8"),
        `MZ-${dll}`,
      );
    }

    const fastRunText = fs.readFileSync(path.join(workDir, "rootfs/usr/local/bin/wine-fast-run"), "utf8");
    assert.match(fastRunText, /WINEARCH="\$\{WINEARCH:-win64\}"/);
    assert.match(fastRunText, /WINEDEBUG="\$\{WINEDEBUG:--all\}"/);
    assert.match(fastRunText, /d3d9,d3d10core,d3d11,dxgi=n/);

    const userReg = fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.match(userReg, /\[Software\\\\Wine\\\\DllOverrides\]/);
    for (const key of ["d3d9", "d3d10core", "d3d11", "dxgi"]) {
      assert.match(userReg, new RegExp(`"${key}"="native,builtin"`));
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("build-l2-wineserver-wasm64.py enforces out-of-tree --build-dir and executes two-stage cross-build", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wineserver-2stage-"));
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

    // Unsafe --build-dir inside repo must fail.
    assert.throws(() => {
      execFileSync(
        "python3",
        [
          path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py"),
          "--dry-run",
          "--download-wine-source",
          "--sdk-root",
          sdkRoot,
          "--build-dir",
          path.join(REPO_ROOT, "unsafe-wineserver-build"),
        ],
        { stdio: "pipe" },
      );
    });

    // Mock Wine source configure generating Makefiles for Stage 1 and Stage 2.
    const wineSrc = path.join(tmpDir, "wine-src");
    fs.mkdirSync(wineSrc, { recursive: true });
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
    const outJson = path.join(tmpDir, "build-report.json");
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
    assert.equal(fs.readFileSync(report.wineserverBinary, "utf8"), "\x00asm\x01\x00\x00\x00");
    assert.ok(fs.existsSync(path.join(buildDir, "configure-wasm64")));
    const compatHeader = fs.readFileSync(path.join(buildDir, "wasm64-server-compat.h"), "utf8");
    assert.match(compatHeader, /_Static_assert\(sizeof\(dev_t\) >= 4/);
    assert.match(compatHeader, /_Static_assert\(sizeof\(ino_t\) >= 4/);
    assert.match(compatHeader, /errno = ENOSYS;/);
    assert.equal(report.serverDirContract.dirPattern, "/tmp/.wine-<uid>/server-<st_dev>-<st_ino>");
    assert.equal(report.serverDirContract.requiresSocketWaitBeforeClient, true);
    assert.equal(typeof report.fileOutput, "string");
    const stage2Args = fs.readFileSync(path.join(buildDir, "wasm64-server/configure_args.log"), "utf8");
    assert.match(stage2Args, new RegExp(`--srcdir=${wineSrc.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}`));
    assert.match(stage2Args, /--disable-tests/);
    assert.match(stage2Args, /--without-wayland/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py stages --wineserver-wasm64 as executable", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wineserver-stage-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const wsBin = path.join(tmpDir, "wineserver-wasm64");
    fs.writeFileSync(wsBin, "\x00asm\x01\x00\x00\x00");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--wineserver-wasm64",
        wsBin,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );
    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.wineserverWasm64, "usr/local/bin/wineserver-wasm64");
    const staged = path.join(workDir, "rootfs/usr/local/bin/wineserver-wasm64");
    assert.ok((fs.statSync(staged).mode & 0o111) !== 0);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py creates lib64/ld-linux-x86-64.so.2 symlink and passes -O ^metadata_csum", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-ld-link-test-"));
  try {
    const pyOut = execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, json, pathlib
spec = importlib.util.spec_from_file_location("asm", ${JSON.stringify(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"))})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

rootfs = pathlib.Path(${JSON.stringify(tmpDir)})
(rootfs / "usr/lib/x86_64-linux-gnu").mkdir(parents=True, exist_ok=True)
(rootfs / "usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2").write_bytes(b"")
created = mod.ensure_dynamic_linker_symlink(rootfs)
print(json.dumps({"created": created}))
        `,
      ],
      { encoding: "utf8" },
    );
    const parsed = JSON.parse(pyOut);
    assert.equal(parsed.created, "lib64/ld-linux-x86-64.so.2 -> /usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2");
    assert.equal(
      fs.readlinkSync(path.join(tmpDir, "lib64/ld-linux-x86-64.so.2")),
      "/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2",
    );
    const asmPy = fs.readFileSync(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"), "utf8");
    assert.match(asmPy, /"-O",\s*"\^metadata_csum"/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py stages --dxvk-probe into tmp/wineprefix/drive_c/dxvk_probe.exe", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-probe-stage-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const preseedDir = path.join(tmpDir, "preseed");
    fs.mkdirSync(preseedDir, { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "user.reg"), "WINE REGISTRY Version 2\n");
    const probeBin = path.join(tmpDir, "dxvk_probe.exe");
    fs.writeFileSync(probeBin, "MZ\x90\x00");

    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseedDir,
        "--dxvk-probe",
        probeBin,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );
    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.dxvkProbe, "tmp/wineprefix/drive_c/dxvk_probe.exe");
    assert.equal(manifest.dxvkPresent, "tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe");
    const stagedProbe = path.join(workDir, "rootfs/tmp/wineprefix/drive_c/dxvk_probe.exe");
    assert.equal(fs.readFileSync(stagedProbe, "utf8"), "MZ\x90\x00");
    assert.ok((fs.statSync(stagedProbe).mode & 0o111) !== 0);
    const stagedPresent = path.join(
      workDir,
      "rootfs/tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe",
    );
    assert.equal(fs.readFileSync(stagedPresent, "utf8"), "MZ\x90\x00");
    assert.ok((fs.statSync(stagedPresent).mode & 0o111) !== 0);
    assert.equal(fs.readlinkSync(path.join(workDir, "rootfs/root/.wine")), "/tmp/wineprefix");

    const presentBin = path.join(tmpDir, "dxvk_present.exe");
    fs.writeFileSync(presentBin, "MZ\x90\x00PRESENT");
    const workDir2 = path.join(tmpDir, "work2");
    const manifestPath2 = path.join(tmpDir, "manifest2.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir2,
        "--preseed-prefix",
        preseedDir,
        "--dxvk-probe",
        probeBin,
        "--dxvk-present",
        presentBin,
        "--manifest-out",
        manifestPath2,
      ],
      { encoding: "utf8" },
    );
    const manifest2 = JSON.parse(fs.readFileSync(manifestPath2, "utf8"));
    assert.equal(manifest2.dxvkProbe, "tmp/wineprefix/drive_c/dxvk_probe.exe");
    assert.equal(manifest2.dxvkPresent, "tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe");
    assert.equal(
      fs.readFileSync(path.join(workDir2, "rootfs/tmp/wineprefix/drive_c/dxvk_probe.exe"), "utf8"),
      "MZ\x90\x00",
    );
    const stagedPresent2 = path.join(
      workDir2,
      "rootfs/tmp/wineprefix/drive_c/windows/system32/dxvk_present.exe",
    );
    assert.equal(fs.readFileSync(stagedPresent2, "utf8"), "MZ\x90\x00PRESENT");
    assert.ok((fs.statSync(stagedPresent2).mode & 0o111) !== 0);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("wine-fast-run supports FEX_USE_WASM64_WINESERVER=1 and stages usr/lib/wine + usr/share/wine/nls", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wineserver-toggle-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const rootfsDir = path.join(workDir, "rootfs");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
      ],
      { encoding: "utf8" },
    );

    assert.ok(fs.statSync(path.join(rootfsDir, "usr/lib/wine")).isDirectory());
    assert.ok(!fs.lstatSync(path.join(rootfsDir, "usr/lib/wine")).isSymbolicLink());
    assert.ok(fs.statSync(path.join(rootfsDir, "usr/share/wine/nls")).isDirectory());
    assert.equal(
      fs.readlinkSync(path.join(rootfsDir, "usr/local/share/wine")),
      "../../share/wine",
    );
    fs.writeFileSync(path.join(rootfsDir, "usr/share/wine/nls/l_intl.nls"), "NLS");
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/local/share/wine/nls/l_intl.nls"), "utf8"),
      "NLS",
    );
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/local/bin/../share/wine/nls/l_intl.nls"), "utf8"),
      "NLS",
    );
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/lib/wine/../../share/wine/nls/l_intl.nls"), "utf8"),
      "NLS",
    );

    const wrapperPath = path.join(rootfsDir, "usr/local/bin/wine-fast-run");
    const wrapperText = fs.readFileSync(wrapperPath, "utf8");
    assert.match(wrapperText, /FEX_USE_WASM64_WINESERVER/);
    assert.match(wrapperText, /\/usr\/local\/bin\/wineserver-wasm64/);
    assert.match(wrapperText, /FONTCONFIG_FILE/);
    assert.match(wrapperText, /\/etc\/fonts\/fonts\.conf/);
    assert.match(wrapperText, /\/usr\/lib\/x86_64-linux-gnu\/wine\/x86_64-unix/);

    const printenvBin = "/usr/bin/env";
    const defaultOut = execFileSync(
      "sh",
      [wrapperPath, "WINESERVER"],
      {
        encoding: "utf8",
        env: { PATH: process.env.PATH, WINELOADER: "/usr/bin/printenv" },
      },
    ).trim();
    assert.equal(defaultOut, "/usr/lib/wine/wineserver64");

    const wasm64Out = execFileSync(
      "sh",
      [wrapperPath, "WINESERVER"],
      {
        encoding: "utf8",
        env: {
          PATH: process.env.PATH,
          WINELOADER: "/usr/bin/printenv",
          FEX_USE_WASM64_WINESERVER: "1",
        },
      },
    ).trim();
    assert.equal(wasm64Out, "/usr/local/bin/wineserver-wasm64");

    const multiarchRes = execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, json, shutil
from pathlib import Path
spec = importlib.util.spec_from_file_location("asm", ${JSON.stringify(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"))})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
rootfs = Path(${JSON.stringify(rootfsDir)})
(rootfs / "usr/lib/x86_64-linux-gnu/wine/x86_64-unix").mkdir(parents=True, exist_ok=True)
(rootfs / "usr/lib/wine/x86_64-unix").unlink(missing_ok=True)
shutil.rmtree(rootfs / "usr/share/wine/nls")
(rootfs / "usr/share/wine/nls").symlink_to("/nonexistent/nls")
created = mod.ensure_wine_paths(rootfs)
print(json.dumps({"created": created}))
        `,
      ],
      { encoding: "utf8" },
    );
    const parsed = JSON.parse(multiarchRes);
    assert.ok(parsed.created.includes("usr/share/wine/nls"));
    assert.ok(parsed.created.includes("usr/lib/wine/x86_64-unix -> /usr/lib/x86_64-linux-gnu/wine/x86_64-unix"));
    assert.ok(fs.statSync(path.join(rootfsDir, "usr/share/wine/nls")).isDirectory());
    assert.equal(
      fs.readlinkSync(path.join(rootfsDir, "usr/lib/wine/x86_64-unix")),
      "/usr/lib/x86_64-linux-gnu/wine/x86_64-unix",
    );
    void printenvBin;
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py sets Graphics=wayland,x11 in user.reg and copies mingw zlib1.dll", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-drivers-zlib-"));
  try {
    const rootfsDir = path.join(tmpDir, "rootfs");
    const prefixDir = path.join(rootfsDir, "tmp/wineprefix");
    const sys32Dir = path.join(prefixDir, "drive_c/windows/system32");
    const syswow64Dir = path.join(prefixDir, "drive_c/windows/syswow64");
    fs.mkdirSync(prefixDir, { recursive: true });
    const mingwZlib = path.join(rootfsDir, "usr/x86_64-w64-mingw32/lib/zlib1.dll");
    fs.mkdirSync(path.dirname(mingwZlib), { recursive: true });
    fs.writeFileSync(mingwZlib, "ZLIB_DLL_BYTES");
    const mingwZlib32 = path.join(rootfsDir, "usr/i686-w64-mingw32/lib/zlib1.dll");
    fs.mkdirSync(path.dirname(mingwZlib32), { recursive: true });
    fs.writeFileSync(mingwZlib32, "ZLIB32_DLL_BYTES");

    const pyOut = execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, json
from pathlib import Path
spec = importlib.util.spec_from_file_location("asm", ${JSON.stringify(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"))})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
rootfs = Path(${JSON.stringify(rootfsDir)})
mod.ensure_dxvk_user_reg_overrides(rootfs / "tmp/wineprefix")
copied = mod.ensure_wine_zlib_dll(rootfs)
core_checks = {
    "api_ms": mod.is_core_wow64_pe("api-ms-win-core-synch-l1-2-0.dll"),
    "winex11": mod.is_core_wow64_pe("winex11.drv"),
    "rundll32": mod.is_core_wow64_pe("rundll32.exe"),
    "vcruntime140": mod.is_core_wow64_pe("vcruntime140.dll"),
}
print(json.dumps({"copied": copied, "core_checks": core_checks}))
        `,
      ],
      { encoding: "utf8" },
    );
    const parsed = JSON.parse(pyOut);
    assert.deepEqual(parsed.copied, [
      "usr/lib/x86_64-linux-gnu/wine/x86_64-windows/zlib1.dll",
      "tmp/wineprefix/drive_c/windows/system32/zlib1.dll",
      "usr/lib/i386-linux-gnu/wine/i386-windows/zlib1.dll",
      "tmp/wineprefix/drive_c/windows/syswow64/zlib1.dll",
    ]);
    assert.deepEqual(parsed.core_checks, {
      api_ms: true,
      winex11: true,
      rundll32: true,
      vcruntime140: true,
    });
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/lib/x86_64-linux-gnu/wine/x86_64-windows/zlib1.dll"), "utf8"),
      "ZLIB_DLL_BYTES",
    );
    assert.equal(
      fs.readFileSync(path.join(sys32Dir, "zlib1.dll"), "utf8"),
      "ZLIB_DLL_BYTES",
    );
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/lib/i386-linux-gnu/wine/i386-windows/zlib1.dll"), "utf8"),
      "ZLIB32_DLL_BYTES",
    );
    assert.equal(
      fs.readFileSync(path.join(syswow64Dir, "zlib1.dll"), "utf8"),
      "ZLIB32_DLL_BYTES",
    );

    const userReg = fs.readFileSync(path.join(prefixDir, "user.reg"), "utf8");
    assert.match(userReg, /^#arch=win64$/m);
    assert.match(userReg, /\[Software\\\\Wine\\\\DllOverrides\] 1700000000/);
    assert.match(userReg, /\[Software\\\\Wine\\\\Drivers\] 1700000000\n"Graphics"="wayland,x11"/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py --include-xwayland appends xwayland and x11-xkb-utils to aptPackages", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-xwayland-flag-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--download-apt",
        "--include-xwayland",
        "--dry-run",
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );
    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.includeXwayland, true);
    assert.ok(manifest.aptPackages.includes("xwayland"));
    assert.ok(manifest.aptPackages.includes("x11-xkb-utils"));
    for (const pkg of ["libxcomposite1", "libxcursor1", "libxfixes3", "libxi6", "libxinerama1"]) {
      assert.ok(manifest.aptPackages.includes(pkg), `missing ${pkg} in aptPackages`);
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py maps libEGL guest thunk to libEGL.so.1 and symlinks libEGL.so", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-libegl-thunk-"));
  try {
    const thunkDir = path.join(tmpDir, "thunks");
    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    fs.mkdirSync(thunkDir, { recursive: true });
    fs.writeFileSync(path.join(thunkDir, "libEGL-guest.so"), "EGL_GUEST_SO");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--thunk-dir",
        thunkDir,
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.deepEqual(manifest.guestThunks, ["usr/lib/x86_64-linux-gnu/libEGL.so.1"]);
    const rootfsDir = path.join(workDir, "rootfs");
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/lib/x86_64-linux-gnu/libEGL.so.1"), "utf8"),
      "EGL_GUEST_SO",
    );
    assert.equal(
      fs.readlinkSync(path.join(rootfsDir, "usr/lib/x86_64-linux-gnu/libEGL.so")),
      "libEGL.so.1",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py overwrites pre-existing deb SONAME symlinks with guest thunk files and creates dev symlinks", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-thunk-overlay-"));
  try {
    const thunkDir = path.join(tmpDir, "thunks");
    const workDir = path.join(tmpDir, "work");
    const rootfsLibDir = path.join(workDir, "rootfs/usr/lib/x86_64-linux-gnu");
    fs.mkdirSync(thunkDir, { recursive: true });
    fs.mkdirSync(rootfsLibDir, { recursive: true });

    const thunkSpecs = [
      ["libwayland-client-guest.so", "libwayland-client.so.0", "libwayland-client.so.0.22.0", "libwayland-client.so", "THUNK_WL"],
      ["libvulkan-guest.so", "libvulkan.so.1", "libvulkan.so.1.3.275", "libvulkan.so", "THUNK_VK"],
      ["libEGL-guest.so", "libEGL.so.1", "libEGL.so.1.1.0", "libEGL.so", "THUNK_EGL"],
      ["libX11-guest.so", "libX11.so.6", "libX11.so.6.4.0", "libX11.so", "THUNK_X11"],
      ["libGL-guest.so", "libGL.so.1", "libGL.so.1.7.0", "libGL.so", "THUNK_GL"],
    ];

    for (const [guestName, soname, debRealName, _devLink, payload] of thunkSpecs) {
      fs.writeFileSync(path.join(thunkDir, guestName), payload);
      fs.writeFileSync(path.join(rootfsLibDir, debRealName), `UBUNTU_${debRealName}`);
      fs.symlinkSync(debRealName, path.join(rootfsLibDir, soname));
    }

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--thunk-dir",
        thunkDir,
      ],
      { encoding: "utf8" },
    );

    for (const [_guestName, soname, debRealName, devLink, payload] of thunkSpecs) {
      const sonamePath = path.join(rootfsLibDir, soname);
      const st = fs.lstatSync(sonamePath);
      if (soname === "libX11.so.6") {
        assert.ok(st.isSymbolicLink(), "real libX11.so.6 symlink must be preserved when libX11.so.6.* exists");
        assert.equal(fs.readlinkSync(sonamePath), debRealName);
        assert.equal(fs.readFileSync(sonamePath, "utf8"), `UBUNTU_${debRealName}`);
      } else {
        assert.ok(st.isFile(), `${soname} must be a regular file`);
        assert.ok(!st.isSymbolicLink(), `${soname} must not remain a symlink`);
        assert.equal(fs.readFileSync(sonamePath, "utf8"), payload);
      }
      assert.equal(fs.readFileSync(path.join(rootfsLibDir, debRealName), "utf8"), `UBUNTU_${debRealName}`);
      assert.equal(fs.readlinkSync(path.join(rootfsLibDir, devLink)), soname);
    }

    const rootfsDir = path.join(workDir, "rootfs");
    assert.equal(fs.statSync(path.join(rootfsDir, "usr/share/X11/xkb/compiled")).mode & 0o7777, 0o1777);
    assert.equal(fs.statSync(path.join(rootfsDir, "var/lib/xkb")).mode & 0o7777, 0o1777);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py records preseededHasKernel32 and sets parent wine dirs in WINEDLLPATH", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-preseed-kernel32-"));
  try {
    const preseedNoK32 = path.join(tmpDir, "preseed-no-k32");
    fs.mkdirSync(preseedNoK32, { recursive: true });
    fs.writeFileSync(path.join(preseedNoK32, "system.reg"), "WINE REGISTRY Version 2\n");

    const workDir1 = path.join(tmpDir, "work1");
    const manifest1 = path.join(tmpDir, "manifest1.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir1,
        "--preseed-prefix",
        preseedNoK32,
        "--manifest-out",
        manifest1,
      ],
      { encoding: "utf8" },
    );
    const m1 = JSON.parse(fs.readFileSync(manifest1, "utf8"));
    assert.equal(m1.preseededHasKernel32, false);
    assert.equal(m1.preseededHasNotepad, false);

    const fastRunText = fs.readFileSync(path.join(workDir1, "rootfs/usr/local/bin/wine-fast-run"), "utf8");
    assert.match(
      fastRunText,
      /WINEDLLPATH="\$\{WINEDLLPATH:-\/usr\/lib\/x86_64-linux-gnu\/wine:\/usr\/lib\/i386-linux-gnu\/wine:\/usr\/lib\/wine\}"/,
    );
    assert.doesNotMatch(fastRunText, /WINEDLLPATH=.*x86_64-windows/);
    assert.match(fastRunText, /command -v cp >\/dev\/null 2>&1/);
    assert.match(fastRunText, /\$WINEPREFIX\/drive_c\/windows\/system32\/zlib1\.dll/);
    assert.match(fastRunText, /\$WINEPREFIX\/drive_c\/windows\/syswow64\/zlib1\.dll/);

    const preseedWithK32 = path.join(tmpDir, "preseed-with-k32");
    fs.mkdirSync(path.join(preseedWithK32, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseedWithK32, "drive_c/windows/system32/kernel32.dll"), "MZ");

    const workDir2 = path.join(tmpDir, "work2");
    const manifest2 = path.join(tmpDir, "manifest2.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir2,
        "--preseed-prefix",
        preseedWithK32,
        "--manifest-out",
        manifest2,
      ],
      { encoding: "utf8" },
    );
    const m2 = JSON.parse(fs.readFileSync(manifest2, "utf8"));
    assert.equal(m2.preseededHasKernel32, true);
    assert.equal(m2.preseededHasNotepad, false);

    fs.writeFileSync(path.join(preseedWithK32, "drive_c/windows/system32/notepad.exe"), "MZ");
    const workDir3 = path.join(tmpDir, "work3");
    const manifest3 = path.join(tmpDir, "manifest3.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir3,
        "--preseed-prefix",
        preseedWithK32,
        "--manifest-out",
        manifest3,
      ],
      { encoding: "utf8" },
    );
    const m3 = JSON.parse(fs.readFileSync(manifest3, "utf8"));
    assert.equal(m3.preseededHasKernel32, true);
    assert.equal(m3.preseededHasNotepad, true);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py filters libvulkan1 in resolve_apt_packages and prunes debs/rootfs with --prune-work-after-ext4", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-prune-libvulkan1-"));
  try {
    const pyOut = execFileSync(
      "python3",
      [
        "-c",
        `
import importlib.util, json, unittest.mock
spec = importlib.util.spec_from_file_location("asm", ${JSON.stringify(path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"))})
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
with unittest.mock.patch("subprocess.check_output", return_value="wine64\\n  Depends: libvulkan1\\n  Depends: libc6\\n"):
    pkgs = mod.resolve_apt_packages(["wine64"])
print(json.dumps({"pkgs": pkgs}))
        `,
      ],
      { encoding: "utf8" },
    );
    assert.deepEqual(JSON.parse(pyOut).pkgs, ["wine64", "libc6"]);

    const binDir = path.join(tmpDir, "bin");
    const workDir = path.join(tmpDir, "work");
    const outExt4 = path.join(tmpDir, "out/wine.ext4");
    const manifestPath = path.join(tmpDir, "manifest.json");
    fs.mkdirSync(binDir, { recursive: true });
    const fakeMke2fs = path.join(binDir, "mke2fs");
    fs.writeFileSync(fakeMke2fs, "#!/bin/sh\nfor a in \"$@\"; do prev=\"$last\"; last=\"$a\"; done\ntouch \"$prev\"\n", { mode: 0o755 });

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--output-ext4",
        outExt4,
        "--size-mib",
        "16",
        "--prune-work-after-ext4",
        "--manifest-out",
        manifestPath,
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${binDir}:${process.env.PATH}` },
      },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.prunedWorkAfterExt4, true);
    assert.ok(fs.existsSync(outExt4));
    assert.ok(!fs.existsSync(path.join(workDir, "debs")));
    assert.ok(!fs.existsSync(path.join(workDir, "rootfs")));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py --slim-rootfs prunes docs and hardlink-deduplicates identical system32 DLLs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-slim-rootfs-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const rootfsDir = path.join(workDir, "rootfs");
    const preseedDir = path.join(tmpDir, "preseed");
    const manifestPath = path.join(tmpDir, "manifest.json");

    for (const rel of ["usr/share/doc/pkg", "usr/share/man/man1", "usr/share/info", "usr/share/lintian"]) {
      fs.mkdirSync(path.join(rootfsDir, rel), { recursive: true });
      fs.writeFileSync(path.join(rootfsDir, rel, "readme.txt"), "doc");
    }

    const wineWin64 = path.join(rootfsDir, "usr/lib/x86_64-linux-gnu/wine/x86_64-windows");
    fs.mkdirSync(wineWin64, { recursive: true });
    fs.writeFileSync(path.join(wineWin64, "kernel32.dll"), "SAME_KERNEL32_BYTES");
    fs.writeFileSync(path.join(wineWin64, "d3d11.dll"), "WINE_BUILTIN_D3D11");

    const preseedSys32 = path.join(preseedDir, "drive_c/windows/system32");
    fs.mkdirSync(preseedSys32, { recursive: true });
    fs.writeFileSync(path.join(preseedSys32, "kernel32.dll"), "SAME_KERNEL32_BYTES");
    fs.writeFileSync(path.join(preseedSys32, "d3d11.dll"), "DXVK_NATIVE_D3D11!");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--preseed-prefix",
        preseedDir,
        "--slim-rootfs",
        "--manifest-out",
        manifestPath,
      ],
      { encoding: "utf8" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.slimRootfs, true);
    assert.equal(manifest.dedupedSystem32Dlls, 1);

    for (const rel of ["usr/share/doc", "usr/share/man", "usr/share/info", "usr/share/lintian"]) {
      assert.ok(!fs.existsSync(path.join(rootfsDir, rel)), `${rel} should be removed`);
    }

    const stagedSys32 = path.join(rootfsDir, "tmp/wineprefix/drive_c/windows/system32");
    const k32Sys = fs.statSync(path.join(stagedSys32, "kernel32.dll"));
    const k32Wine = fs.statSync(path.join(wineWin64, "kernel32.dll"));
    assert.equal(k32Sys.ino, k32Wine.ino, "identical kernel32.dll should be hardlinked");
    assert.equal(k32Sys.nlink, 2);

    const d3dSys = fs.statSync(path.join(stagedSys32, "d3d11.dll"));
    const d3dWine = fs.statSync(path.join(wineWin64, "d3d11.dll"));
    assert.notEqual(d3dSys.ino, d3dWine.ino, "distinct DXVK d3d11.dll must not be hardlinked");
    assert.equal(fs.readFileSync(path.join(stagedSys32, "d3d11.dll"), "utf8"), "DXVK_NATIVE_D3D11!");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py records preseededSystemRegBytes/HasHeader and passes through DXVK_LOG_LEVEL", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-sysreg-dxvklog-"));
  try {
    const validPrefix = path.join(tmpDir, "valid-preseed");
    fs.mkdirSync(validPrefix, { recursive: true });
    const validReg = "WINE REGISTRY Version 2\n[Software\\\\Wine]\n";
    fs.writeFileSync(path.join(validPrefix, "system.reg"), validReg);

    const workDir1 = path.join(tmpDir, "work1");
    const manifest1 = path.join(tmpDir, "manifest1.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir1,
        "--preseed-prefix",
        validPrefix,
        "--manifest-out",
        manifest1,
      ],
      { encoding: "utf8" },
    );
    const m1 = JSON.parse(fs.readFileSync(manifest1, "utf8"));
    assert.equal(m1.preseededSystemRegBytes, Buffer.byteLength(validReg));
    assert.equal(m1.preseededSystemRegHasHeader, true);

    const wrapperPath = path.join(workDir1, "rootfs/usr/local/bin/wine-fast-run");
    const defaultLogLevel = execFileSync(
      "sh",
      [wrapperPath, "DXVK_LOG_LEVEL"],
      { encoding: "utf8", env: { PATH: process.env.PATH, WINELOADER: "/usr/bin/printenv" } },
    ).trim();
    assert.equal(defaultLogLevel, "none");

    const customLogLevel = execFileSync(
      "sh",
      [wrapperPath, "DXVK_LOG_LEVEL"],
      {
        encoding: "utf8",
        env: { PATH: process.env.PATH, WINELOADER: "/usr/bin/printenv", DXVK_LOG_LEVEL: "info" },
      },
    ).trim();
    assert.equal(customLogLevel, "info");

    const badPrefix = path.join(tmpDir, "bad-preseed");
    fs.mkdirSync(badPrefix, { recursive: true });
    fs.writeFileSync(path.join(badPrefix, "system.reg"), "BAD_HEADER\n");

    const workDir2 = path.join(tmpDir, "work2");
    const manifest2 = path.join(tmpDir, "manifest2.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir2,
        "--preseed-prefix",
        badPrefix,
        "--manifest-out",
        manifest2,
      ],
      { encoding: "utf8" },
    );
    const m2 = JSON.parse(fs.readFileSync(manifest2, "utf8"));
    assert.equal(m2.preseededSystemRegBytes, Buffer.byteLength("BAD_HEADER\n"));
    assert.equal(m2.preseededSystemRegHasHeader, false);
    assert.equal(m2.preseededDisableTimestamp, false);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py gates .update-timestamp on complete preseed and supports Pass 1 staging without --output-ext4", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-pass1-preseed-gate-"));
  try {
    // 1. Incomplete preseed (valid system.reg but missing kernel32.dll) -> no .update-timestamp
    const incompletePreseed = path.join(tmpDir, "preseed-incomplete");
    fs.mkdirSync(incompletePreseed, { recursive: true });
    fs.writeFileSync(path.join(incompletePreseed, "system.reg"), "WINE REGISTRY Version 2\n");

    const workIncomplete = path.join(tmpDir, "work-incomplete");
    const manifestIncomplete = path.join(tmpDir, "manifest-incomplete.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workIncomplete,
        "--preseed-prefix",
        incompletePreseed,
        "--manifest-out",
        manifestIncomplete,
      ],
      { encoding: "utf8" },
    );
    assert.equal(JSON.parse(fs.readFileSync(manifestIncomplete, "utf8")).preseededDisableTimestamp, false);
    assert.ok(!fs.existsSync(path.join(workIncomplete, "rootfs/tmp/wineprefix/.update-timestamp")));

    // 2. Complete preseed + Pass 1 staging without --output-ext4
    const completePreseed = path.join(tmpDir, "preseed-complete");
    fs.mkdirSync(path.join(completePreseed, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(completePreseed, "system.reg"), "WINE REGISTRY Version 2\n");
    fs.writeFileSync(path.join(completePreseed, "drive_c/windows/system32/kernel32.dll"), "MZ");

    const workPass1 = path.join(tmpDir, "work-pass1");
    const rootfsDir = path.join(workPass1, "rootfs");
    fs.mkdirSync(path.join(rootfsDir, "usr/lib/x86_64-linux-gnu"), { recursive: true });
    fs.writeFileSync(path.join(rootfsDir, "usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"), "LD");
    fs.mkdirSync(path.join(rootfsDir, "usr/lib/wine"), { recursive: true });
    fs.writeFileSync(path.join(rootfsDir, "usr/lib/wine/wine64"), "WINE64");
    fs.writeFileSync(path.join(rootfsDir, "usr/lib/wine/wineserver64"), "WS64");
    fs.mkdirSync(path.join(rootfsDir, "usr/x86_64-w64-mingw32/lib"), { recursive: true });
    fs.writeFileSync(path.join(rootfsDir, "usr/x86_64-w64-mingw32/lib/zlib1.dll"), "ZLIB");

    const thunkDir = path.join(tmpDir, "thunks");
    fs.mkdirSync(thunkDir, { recursive: true });
    fs.writeFileSync(path.join(thunkDir, "libvulkan-guest.so"), "VK_THUNK");

    const manifestPass1 = path.join(tmpDir, "manifest-pass1.json");
    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workPass1,
        "--thunk-dir",
        thunkDir,
        "--preseed-prefix",
        completePreseed,
        "--manifest-out",
        manifestPass1,
      ],
      { encoding: "utf8" },
    );

    const mPass1 = JSON.parse(fs.readFileSync(manifestPass1, "utf8"));
    assert.equal(mPass1.outputExt4, null);
    assert.equal(mPass1.preseededDisableTimestamp, true);
    assert.equal(fs.readFileSync(path.join(rootfsDir, "tmp/wineprefix/.update-timestamp"), "utf8"), "disable\n");
    assert.ok(fs.existsSync(path.join(rootfsDir, "usr/local/bin/wine-fast-run")));
    assert.ok(fs.existsSync(path.join(rootfsDir, "lib64/ld-linux-x86-64.so.2")));
    assert.ok(fs.existsSync(path.join(rootfsDir, "usr/bin/wine64")));
    assert.ok(fs.existsSync(path.join(rootfsDir, "usr/share/wine/nls")));
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "usr/lib/x86_64-linux-gnu/libvulkan.so.1"), "utf8"),
      "VK_THUNK",
    );
    assert.equal(
      fs.readFileSync(path.join(rootfsDir, "tmp/wineprefix/drive_c/windows/system32/zlib1.dll"), "utf8"),
      "ZLIB",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs --include-wow64 extracts i386-windows PE DLLs without i386 ELF libs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-wow64-test-"));
  try {
    const pkgRoot = path.join(tmpDir, "pkg");
    fs.mkdirSync(path.join(pkgRoot, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(pkgRoot, "DEBIAN/control"),
      "Package: libwine\nVersion: 9.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    fs.mkdirSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows"), { recursive: true });
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll"), "PE_NTDLL_32");
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows/kernel32.dll"), "PE_K32_32");
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows/winex11.drv"), "PE_WINEX11_32");
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows/winewayland.drv"), "PE_WINEWAYLAND_32");
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows/winealsa.drv"), "PE_WINEALSA_32");
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/wine/i386-windows/conhost.exe"), "PE_CONHOST_32");
    fs.mkdirSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu"), { recursive: true });
    fs.writeFileSync(path.join(pkgRoot, "usr/lib/i386-linux-gnu/libc.so.6"), "ELF_I386_SHOULD_NOT_STAGE");

    const debsDir = path.join(tmpDir, "debs");
    fs.mkdirSync(debsDir, { recursive: true });
    execFileSync("dpkg-deb", ["--build", pkgRoot, path.join(debsDir, "libwine_9.0_i386.deb")]);

    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--local-debs",
      debsDir,
      "--include-wow64",
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.includeWow64, true);
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/kernel32.dll"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/winex11.drv"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/winewayland.drv"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/winealsa.drv"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/conhost.exe"));

    const rootfs = path.join(workDir, "rootfs");
    assert.equal(
      fs.readFileSync(path.join(rootfs, "usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll"), "utf8"),
      "PE_NTDLL_32",
    );
    assert.ok(!fs.existsSync(path.join(rootfs, "usr/lib/i386-linux-gnu/libc.so.6")));
    assert.equal(
      fs.readlinkSync(path.join(rootfs, "usr/lib/x86_64-linux-gnu/wine/i386-windows")),
      "../../i386-linux-gnu/wine/i386-windows",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs Pass 2 --local-debs with amd64+i386 debs and --include-wow64 stages PE DLLs without i386 ELF libs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-wow64-pass2-test-"));
  try {
    const pkg64 = path.join(tmpDir, "pkg64");
    fs.mkdirSync(path.join(pkg64, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(pkg64, "DEBIAN/control"),
      "Package: wine64\nVersion: 9.0\nArchitecture: amd64\nMaintainer: test\nDescription: test\n",
    );
    fs.mkdirSync(path.join(pkg64, "usr/lib/wine"), { recursive: true });
    fs.writeFileSync(path.join(pkg64, "usr/lib/wine/wine64"), "ELF_WINE64");

    const pkg32 = path.join(tmpDir, "pkg32");
    fs.mkdirSync(path.join(pkg32, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(pkg32, "DEBIAN/control"),
      "Package: libwine\nVersion: 9.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    fs.mkdirSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows"), { recursive: true });
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll"), "PE_NTDLL_32");
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows/kernel32.dll"), "PE_K32_32");
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows/winex11.drv"), "PE_WINEX11_32");
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows/winewayland.drv"), "PE_WINEWAYLAND_32");
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows/winealsa.drv"), "PE_WINEALSA_32");
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/wine/i386-windows/conhost.exe"), "PE_CONHOST_32");
    fs.mkdirSync(path.join(pkg32, "usr/lib/i386-linux-gnu"), { recursive: true });
    fs.writeFileSync(path.join(pkg32, "usr/lib/i386-linux-gnu/libc.so.6"), "ELF_I386_SHOULD_NOT_STAGE");

    const debsDir = path.join(tmpDir, "debs");
    fs.mkdirSync(debsDir, { recursive: true });
    execFileSync("dpkg-deb", ["--build", pkg64, path.join(debsDir, "wine64_9.0_amd64.deb")]);
    execFileSync("dpkg-deb", ["--build", pkg32, path.join(debsDir, "libwine_9.0_i386.deb")]);

    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--local-debs",
      debsDir,
      "--include-wow64",
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.includeWow64, true);
    assert.deepEqual(manifest.extractedDebs, ["wine64_9.0_amd64.deb"]);
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/kernel32.dll"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/winex11.drv"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/winewayland.drv"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/winealsa.drv"));
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/conhost.exe"));

    const rootfs = path.join(workDir, "rootfs");
    assert.equal(fs.readFileSync(path.join(rootfs, "usr/lib/wine/wine64"), "utf8"), "ELF_WINE64");
    assert.equal(
      fs.readFileSync(path.join(rootfs, "usr/lib/i386-linux-gnu/wine/i386-windows/ntdll.dll"), "utf8"),
      "PE_NTDLL_32",
    );
    assert.ok(!fs.existsSync(path.join(rootfs, "usr/lib/i386-linux-gnu/libc.so.6")));
    assert.equal(
      fs.readlinkSync(path.join(rootfs, "usr/lib/x86_64-linux-gnu/wine/i386-windows")),
      "../../i386-linux-gnu/wine/i386-windows",
    );
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("disable_heavy_autostart_services rewrites MountMgr/WineBus Start to Disabled and wine-fast-run disables heavy .sys", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-disable-services-test-"));
  try {
    const preseedDir = path.join(tmpDir, "preseed");
    fs.mkdirSync(path.join(preseedDir, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "drive_c/windows/system32/kernel32.dll"), "MZ");
    fs.writeFileSync(
      path.join(preseedDir, "system.reg"),
      [
        "WINE REGISTRY Version 2",
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\MountMgr] 1700000000",
        '"Start"=dword:00000002',
        '"Type"=dword:00000001',
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\WineBus] 1700000000",
        '"Start"=dword:00000000',
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\wineusb] 1700000000",
        '"Start"=dword:00000001',
        "",
        "[System\\\\ControlSet001\\\\Services\\\\Winedevice1] 1700000000",
        '"Start"=dword:00000003',
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\RpcSs] 1700000000",
        '"Start"=dword:00000002',
        "",
        "[System\\\\ControlSet001\\\\Services\\\\CustomAppSvc] 1700000000",
        '"Start"=dword:00000002',
        "",
        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\RunServices] 1700000000",
        '"winemenubuilder"="C:\\\\windows\\\\system32\\\\winemenubuilder.exe -a -r"',
        '"KeepTool"="C:\\\\windows\\\\system32\\\\keeptool.exe"',
        "",
        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Run] 1700000000",
        '"WineMenubuilder"="winemenubuilder.exe -r"',
        "",
      ].join("\n"),
    );

    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--preseed-prefix",
      preseedDir,
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.preseededDisabledServices, 7);

    const sysReg = fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/system.reg"), "utf8");
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\MountMgr\] 1700000000\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\WineBus\] 1700000000\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\wineusb\] 1700000000\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\ControlSet001\\\\Services\\\\Winedevice1\] 1700000000\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\RpcSs\] 1700000000\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\ControlSet001\\\\Services\\\\CustomAppSvc\] 1700000000\n"Start"=dword:00000002/);
    assert.doesNotMatch(sysReg, /winemenubuilder/i);
    assert.match(sysReg, /"KeepTool"="C:\\\\windows\\\\system32\\\\keeptool\.exe"/);

    const fastRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const fastRunText = fs.readFileSync(fastRunPath, "utf8");
    assert.match(fastRunText, /d3d9,d3d10core,d3d11,dxgi=n;mscoree,mshtml,winebus\.sys,wineusb\.sys,mountmgr\.sys,winedevice\.exe,services\.exe,plugplay\.exe,rpcss\.exe,svchost\.exe,winemenubuilder\.exe,winedbg\.exe=/);
    assert.match(fastRunText, /mscoree,mshtml,winebus\.sys,wineusb\.sys,mountmgr\.sys,winedevice\.exe,services\.exe,plugplay\.exe,rpcss\.exe,svchost\.exe,winemenubuilder\.exe,winedbg\.exe=/);
    const bootDisabledOut = execFileSync(fastRunPath, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINELOADER: "/usr/bin/env",
        WINE_DISABLE_BOOT: "1",
      },
    });
    assert.match(bootDisabledOut, /^WINEDLLOVERRIDES=.*winemenubuilder\.exe,winedbg\.exe=;wineboot\.exe=$/m);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs records wineUnixDrivers, updates ld.so.conf, and wine-fast-run preserves caller env", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-unix-drivers-test-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const unixDir = path.join(workDir, "rootfs/usr/lib/x86_64-linux-gnu/wine/x86_64-unix");
    fs.mkdirSync(unixDir, { recursive: true });
    fs.writeFileSync(path.join(unixDir, "winex11.so"), "ELF");
    fs.writeFileSync(path.join(unixDir, "winewayland.so"), "ELF");

    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.deepEqual(manifest.wineUnixDrivers, ["winex11.so", "winewayland.so"]);

    const ldConf = fs.readFileSync(path.join(workDir, "rootfs/etc/ld.so.conf"), "utf8");
    assert.match(ldConf, /^\/usr\/lib\/x86_64-linux-gnu\/wine$/m);
    assert.match(ldConf, /^\/usr\/lib\/x86_64-linux-gnu\/wine\/x86_64-unix$/m);

    assert.equal(
      fs.readlinkSync(path.join(workDir, "rootfs/usr/lib/wine/x86_64-unix")),
      "/usr/lib/x86_64-linux-gnu/wine/x86_64-unix",
    );

    const fastRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const envOut = execFileSync(fastRunPath, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINELOADER: "/usr/bin/env",
        DISPLAY: ":99",
        XDG_RUNTIME_DIR: "/tmp/xdg-custom",
        WINEDLLPATH: "/custom/dllpath",
      },
    });
    assert.match(envOut, /^DISPLAY=:99$/m);
    assert.match(envOut, /^XDG_RUNTIME_DIR=\/tmp\/xdg-custom$/m);
    assert.match(envOut, /^WINEDLLPATH=\/custom\/dllpath$/m);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs stages executable wine-desktop-warm helper and records manifest.wineDesktopWarm", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-desktop-warm-test-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.wineDesktopWarm, "usr/local/bin/wine-desktop-warm");
    assert.equal(manifest.wineX11Run, "usr/local/bin/wine-x11-run");

    const x11RunPath = path.join(workDir, "rootfs/usr/local/bin/wine-x11-run");
    assert.equal(fs.statSync(x11RunPath).mode & 0o777, 0o755);
    execFileSync("sh", ["-n", x11RunPath]);
    const x11Text = fs.readFileSync(x11RunPath, "utf8");
    assert.match(x11Text, /unset WAYLAND_DISPLAY/);
    assert.match(x11Text, /export DISPLAY="\$\{DISPLAY:-:0\}"/);
    assert.match(x11Text, /exec \/usr\/local\/bin\/wine-fast-run "\$@"/);
    assert.match(x11Text, /command -v grep >\/dev\/null 2>&1 && grep -qx/);
    assert.match(x11Text, /command -v awk >\/dev\/null 2>&1/);
    assert.doesNotMatch(x11Text, /while\s+IFS=\s*read\b/);
    const wrappedX11 = path.join(tmpDir, "wine-x11-run-test");
    fs.writeFileSync(
      wrappedX11,
      x11Text.replace("exec /usr/local/bin/wine-fast-run", "exec /usr/bin/env"),
      { mode: 0o755 },
    );
    const x11EnvOut = execFileSync(wrappedX11, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WAYLAND_DISPLAY: "wayland-0",
      },
    });
    assert.doesNotMatch(x11EnvOut, /^WAYLAND_DISPLAY=/m);
    assert.match(x11EnvOut, /^DISPLAY=:0$/m);

    const x11Prefix = path.join(tmpDir, "x11-prefix");
    fs.mkdirSync(x11Prefix, { recursive: true });
    fs.writeFileSync(
      path.join(x11Prefix, "user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland,x11"\n',
    );
    const x11BuiltinWrapper = path.join(tmpDir, "wine-x11-run-empty-path");
    fs.writeFileSync(
      x11BuiltinWrapper,
      x11Text.replace('exec /usr/local/bin/wine-fast-run "$@"', "exit 0"),
      { mode: 0o755 },
    );
    execFileSync("/bin/sh", [x11BuiltinWrapper], {
      encoding: "utf8",
      env: {
        PATH: "",
        WINEPREFIX: x11Prefix,
      },
    });
    const rewrittenX11Reg = fs.readFileSync(path.join(x11Prefix, "user.reg"), "utf8");
    assert.match(rewrittenX11Reg, /^"Graphics"="x11"$/m);
    assert.doesNotMatch(rewrittenX11Reg, /wayland,x11/);

    execFileSync("/bin/sh", [x11BuiltinWrapper], {
      encoding: "utf8",
      env: {
        PATH: "",
        WINEPREFIX: x11Prefix,
      },
    });
    assert.equal(fs.readFileSync(path.join(x11Prefix, "user.reg"), "utf8"), rewrittenX11Reg);

    const fgPath = path.join(workDir, "rootfs/usr/local/bin/wineserver-wasm64-fg");
    assert.equal(fs.statSync(fgPath).mode & 0o777, 0o755);
    execFileSync("sh", ["-n", fgPath]);
    assert.equal(
      fs.readFileSync(fgPath, "utf8"),
      '#!/bin/sh\nexec /usr/local/bin/wineserver-wasm64 -f "$@"\n',
    );
    const fastRunCheck = fs.readFileSync(path.join(workDir, "rootfs/usr/local/bin/wine-fast-run"), "utf8");
    assert.match(fastRunCheck, /if \[ -x \/usr\/local\/bin\/wineserver-wasm64-fg \]; then/);
    assert.match(fastRunCheck, /WINESERVER="\$\{WINESERVER:-\/usr\/local\/bin\/wineserver-wasm64-fg\}"/);

    const warmPath = path.join(workDir, "rootfs/usr/local/bin/wine-desktop-warm");
    assert.equal(fs.statSync(warmPath).mode & 0o777, 0o755);
    execFileSync("sh", ["-n", warmPath]);
    const warmText = fs.readFileSync(warmPath, "utf8");
    assert.match(warmText, /\/usr\/local\/bin\/wine-wayland-run/);
    assert.match(warmText, /\/usr\/local\/bin\/wine-x11-run/);
    assert.match(warmText, /WINE_DESKTOP_WARM_SECONDS:-0/);
    assert.match(warmText, /\/usr\/local\/bin\/wineserver-wasm64 -f -p >\/dev\/null 2>&1 &/);
    assert.match(warmText, /\/usr\/lib\/wine\/wineserver64 -p >\/dev\/null 2>&1 &/);
    assert.match(warmText, /FEX_USE_WASM64_WINESERVER:-0/);
    assert.match(warmText, /-lt 10/);
    assert.match(warmText, /-lt 50/);
    assert.doesNotMatch(warmText, /\bls\b/);

    const stubWs = path.join(tmpDir, "stub-wineserver-wasm64");
    const wsArgsLog = path.join(tmpDir, "ws-args.log");
    const fakeSockDir = path.join(tmpDir, "wine-sock/server-1");
    fs.mkdirSync(fakeSockDir, { recursive: true });
    const fakeSock = path.join(fakeSockDir, "socket");
    fs.writeFileSync(
      stubWs,
      `#!/bin/sh\nprintf '%s\\n' "$*" > "${wsArgsLog}"\n: > "${fakeSock}"\n`,
      { mode: 0o755 },
    );

    const stubWayland = path.join(tmpDir, "stub-wayland");
    const stubX11 = path.join(tmpDir, "stub-x11");
    fs.writeFileSync(stubWayland, '#!/bin/sh\necho wayland "$@"\n', { mode: 0o755 });
    fs.writeFileSync(stubX11, '#!/bin/sh\necho x11 "$@"\n', { mode: 0o755 });
    const wrappedScript = path.join(tmpDir, "wine-desktop-warm-test");
    fs.writeFileSync(
      wrappedScript,
      warmText
        .replaceAll("/usr/local/bin/wineserver-wasm64", stubWs)
        .replace("/tmp/.wine-*/server-*/socket", path.join(tmpDir, "wine-sock/server-*/socket"))
        .replace('runner="/usr/local/bin/wine-wayland-run"', `runner="${stubWayland}"`)
        .replace('runner="/usr/local/bin/wine-x11-run"', `runner="${stubX11}"`),
      { mode: 0o755 },
    );
    const wsPrewarmOut = execFileSync(wrappedScript, ["C:\\dxvk_probe.exe"], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, DISPLAY: ":0", FEX_USE_WASM64_WINESERVER: "1" },
    });
    assert.equal(wsPrewarmOut.trim(), "x11 explorer.exe /desktop=Default,640x480 C:\\dxvk_probe.exe");
    assert.equal(fs.readFileSync(wsArgsLog, "utf8").trim(), "-f -p");

    fs.unlinkSync(fakeSock);
    const stubWs64 = path.join(tmpDir, "stub-wineserver64");
    const ws64ArgsLog = path.join(tmpDir, "ws64-args.log");
    fs.writeFileSync(
      stubWs64,
      `#!/bin/sh\nprintf '%s\\n' "$*" > "${ws64ArgsLog}"\n: > "${fakeSock}"\n`,
      { mode: 0o755 },
    );
    const wrappedWs64Script = path.join(tmpDir, "wine-desktop-warm-ws64-test");
    fs.writeFileSync(
      wrappedWs64Script,
      warmText
        .replaceAll("/usr/lib/wine/wineserver64", stubWs64)
        .replace("/tmp/.wine-*/server-*/socket", path.join(tmpDir, "wine-sock/server-*/socket"))
        .replace('runner="/usr/local/bin/wine-wayland-run"', `runner="${stubWayland}"`)
        .replace('runner="/usr/local/bin/wine-x11-run"', `runner="${stubX11}"`),
      { mode: 0o755 },
    );
    const ws64PrewarmOut = execFileSync(wrappedWs64Script, ["C:\\dxvk_probe.exe"], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, DISPLAY: ":0" },
    });
    assert.equal(ws64PrewarmOut.trim(), "x11 explorer.exe /desktop=Default,640x480 C:\\dxvk_probe.exe");
    assert.equal(fs.readFileSync(ws64ArgsLog, "utf8").trim(), "-p");

    // Verify /run/user/*/wine/server-*/socket also prevents duplicate wineserver spawn
    assert.match(warmText, /\/run\/user\/\*\/wine\/server-\*\/socket/);
    const runUserWineDir = path.join(tmpDir, "run-user-sock/0/wine/server-fe00-b8");
    fs.mkdirSync(runUserWineDir, { recursive: true });
    fs.writeFileSync(path.join(runUserWineDir, "socket"), "");
    const ws64ArgsLog2 = path.join(tmpDir, "ws64.args2.log");
    const stubWs64NoDup = path.join(tmpDir, "stub-ws64-nodup");
    fs.writeFileSync(stubWs64NoDup, `#!/bin/sh\nprintf '%s\\n' "$*" > "${ws64ArgsLog2}"\n`, { mode: 0o755 });
    const wrappedRunUserScript = path.join(tmpDir, "wine-desktop-warm-runuser-test");
    fs.writeFileSync(
      wrappedRunUserScript,
      warmText
        .replaceAll("/usr/lib/wine/wineserver64", stubWs64NoDup)
        .replace("/tmp/.wine-*/server-*/socket", path.join(tmpDir, "no-tmp-wine-*/server-*/socket"))
        .replace("/run/user/*/wine/server-*/socket", path.join(tmpDir, "run-user-sock/*/wine/server-*/socket"))
        .replace('runner="/usr/local/bin/wine-wayland-run"', `runner="${stubWayland}"`)
        .replace('runner="/usr/local/bin/wine-x11-run"', `runner="${stubX11}"`),
      { mode: 0o755 },
    );
    const runUserOut = execFileSync(wrappedRunUserScript, ["C:\\dxvk_probe.exe"], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, DISPLAY: ":0" },
    });
    assert.equal(runUserOut.trim(), "x11 explorer.exe /desktop=Default,640x480 C:\\dxvk_probe.exe");
    assert.equal(fs.existsSync(ws64ArgsLog2), false);

    const fastRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const x11InheritWrapper = path.join(tmpDir, "wine-x11-inherit-test");
    fs.writeFileSync(
      x11InheritWrapper,
      x11Text.replace("exec /usr/local/bin/wine-fast-run", `exec "${fastRunPath}"`),
      { mode: 0o755 },
    );
    const inheritOut = execFileSync(x11InheritWrapper, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINELOADER: "/usr/bin/env",
        WINEPREFIX: x11Prefix,
        FEX_USE_WASM64_WINESERVER: "1",
      },
    });
    assert.match(inheritOut, new RegExp(`^WINEPREFIX=${x11Prefix.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}$`, "m"));
    assert.match(inheritOut, /^FEX_USE_WASM64_WINESERVER=1$/m);
    assert.match(inheritOut, /^WINESERVER=\/usr\/local\/bin\/wineserver-wasm64$/m);
    const waylandWrappedOut = execFileSync(wrappedScript, ["C:\\dxvk_probe.exe", "--flag"], {
      encoding: "utf8",
      env: { PATH: process.env.PATH },
    });
    assert.equal(
      waylandWrappedOut.trim(),
      "wayland explorer.exe /desktop=Default,640x480 C:\\dxvk_probe.exe --flag",
    );

    const x11WrappedOut = execFileSync(wrappedScript, ["C:\\dxvk_probe.exe"], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, DISPLAY: ":0" },
    });
    assert.equal(x11WrappedOut.trim(), "x11 explorer.exe /desktop=Default,640x480 C:\\dxvk_probe.exe");

    const warmBgScript = path.join(tmpDir, "wine-desktop-warm-bg");
    fs.writeFileSync(
      warmBgScript,
      warmText
        .replace('runner="/usr/local/bin/wine-wayland-run"', 'runner="/bin/true"')
        .replace('runner="/usr/local/bin/wine-x11-run"', 'runner="/bin/true"'),
      { mode: 0o755 },
    );
    execFileSync(warmBgScript, [], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, WINE_DESKTOP_WARM_SECONDS: "1" },
    });

    const explorerRootArgsLog = path.join(tmpDir, "explorer-root-args.log");
    const stubExplorerRoot = path.join(tmpDir, "stub-explorer-root");
    fs.writeFileSync(
      stubExplorerRoot,
      `#!/bin/sh\nprintf '%s\\n' "$*" > "${explorerRootArgsLog}"\n`,
      { mode: 0o755 },
    );
    const warmRootScript = path.join(tmpDir, "wine-desktop-warm-root");
    fs.writeFileSync(
      warmRootScript,
      warmText
        .replace('runner="/usr/local/bin/wine-wayland-run"', `runner="${stubExplorerRoot}"`)
        .replace('runner="/usr/local/bin/wine-x11-run"', `runner="${stubExplorerRoot}"`),
      { mode: 0o755 },
    );
    execFileSync(warmRootScript, [], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, DISPLAY: ":0", WINE_WARM_EXPLORER_ROOT: "1" },
    });
    assert.equal(fs.readFileSync(explorerRootArgsLog, "utf8").trim(), "explorer.exe /desktop");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs stages wine-wayland-run, preserves Wayland env when DISPLAY is unset, and supports --graphics-drivers wayland", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-wine-wayland-run-test-"));
  try {
    const preseedDir = path.join(tmpDir, "preseed");
    fs.mkdirSync(path.join(preseedDir, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "drive_c/windows/system32/kernel32.dll"), "MZ");
    fs.writeFileSync(path.join(preseedDir, "system.reg"), "WINE REGISTRY Version 2\n");

    const dxvkSrc = path.join(tmpDir, "dxvk-2.4.1");
    fs.mkdirSync(path.join(dxvkSrc, "x64"), { recursive: true });
    for (const dll of ["d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"]) {
      fs.writeFileSync(path.join(dxvkSrc, "x64", dll), "MZ");
    }
    const dxvkTar = path.join(tmpDir, "dxvk-2.4.1.tar.gz");
    execFileSync("tar", ["-czf", dxvkTar, "-C", tmpDir, "dxvk-2.4.1"]);

    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--preseed-prefix",
      preseedDir,
      "--dxvk-tarball",
      dxvkTar,
      "--graphics-drivers",
      "wayland",
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.wineWaylandRun, "usr/local/bin/wine-wayland-run");

    const dryManifestPath = path.join(tmpDir, "dry-manifest.json");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      path.join(tmpDir, "dry-work"),
      "--download-apt",
      "--dry-run",
      "--manifest-out",
      dryManifestPath,
    ]);
    const dryManifest = JSON.parse(fs.readFileSync(dryManifestPath, "utf8"));
    assert.ok(dryManifest.aptPackages.includes("libxkbcommon0"));
    assert.ok(dryManifest.aptPackages.includes("coreutils"));

    const fastRunTextCheck = fs.readFileSync(path.join(workDir, "rootfs/usr/local/bin/wine-fast-run"), "utf8");
    assert.match(fastRunTextCheck, /^export PATH="\$\{PATH:-\/usr\/local\/bin:\/usr\/bin:\/bin\}"$/m);
    const warmTextCheck = fs.readFileSync(path.join(workDir, "rootfs/usr/local/bin/wine-desktop-warm"), "utf8");
    assert.match(warmTextCheck, /^export PATH="\$\{PATH:-\/usr\/local\/bin:\/usr\/bin:\/bin\}"$/m);
    assert.match(warmTextCheck, /command -v sleep >\/dev\/null 2>&1/);
    const x11TextCheck = fs.readFileSync(path.join(workDir, "rootfs/usr/local/bin/wine-x11-run"), "utf8");
    assert.match(x11TextCheck, /^export PATH="\$\{PATH:-\/usr\/local\/bin:\/usr\/bin:\/bin\}"$/m);

    const userReg = fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.match(userReg, /"Graphics"="wayland"/);

    const fastRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const fastOut = execFileSync(fastRunPath, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINELOADER: "/usr/bin/env",
      },
    });
    assert.match(fastOut, /^XDG_RUNTIME_DIR=\/tmp$/m);
    assert.match(fastOut, /^WAYLAND_DISPLAY=wayland-0$/m);
    assert.doesNotMatch(fastOut, /^DISPLAY=/m);

    const waylandRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-wayland-run");
    assert.equal(fs.statSync(waylandRunPath).mode & 0o777, 0o755);
    execFileSync("sh", ["-n", waylandRunPath]);
    const waylandText = fs.readFileSync(waylandRunPath, "utf8");
    assert.match(waylandText, /^export PATH="\$\{PATH:-\/usr\/local\/bin:\/usr\/bin:\/bin\}"$/m);
    assert.match(waylandText, /unset DISPLAY/);
    assert.match(waylandText, /exec \/usr\/local\/bin\/wine-fast-run "\$@"/);
    assert.match(waylandText, /command -v grep >\/dev\/null 2>&1 && grep -qx/);
    assert.match(waylandText, /command -v awk >\/dev\/null 2>&1/);
    assert.doesNotMatch(waylandText, /while\s+IFS=\s*read\b/);

    const testPrefix = path.join(tmpDir, "test-prefix");
    fs.mkdirSync(testPrefix, { recursive: true });
    fs.writeFileSync(
      path.join(testPrefix, "user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="x11"\n',
    );
    const wrappedWayland = path.join(tmpDir, "wine-wayland-run-test");
    fs.writeFileSync(
      wrappedWayland,
      waylandText.replace("exec /usr/local/bin/wine-fast-run", "exec /usr/bin/env"),
      { mode: 0o755 },
    );
    const waylandOut = execFileSync(wrappedWayland, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        DISPLAY: ":0",
        WINEPREFIX: testPrefix,
      },
    });
    assert.doesNotMatch(waylandOut, /^DISPLAY=/m);
    assert.match(waylandOut, /^XDG_RUNTIME_DIR=\/tmp$/m);
    assert.match(waylandOut, /^WAYLAND_DISPLAY=wayland-0$/m);
    const updatedUserReg = fs.readFileSync(path.join(testPrefix, "user.reg"), "utf8");
    assert.match(updatedUserReg, /^"Graphics"="wayland"$/m);
    assert.doesNotMatch(updatedUserReg, /^"Graphics"="x11"$/m);

    const emptyPrefix = path.join(tmpDir, "empty-prefix");
    fs.mkdirSync(emptyPrefix, { recursive: true });
    fs.writeFileSync(path.join(emptyPrefix, "user.reg"), "WINE REGISTRY Version 2\n");
    const pureBuiltinWrapper = path.join(tmpDir, "wine-wayland-run-empty-path");
    fs.writeFileSync(
      pureBuiltinWrapper,
      waylandText.replace('exec /usr/local/bin/wine-fast-run "$@"', "exit 0"),
      { mode: 0o755 },
    );
    execFileSync("/bin/sh", [pureBuiltinWrapper], {
      encoding: "utf8",
      env: {
        PATH: "",
        WINEPREFIX: emptyPrefix,
      },
    });
    const appendedUserReg = fs.readFileSync(path.join(emptyPrefix, "user.reg"), "utf8");
    assert.match(appendedUserReg, /\[Software\\\\Wine\\\\Drivers\]\n"Graphics"="wayland"/);

    const waylandX11Prefix = path.join(tmpDir, "wayland-x11-prefix");
    fs.mkdirSync(waylandX11Prefix, { recursive: true });
    const waylandX11Reg =
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland,x11"\n';
    fs.writeFileSync(path.join(waylandX11Prefix, "user.reg"), waylandX11Reg);
    execFileSync("/bin/sh", [pureBuiltinWrapper], {
      encoding: "utf8",
      env: {
        PATH: "",
        WINEPREFIX: waylandX11Prefix,
      },
    });
    const rewrittenWaylandX11 = fs.readFileSync(path.join(waylandX11Prefix, "user.reg"), "utf8");
    assert.match(rewrittenWaylandX11, /^"Graphics"="wayland"$/m);
    assert.doesNotMatch(rewrittenWaylandX11, /wayland,x11/);

    execFileSync("/bin/sh", [pureBuiltinWrapper], {
      encoding: "utf8",
      env: {
        PATH: "",
        WINEPREFIX: waylandX11Prefix,
      },
    });
    assert.equal(fs.readFileSync(path.join(waylandX11Prefix, "user.reg"), "utf8"), rewrittenWaylandX11);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs scrubs stale /tmp/.wine-* and /tmp/wine-*, sets 01777 on /tmp, and passes -E root_owner=0:0 to mke2fs", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-ext4-tmp-scrub-"));
  try {
    const binDir = path.join(tmpDir, "bin");
    const workDir = path.join(tmpDir, "work");
    const outExt4 = path.join(tmpDir, "out/wine.ext4");
    const argsLog = path.join(tmpDir, "mke2fs.args");
    const tmpModeLog = path.join(tmpDir, "tmp.mode");
    const staleDotWine = path.join(workDir, "rootfs/tmp/.wine-1000/server-1");
    const staleWine = path.join(workDir, "rootfs/tmp/wine-stale");
    const keepPrefix = path.join(workDir, "rootfs/tmp/wineprefix");
    fs.mkdirSync(binDir, { recursive: true });
    fs.mkdirSync(staleDotWine, { recursive: true });
    fs.mkdirSync(staleWine, { recursive: true });
    fs.mkdirSync(keepPrefix, { recursive: true });
    fs.writeFileSync(path.join(staleDotWine, "socket"), "stale");
    fs.writeFileSync(path.join(staleWine, "lock"), "stale");
    fs.writeFileSync(path.join(keepPrefix, "system.reg"), "WINE REGISTRY Version 2\n");

    const fakeMke2fs = path.join(binDir, "mke2fs");
    fs.writeFileSync(
      fakeMke2fs,
      `#!/bin/sh\nprintf '%s\\n' "$@" > "${argsLog}"\nstat -c '%a' "${path.join(workDir, "rootfs/tmp")}" > "${tmpModeLog}"\ntouch "${outExt4}"\n`,
      { mode: 0o755 },
    );

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--output-ext4",
        outExt4,
        "--size-mib",
        "16",
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${binDir}:${process.env.PATH}` },
      },
    );

    const recordedArgs = fs.readFileSync(argsLog, "utf8");
    assert.match(recordedArgs, /^-E\nroot_owner=0:0$/m);
    assert.equal(fs.readFileSync(tmpModeLog, "utf8").trim(), "1777");
    assert.ok(!fs.existsSync(path.join(workDir, "rootfs/tmp/.wine-1000")));
    assert.ok(!fs.existsSync(path.join(workDir, "rootfs/tmp/wine-stale")));
    assert.ok(fs.existsSync(path.join(keepPrefix, "system.reg")));
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs pre-creates /tmp/.X11-unix with 01777 and exports DXVK_LOG_PATH=none in wine-fast-run", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-x11-unix-dxvk-log-"));
  try {
    const workDir = path.join(tmpDir, "work");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--include-xwayland",
    ]);

    const tmpStat = fs.statSync(path.join(workDir, "rootfs/tmp"));
    const x11Stat = fs.statSync(path.join(workDir, "rootfs/tmp/.X11-unix"));
    const dxvkCacheStat = fs.statSync(path.join(workDir, "rootfs/tmp/dxvk-cache"));
    const fcCacheStat = fs.statSync(path.join(workDir, "rootfs/tmp/fontconfig-cache"));
    assert.equal(tmpStat.mode & 0o7777, 0o1777);
    assert.equal(x11Stat.mode & 0o7777, 0o1777);
    assert.equal(dxvkCacheStat.mode & 0o7777, 0o1777);
    assert.equal(fcCacheStat.mode & 0o7777, 0o1777);

    const fastRunPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const defaultEnvOut = execFileSync(fastRunPath, [], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, WINELOADER: "/usr/bin/env" },
    });
    assert.match(defaultEnvOut, /^DXVK_LOG_PATH=none$/m);
    assert.match(defaultEnvOut, /^DXVK_STATE_CACHE_PATH=\/tmp\/dxvk-cache$/m);

    const customEnvOut = execFileSync(fastRunPath, [], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINELOADER: "/usr/bin/env",
        DXVK_LOG_PATH: "/tmp/dxvk-logs",
      },
    });
    assert.match(customEnvOut, /^DXVK_LOG_PATH=\/tmp\/dxvk-logs$/m);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs populates Default 640x480 Explorer desktop in user.reg even without --dxvk-tarball", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-explorer-desktop-"));
  try {
    const preseedDir = path.join(tmpDir, "preseed");
    fs.mkdirSync(preseedDir, { recursive: true });
    fs.writeFileSync(path.join(preseedDir, "system.reg"), "WINE REGISTRY Version 2\n");

    const workX11 = path.join(tmpDir, "work-x11");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workX11,
      "--preseed-prefix",
      preseedDir,
      "--include-xwayland",
    ]);
    const regX11 = fs.readFileSync(path.join(workX11, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.match(regX11, /\[Software\\\\Wine\\\\Drivers\][^\n]*\n"Graphics"="x11"/);
    assert.match(regX11, /\[Software\\\\Wine\\\\Explorer\][^\n]*\n"Desktop"="Default"/);
    assert.match(regX11, /\[Software\\\\Wine\\\\Explorer\\\\Desktops\][^\n]*\n"Default"="640x480"/);
    assert.match(
      regX11,
      /\[Software\\\\Wine\\\\X11 Driver\][^\n]*\n"Managed"="N"\n"Decorated"="Y"\n"GrabFullscreen"="N"\n"UseXRandR"="N"\n"UseXVidMode"="N"\n"UseTakeFocus"="N"/,
    );
    const fastRunText = fs.readFileSync(path.join(workX11, "rootfs/usr/local/bin/wine-fast-run"), "utf8");
    assert.match(fastRunText, /if \[ -x \/usr\/lib\/wine\/wine64 \]; then\n\s*export WINELOADER="\$\{WINELOADER:-\/usr\/lib\/wine\/wine64\}"/);

    const workWayland = path.join(tmpDir, "work-wayland");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workWayland,
      "--preseed-prefix",
      preseedDir,
      "--graphics-drivers",
      "wayland",
    ]);
    const regWayland = fs.readFileSync(path.join(workWayland, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.match(regWayland, /\[Software\\\\Wine\\\\Drivers\][^\n]*\n"Graphics"="wayland"/);
    assert.doesNotMatch(regWayland, /\[Software\\\\Wine\\\\Explorer\]/);
    assert.doesNotMatch(regWayland, /\[Software\\\\Wine\\\\X11 Driver\]/);

    const customPreseed = path.join(tmpDir, "preseed-custom-x11");
    fs.mkdirSync(customPreseed, { recursive: true });
    fs.writeFileSync(path.join(customPreseed, "system.reg"), "WINE REGISTRY Version 2\n");
    fs.writeFileSync(
      path.join(customPreseed, "user.reg"),
      'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\X11 Driver] 1700000000\n"ClientSideGraphics"="N"\n"Managed"="Y"\n',
    );
    const workCustom = path.join(tmpDir, "work-custom-x11");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workCustom,
      "--preseed-prefix",
      customPreseed,
      "--include-xwayland",
      "--no-desktop",
    ]);
    const regCustom = fs.readFileSync(path.join(workCustom, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.match(regCustom, /^"ClientSideGraphics"="N"$/m);
    assert.match(regCustom, /^"Managed"="N"$/m);
    assert.match(regCustom, /^"UseXRandR"="N"$/m);
    assert.match(regCustom, /^"UseXVidMode"="N"$/m);
    assert.match(regCustom, /^"UseTakeFocus"="N"$/m);
    assert.doesNotMatch(regCustom, /\[Software\\\\Wine\\\\Explorer\]/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs.py --dxvk-config stages /etc/dxvk.conf and sets DXVK_CONFIG_FILE", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-dxvk-config-"));
  try {
    const workDir = path.join(tmpDir, "work");
    const cfgPath = path.join(tmpDir, "dxvk.conf");
    const manifestPath = path.join(tmpDir, "manifest.json");
    fs.writeFileSync(cfgPath, "dxgi.syncInterval = 0\n");

    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--dxvk-config",
      cfgPath,
      "--manifest-out",
      manifestPath,
    ]);

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.dxvkConfig, "etc/dxvk.conf");
    assert.equal(
      fs.readFileSync(path.join(workDir, "rootfs/etc/dxvk.conf"), "utf8"),
      "dxgi.syncInterval = 0\n",
    );
    const fastRunText = fs.readFileSync(path.join(workDir, "rootfs/usr/local/bin/wine-fast-run"), "utf8");
    assert.match(fastRunText, /export DXVK_CONFIG_FILE="\$\{DXVK_CONFIG_FILE:-\/etc\/dxvk\.conf\}"/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("disable_heavy_autostart_services strips winemenubuilder from user.reg and disables extended services", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-userreg-autostart-"));
  try {
    const preseed = path.join(tmpDir, "preseed");
    fs.mkdirSync(path.join(preseed, "drive_c/windows/system32"), { recursive: true });
    fs.writeFileSync(path.join(preseed, "drive_c/windows/system32/kernel32.dll"), "PE");
    fs.writeFileSync(
      path.join(preseed, "system.reg"),
      [
        "WINE REGISTRY Version 2",
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\BITS] 1700000000",
        '"Start"=dword:00000002',
        "",
        "[System\\\\CurrentControlSet\\\\Services\\\\fontcache] 1700000000",
        '"Start"=dword:00000002',
        "",
      ].join("\n"),
    );
    fs.writeFileSync(
      path.join(preseed, "user.reg"),
      [
        "WINE REGISTRY Version 2",
        "",
        "[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\Run] 1700000000",
        '"winemenubuilder.exe"="C:\\\\windows\\\\system32\\\\winemenubuilder.exe -a -r"',
        '"KeepApp"="C:\\\\windows\\\\system32\\\\keep.exe"',
        "",
      ].join("\n"),
    );

    const workDir = path.join(tmpDir, "work");
    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--preseed-prefix",
      preseed,
    ]);

    const sysReg = fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/system.reg"), "utf8");
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\BITS\] 1700000000\n"Start"=dword:00000004/);
    assert.match(sysReg, /\[System\\\\CurrentControlSet\\\\Services\\\\fontcache\] 1700000000\n"Start"=dword:00000004/);

    const userReg = fs.readFileSync(path.join(workDir, "rootfs/tmp/wineprefix/user.reg"), "utf8");
    assert.doesNotMatch(userReg, /winemenubuilder/i);
    assert.match(userReg, /"KeepApp"="C:\\\\windows\\\\system32\\\\keep\.exe"/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("dxvk-guest-runner.c uses low-overhead default logging, wineserver -p prestart, and 3s explorer sleep readiness", () => {
  const runnerSrc = fs.readFileSync(path.join(REPO_ROOT, "scripts/dxvk-guest-runner.c"), "utf8");
  assert.match(runnerSrc, /DXVK_RUNNER_DEBUG/);
  assert.match(runnerSrc, /setenv\("FEX_WL_DEBUG", debug_mode \? "1" : "0", 1\)/);
  assert.match(runnerSrc, /setenv\("FEX_WASM_TRACE_SPIN", "0", 0\)/);
  assert.match(runnerSrc, /setenv\("FEX_VK_DEBUG", debug_mode \? "1" : "0", 1\)/);
  assert.match(runnerSrc, /"-all,trace\+explorer"/);
  assert.match(runnerSrc, /execl\("\/usr\/lib\/wine\/wineserver64", "wineserver64", "-f", "-p"/);
  assert.match(runnerSrc, /reason=sleep[23]/);
  assert.match(runnerSrc, /strcmp\(profile->name, "wow64-probe"\) == 0/);
  assert.match(runnerSrc, /app_timeout_sec = 1560;/);
  assert.match(runnerSrc, /parse_timeout_sec_from_file\("\/etc\/dxvk-runner-timeout", app_timeout_sec\)/);
  assert.match(runnerSrc, /"vulkan-readback"/);
  assert.match(runnerSrc, /\/usr\/local\/bin\/vulkan-readback-guest/);
  assert.match(runnerSrc, /\[SPLIT-PROC\] pid=%d comm=%s wchan=%s fd0=%s/);
});

test("assemble-wine-rootfs stages --d3d11-triangle into system32/d3d11_triangle.exe and records d3d11Triangle in manifest", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wine-rootfs-d3d11-tri-"));
  try {
    const triExe = path.join(tmpDir, "d3d11-tri.exe");
    const triBytes = Buffer.from("MZ-d3d11-triangle-pe");
    fs.writeFileSync(triExe, triBytes);
    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");

    execFileSync("python3", [
      path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
      "--work-dir",
      workDir,
      "--d3d11-triangle",
      triExe,
      "--manifest-out",
      manifestPath,
    ]);

    const staged = path.join(workDir, "rootfs/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe");
    assert.equal(fs.existsSync(staged), true);
    assert.deepEqual(fs.readFileSync(staged), triBytes);
    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.d3d11Triangle, "tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe");
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test("assemble-wine-rootfs supports --wineserver-wasm64 + --include-wow64 combo, WINESERVER passthrough, and rejects empty wineserver", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "wine-rootfs-ws-wow64-"));
  try {
    const debDir = path.join(tmpDir, "debs");
    fs.mkdirSync(debDir, { recursive: true });
    const i386Pkg = path.join(tmpDir, "pkg-i386");
    const i386Win = path.join(i386Pkg, "usr/lib/i386-linux-gnu/wine/i386-windows");
    fs.mkdirSync(i386Win, { recursive: true });
    fs.writeFileSync(path.join(i386Win, "kernel32.dll"), "MZ-I386-KERNEL32");
    fs.mkdirSync(path.join(i386Pkg, "DEBIAN"), { recursive: true });
    fs.writeFileSync(
      path.join(i386Pkg, "DEBIAN/control"),
      "Package: libwine-i386-test\nVersion: 9.0\nArchitecture: i386\nMaintainer: test\nDescription: test\n",
    );
    execFileSync("dpkg-deb", ["--build", i386Pkg, path.join(debDir, "libwine_9.0_i386.deb")], { stdio: "pipe" });

    const wsBin = path.join(tmpDir, "wineserver-wasm64");
    fs.writeFileSync(wsBin, Buffer.from("\x00asm\x01\x00\x00\x00MOCK-WS"));
    const workDir = path.join(tmpDir, "work");
    const manifestPath = path.join(tmpDir, "manifest.json");

    execFileSync(
      "python3",
      [
        path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
        "--work-dir",
        workDir,
        "--local-debs",
        debDir,
        "--include-wow64",
        "--wineserver-wasm64",
        wsBin,
        "--manifest-out",
        manifestPath,
      ],
      { stdio: "pipe" },
    );

    const manifest = JSON.parse(fs.readFileSync(manifestPath, "utf8"));
    assert.equal(manifest.includeWow64, true);
    assert.equal(manifest.wineserverWasm64, "usr/local/bin/wineserver-wasm64");
    assert.ok(manifest.wow64PeFiles.includes("usr/lib/i386-linux-gnu/wine/i386-windows/kernel32.dll"));

    const wrapperPath = path.join(workDir, "rootfs/usr/local/bin/wine-fast-run");
    const customWs = execFileSync("sh", [wrapperPath, "WINESERVER"], {
      encoding: "utf8",
      env: {
        PATH: process.env.PATH,
        WINELOADER: "/usr/bin/printenv",
        FEX_USE_WASM64_WINESERVER: "1",
        WINESERVER: "/custom/wineserver-override",
      },
    }).trim();
    assert.equal(customWs, "/custom/wineserver-override");

    const dllPath = execFileSync("sh", [wrapperPath, "WINEDLLPATH"], {
      encoding: "utf8",
      env: { PATH: process.env.PATH, WINELOADER: "/usr/bin/printenv" },
    }).trim();
    assert.equal(dllPath, "/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine");

    assert.equal(fs.statSync(path.join(workDir, "rootfs/var/cache/fontconfig")).isDirectory(), true);
    assert.equal(fs.statSync(path.join(workDir, "rootfs/tmp/fontconfig-cache")).mode & 0o1777, 0o1777);
    assert.equal(
      fs.readlinkSync(path.join(workDir, "rootfs/usr/lib/x86_64-linux-gnu/wine/i386-windows")),
      "../../i386-linux-gnu/wine/i386-windows",
    );

    const emptyWs = path.join(tmpDir, "empty-ws");
    fs.writeFileSync(emptyWs, "");
    assert.throws(() => {
      execFileSync(
        "python3",
        [
          path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
          "--work-dir",
          path.join(tmpDir, "work-bad"),
          "--wineserver-wasm64",
          emptyWs,
        ],
        { stdio: "pipe" },
      );
    });
    assert.throws(() => {
      execFileSync(
        "python3",
        [
          path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
          "--work-dir",
          path.join(tmpDir, "work-bad-dry"),
          "--wineserver-wasm64",
          emptyWs,
          "--dry-run",
        ],
        { stdio: "pipe" },
      );
    });
    assert.throws(() => {
      execFileSync(
        "python3",
        [
          path.join(REPO_ROOT, "scripts/assemble-wine-rootfs.py"),
          "--work-dir",
          path.join(tmpDir, "work-bad-ext4"),
          "--output-ext4",
          tmpDir,
          "--dry-run",
        ],
        { stdio: "pipe" },
      );
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
