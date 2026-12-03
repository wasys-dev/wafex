import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';

const REPO_ROOT = path.resolve(import.meta.dirname, '..');
const BUILD_SCRIPT = path.join(REPO_ROOT, 'scripts', 'build-d3d11-triangle.py');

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
    assert.equal(mfDraw.noDraw, false);
    assert.equal(mfDraw.vertices.length, 3);

    const noDrawExe = path.join(tmpDir, 'd3d11-triangle-nodraw.exe');
    const noDrawManifest = path.join(tmpDir, 'nodraw.json');
    execFileSync(
      'python3',
      [BUILD_SCRIPT, '--output', noDrawExe, '--no-draw', '--hold-ms', '50', '--manifest-out', noDrawManifest],
      { stdio: 'pipe' }
    );
    assertPe32Plus(noDrawExe);
    const mfNoDraw = JSON.parse(fs.readFileSync(noDrawManifest, 'utf8'));
    assert.equal(mfNoDraw.noDraw, true);
    assert.equal(mfNoDraw.holdMs, 50);

    const objdumpDraw = execFileSync('objdump', ['-p', '-h', '-d', drawExe], { encoding: 'utf8' });
    assert.match(objdumpDraw, /DLL Name:\s*KERNEL32\.dll/i);
    assert.match(objdumpDraw, /DLL Name:\s*USER32\.dll/i);
    assert.match(objdumpDraw, /CreateWindowExA/);
    assert.match(objdumpDraw, /FlushFileBuffers/);
    assert.match(objdumpDraw, /GetCurrentProcess/);
    assert.match(objdumpDraw, /TerminateProcess/);
    assert.match(objdumpDraw, /LoadLibraryA/);
    assert.match(objdumpDraw, /GetProcAddress/);
    assert.match(objdumpDraw, /SizeOfStackReserve\s+0000000000400000/i);
    assert.match(objdumpDraw, /SizeOfStackCommit\s+0000000000040000/i);
    assert.match(objdumpDraw, /\.pdata/);
    assert.match(objdumpDraw, /Entry 3\s+[0-9a-f]+\s+[0-9a-f]+\s+Exception Directory \[\.pdata\]/i);

    const rawDraw = fs.readFileSync(drawExe);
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
      assert.ok(rawDraw.includes(marker), `missing marker ${marker}`);
    }

    const disDraw = execFileSync('objdump', ['-d', drawExe], { encoding: 'utf8' });
    const disNoDraw = execFileSync('objdump', ['-d', noDrawExe], { encoding: 'utf8' });
    assert.notEqual(disDraw, disNoDraw, '--no-draw and draw disassemblies should differ');
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
