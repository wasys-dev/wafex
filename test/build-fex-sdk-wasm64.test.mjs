// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const SCRIPT_PATH = path.join(REPO_ROOT, "scripts", "build-fex-sdk-wasm64.sh");

function setupFixtures(tmpDir) {
  const sdkRoot = path.join(tmpDir, "sdk");
  const sdkBin = path.join(sdkRoot, "bin");
  const materials = path.join(sdkRoot, "share/linux-wasm-dynamic-sdk/build-materials");
  const recipes = path.join(materials, "recipes");
  const startupSysroot = path.join(materials, "startup-sysroot/lib");
  const compilerBin = path.join(materials, "compiler/bin");
  fs.mkdirSync(sdkBin, { recursive: true });
  fs.mkdirSync(recipes, { recursive: true });
  fs.mkdirSync(startupSysroot, { recursive: true });
  fs.mkdirSync(compilerBin, { recursive: true });

  for (const tool of [
    path.join(sdkBin, "wasm-linux-dlopen-cc"),
    path.join(sdkBin, "wasm-linux-dlopen-c++"),
    path.join(compilerBin, "llvm-ar"),
    path.join(compilerBin, "llvm-ranlib"),
    path.join(compilerBin, "llvm-nm"),
    path.join(compilerBin, "wasm-ld"),
  ]) {
    fs.writeFileSync(tool, "#!/bin/sh\nexit 0\n", { mode: 0o755 });
  }
  fs.writeFileSync(path.join(recipes, "compiler.cfg"), "--target=wasm64-unknown-linux-musl\n-mabi=linux64\n");
  fs.writeFileSync(path.join(recipes, "compiler-cxx.cfg"), "--target=wasm64-unknown-linux-musl\n-mabi=linux64\n");
  fs.writeFileSync(path.join(startupSysroot, "wasm-linux-executable.rsp"), "--max-memory=17179869184\n");

  const fexSrc = path.join(tmpDir, "FEX-wasm");
  fs.mkdirSync(path.join(fexSrc, "Data/CMake"), { recursive: true });
  fs.writeFileSync(path.join(fexSrc, "CMakeLists.txt"), "# mock\n");
  fs.writeFileSync(path.join(fexSrc, "Data/CMake/toolchain_wasm64.cmake"), "# mock\n");

  const muslSrc = path.join(tmpDir, "musl");
  fs.mkdirSync(path.join(muslSrc, "arch/wasm32"), { recursive: true });

  const mockBin = path.join(tmpDir, "mock-bin");
  fs.mkdirSync(mockBin, { recursive: true });
  const cmakeLog = path.join(tmpDir, "cmake.log");
  fs.writeFileSync(
    path.join(mockBin, "cmake"),
    `#!/bin/sh\nprintf '%s\\n' "$*" >> ${JSON.stringify(cmakeLog)}\n`,
    { mode: 0o755 },
  );
  fs.writeFileSync(path.join(mockBin, "ninja"), "#!/bin/sh\nexit 0\n", { mode: 0o755 });

  return { sdkRoot, fexSrc, muslSrc, mockBin, cmakeLog };
}

