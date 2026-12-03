import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';

const REPO_ROOT = path.resolve(import.meta.dirname, '..');
const BUILD_SCRIPT = path.join(REPO_ROOT, 'scripts', 'build-d3d11-triangle.py');
const ASSEMBLE_SCRIPT = path.join(REPO_ROOT, 'scripts', 'assemble-wine-rootfs.py');

function assertTrianglePeArtifacts(pePath) {
  assertPe32Plus(pePath);
  const objdumpOut = execFileSync('objdump', ['-p', '-h', '-d', pePath], { encoding: 'utf8' });
  assert.match(objdumpOut, /DLL Name:\s*KERNEL32\.dll/i);
  assert.match(objdumpOut, /DLL Name:\s*USER32\.dll/i);
  assert.match(objdumpOut, /CreateWindowExA/);
  assert.match(objdumpOut, /FlushFileBuffers/);
  assert.match(objdumpOut, /GetCurrentProcess/);
  assert.match(objdumpOut, /TerminateProcess/);
  assert.match(objdumpOut, /LoadLibraryA/);
  assert.match(objdumpOut, /GetProcAddress/);
  assert.match(objdumpOut, /SizeOfStackReserve\s+0000000000400000/i);
  assert.match(objdumpOut, /SizeOfStackCommit\s+0000000000040000/i);
  assert.match(objdumpOut, /\.pdata/);
  assert.match(objdumpOut, /Entry 3\s+[0-9a-f]+\s+[0-9a-f]+\s+Exception Directory \[\.pdata\]/i);
  assert.equal(/\(\s*bad\s*\)/i.test(objdumpOut), false, `${path.basename(pePath)} disassembly has (bad) instruction`);

  const raw = fs.readFileSync(pePath);
  for (const marker of [
    'DX11_CREATEWIN_OK',
    'DX11_DEVICE_OK',
    'DX11_SWAPCHAIN_OK',
    'DX11_SHADERS_OK',
    'DX11_FRAME0_OK',
    'DX11_FRAMES_OK',
    'd3d11.dll',
    'd3dcompiler_47.dll',
    'D3D11CreateDeviceAndSwapChain',
    'D3DCompile',
  ]) {
    assert.ok(raw.includes(marker), `missing marker ${marker} in ${path.basename(pePath)}`);
  }
  return objdumpOut;
}

function assertPe32Plus(pePath) {
  const buf = fs.readFileSync(pePath);
  assert.equal(buf.subarray(0, 2).toString('ascii'), 'MZ');
  const peOff = buf.readUInt32LE(0x3c);
  assert.equal(buf.subarray(peOff, peOff + 4).toString('ascii'), 'PE\0\0');
  const machine = buf.readUInt16LE(peOff + 4);
  assert.equal(machine, 0x8664, 'expected AMD64 COFF machine');
  const optMagic = buf.readUInt16LE(peOff + 24);
  assert.equal(optMagic, 0x020b, 'expected PE32+ optional header');
  const subsystem = buf.readUInt16LE(peOff + 24 + 68);
  assert.equal(subsystem, 3, 'expected IMAGE_SUBSYSTEM_WINDOWS_CUI');
}

test('build-d3d11-triangle.py produces valid normal and --no-draw Win64 PE32+ binaries', () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'd3d11-tri-test-'));
  try {
    const drawExe = path.join(tmpDir, 'd3d11-triangle.exe');
    const drawManifest = path.join(tmpDir, 'draw.json');
    execFileSync('python3', [BUILD_SCRIPT, '--output', drawExe, '--manifest-out', drawManifest], {
      stdio: 'pipe',
    });
    assertPe32Plus(drawExe);
    const mfDraw = JSON.parse(fs.readFileSync(drawManifest, 'utf8'));
    assert.equal(mfDraw.format, 'PE32+');
    assert.equal(mfDraw.machine, 'AMD64');
    assert.equal(mfDraw.noDraw, false);
    assert.deepEqual(mfDraw.clearRgb, [16, 32, 64]);
    assert.deepEqual(mfDraw.vertices, [
      [0.0, 0.6875, 1.0, 0.0, 0.0, 1.0],
      [0.6875, -0.6875, 0.0, 1.0, 0.0, 1.0],
      [-0.6875, -0.6875, 0.0, 0.0, 1.0, 1.0],
    ]);

    const noDrawExe = path.join(tmpDir, 'd3d11-triangle-nodraw.exe');
    const noDrawExe2 = path.join(tmpDir, 'd3d11-triangle-nodraw-2.exe');
    const noDrawManifest = path.join(tmpDir, 'nodraw.json');
    const noDrawManifest2 = path.join(tmpDir, 'nodraw-2.json');
    execFileSync(
      'python3',
      [BUILD_SCRIPT, '--output', noDrawExe, '--no-draw', '--hold-ms', '50', '--manifest-out', noDrawManifest],
      { stdio: 'pipe' }
    );
    execFileSync(
      'python3',
      [BUILD_SCRIPT, '--output', noDrawExe2, '--no-draw', '--hold-ms', '50', '--manifest-out', noDrawManifest2],
      { stdio: 'pipe' }
    );
    assertPe32Plus(noDrawExe);
    assert.equal(
      fs.readFileSync(noDrawExe).equals(fs.readFileSync(noDrawExe2)),
      true,
      'consecutive --no-draw builds should be byte-for-byte deterministic'
    );
    const mfNoDraw = JSON.parse(fs.readFileSync(noDrawManifest, 'utf8'));
    const mfNoDraw2 = JSON.parse(fs.readFileSync(noDrawManifest2, 'utf8'));
    assert.equal(mfNoDraw.noDraw, true);
    assert.equal(mfNoDraw.holdMs, 50);
    assert.match(mfNoDraw.sha256, /^[0-9a-f]{64}$/);
    assert.equal(mfNoDraw.sha256, mfNoDraw2.sha256);

    const objdumpDraw = assertTrianglePeArtifacts(drawExe);
    const objdumpNoDraw = assertTrianglePeArtifacts(noDrawExe);
    assert.notEqual(objdumpDraw, objdumpNoDraw, '--no-draw and draw objdump outputs should differ');
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});