test("build-fex-sdk-wasm64.sh wires --shared-guest-vfork and --borrowed-fork-musl-source", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w154-fex-sdk-"));
  const buildDir = fs.mkdtempSync(path.join("/tmp", "w154-fex-build-"));
  try {
    const { sdkRoot, fexSrc, muslSrc, mockBin, cmakeLog } = setupFixtures(tmpDir);
    const helpOut = execFileSync("bash", [SCRIPT_PATH, "--help"], { encoding: "utf8" });
    assert.match(helpOut, /--install-prefix PATH/);
    assert.match(helpOut, /--private-gui-bridge ON\|OFF/);
    assert.match(helpOut, /--shared-guest-vfork ON\|OFF/);
    assert.match(helpOut, /--borrowed-fork-musl-source PATH/);

    execFileSync(
      "bash",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--source-dir",
        fexSrc,
        "--build-dir",
        buildDir,
        "--software-mappings",
        "ON",
        "--private-code-arena",
        "ON",
        "--private-gui-bridge",
        "ON",
        "--shared-guest-vfork",
        "ON",
        "--borrowed-fork-musl-source",
        muslSrc,
        "--build-thunks",
        "OFF",
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${mockBin}:${process.env.PATH}` },
      },
    );

    const logText = fs.readFileSync(cmakeLog, "utf8");
    assert.match(logText, /-DCMAKE_INSTALL_PREFIX:PATH=\/usr\/local\b/);
    assert.match(logText, /-DFEX_WASM_SOFTWARE_MAPPINGS:BOOL=ON\b/);
    assert.match(logText, /-DFEX_WASM_PRIVATE_CODE_ARENA:BOOL=ON\b/);
    assert.match(logText, /-DFEX_WASM_PRIVATE_GUI_BRIDGE:BOOL=ON\b/);
    assert.match(logText, /-DFEX_WASM_SHARED_GUEST_VFORK:BOOL=ON\b/);
    assert.match(
      logText,
      new RegExp(`-DFEX_WASM_BORROWED_FORK_MUSL_SOURCE:PATH=${fs.realpathSync(muslSrc).replace(/[.*+?^${}()|[\]\\]/g, "\\$&")}`),
    );

    execFileSync(
      "bash",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--source-dir",
        fexSrc,
        "--build-dir",
        buildDir,
        "--install-prefix",
        "/opt/fex-emu",
        "--build-thunks",
        "OFF",
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${mockBin}:${process.env.PATH}` },
      },
    );
    const updatedLogText = fs.readFileSync(cmakeLog, "utf8");
    assert.match(updatedLogText, /-DCMAKE_INSTALL_PREFIX:PATH=\/opt\/fex-emu\b/);
    assert.match(updatedLogText, /-DCMAKE_PROJECT_FEX_INCLUDE:FILEPATH=.*cmake\/wasm64-sjlj-nolto\.cmake\b/);
    const sjljText = fs.readFileSync(path.join(REPO_ROOT, "cmake", "wasm64-sjlj-nolto.cmake"), "utf8");
    assert.match(sjljText, /FEXCore\/Source\/Utils\/LongJump\.cpp/);
    assert.match(sjljText, /Source\/Tools\/LinuxEmulation\/LinuxSyscalls\/Utils\/Threads\.cpp/);
    assert.match(sjljText, /-fno-lto/);

    const missingMusl = spawnSync(
      "bash",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--source-dir",
        fexSrc,
        "--build-dir",
        buildDir,
        "--software-mappings",
        "ON",
        "--private-code-arena",
        "ON",
        "--shared-guest-vfork",
        "ON",
        "--build-thunks",
        "OFF",
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${mockBin}:${process.env.PATH}` },
      },
    );
    assert.equal(missingMusl.status, 2);
    assert.match(missingMusl.stderr, /--borrowed-fork-musl-source/);

    const missingMappings = spawnSync(
      "bash",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--source-dir",
        fexSrc,
        "--build-dir",
        buildDir,
        "--shared-guest-vfork",
        "ON",
        "--borrowed-fork-musl-source",
        muslSrc,
        "--build-thunks",
        "OFF",
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${mockBin}:${process.env.PATH}` },
      },
    );
    assert.equal(missingMappings.status, 2);
    assert.match(missingMappings.stderr, /--software-mappings ON and --private-code-arena ON/);

    const badGuiBridge = spawnSync(
      "bash",
      [
        SCRIPT_PATH,
        "--sdk-root",
        sdkRoot,
        "--source-dir",
        fexSrc,
        "--build-dir",
        buildDir,
        "--private-gui-bridge",
        "INVALID",
        "--build-thunks",
        "OFF",
      ],
      {
        encoding: "utf8",
        env: { ...process.env, PATH: `${mockBin}:${process.env.PATH}` },
      },
    );
    assert.equal(badGuiBridge.status, 2);
    assert.match(badGuiBridge.stderr, /invalid private GUI bridge value/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
    fs.rmSync(buildDir, { recursive: true, force: true });
  }
});