test('assemble-wine-rootfs.py stages normal and --no-draw D3D9/D3D11 triangle PEs cleanly', () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'd3d11-tri-stage-'));
  try {
    const drawExe = path.join(tmpDir, 'd3d11-triangle.exe');
    const noDrawExe = path.join(tmpDir, 'd3d11-triangle-nodraw.exe');
    const d3d9DrawExe = path.join(tmpDir, 'd3d9-triangle.exe');
    const d3d9NoDrawExe = path.join(tmpDir, 'd3d9-triangle-nodraw.exe');
    execFileSync('python3', [BUILD_SCRIPT, '--output', drawExe], { stdio: 'pipe' });
    execFileSync('python3', [BUILD_SCRIPT, '--output', noDrawExe, '--no-draw', '--hold-ms', '50'], {
      stdio: 'pipe',
    });
    fs.writeFileSync(d3d9DrawExe, Buffer.from('MZ-D3D9-DRAW-STUB'));
    fs.writeFileSync(d3d9NoDrawExe, Buffer.from('MZ-D3D9-NODRAW-STUB'));

    // 1. Dry-run manifest records all four staged targets
    const dryWorkDir = path.join(tmpDir, 'work-dry');
    const dryManifest = path.join(tmpDir, 'dry-manifest.json');
    execFileSync(
      'python3',
      [
        ASSEMBLE_SCRIPT,
        '--work-dir',
        dryWorkDir,
        '--d3d9-triangle',
        d3d9DrawExe,
        '--d3d9-triangle-nodraw',
        d3d9NoDrawExe,
        '--d3d11-triangle',
        drawExe,
        '--d3d11-triangle-nodraw',
        noDrawExe,
        '--manifest-out',
        dryManifest,
        '--dry-run',
      ],
      { stdio: 'pipe' }
    );
    const dryReport = JSON.parse(fs.readFileSync(dryManifest, 'utf8'));
    assert.equal(dryReport.d3d9Triangle, 'tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe');
    assert.equal(
      dryReport.d3d9TriangleNodraw,
      'tmp/wineprefix/drive_c/windows/system32/d3d9_triangle_nodraw.exe'
    );
    assert.equal(dryReport.d3d11Triangle, 'tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe');
    assert.equal(
      dryReport.d3d11TriangleNodraw,
      'tmp/wineprefix/drive_c/windows/system32/d3d11_triangle_nodraw.exe'
    );

    // 2. Non-dry-run stages all four binaries into rootfs/tmp/wineprefix/... with 0o755
    const stageWorkDir = path.join(tmpDir, 'work-stage');
    const stageManifest = path.join(tmpDir, 'stage-manifest.json');
    execFileSync(
      'python3',
      [
        ASSEMBLE_SCRIPT,
        '--work-dir',
        stageWorkDir,
        '--d3d9-triangle',
        d3d9DrawExe,
        '--d3d9-triangle-nodraw',
        d3d9NoDrawExe,
        '--d3d11-triangle',
        drawExe,
        '--d3d11-triangle-nodraw',
        noDrawExe,
        '--manifest-out',
        stageManifest,
      ],
      { stdio: 'pipe' }
    );
    const stageReport = JSON.parse(fs.readFileSync(stageManifest, 'utf8'));
    for (const [manifestPath, srcPath] of [
      [stageReport.d3d9Triangle, d3d9DrawExe],
      [stageReport.d3d9TriangleNodraw, d3d9NoDrawExe],
      [stageReport.d3d11Triangle, drawExe],
      [stageReport.d3d11TriangleNodraw, noDrawExe],
    ]) {
      const stagedPath = path.join(stageWorkDir, 'rootfs', manifestPath);
      assert.equal(fs.readFileSync(stagedPath).equals(fs.readFileSync(srcPath)), true);
      assert.equal(fs.statSync(stagedPath).mode & 0o777, 0o755);
    }

    // 3. Passing a directory instead of a PE file fails cleanly
    assert.throws(() => {
      execFileSync(
        'python3',
        [
          ASSEMBLE_SCRIPT,
          '--work-dir',
          path.join(tmpDir, 'work-bad'),
          '--d3d11-triangle-nodraw',
          tmpDir,
        ],
        { stdio: 'pipe' }
      );
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
