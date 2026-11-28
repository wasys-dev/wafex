// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

import { translateSpirvToWgsl } from "../runtime/private-gpu/SpirvToWgsl.js";

function compileGlslToSpirv(glsl, stage) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "spirv-test-"));
  try {
    const inFile = path.join(dir, `shader.${stage}`);
    const outFile = path.join(dir, `shader.${stage}.spv`);
    fs.writeFileSync(inFile, glsl, "utf8");
    execFileSync("/usr/bin/glslangValidator", ["-V", inFile, "-o", outFile], { stdio: "pipe" });
    return new Uint8Array(fs.readFileSync(outFile));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

test("vertex shader SPIR-V -> WGSL", () => {
  const vertGlsl = `#version 450
layout(location = 0) in vec3 in_pos;
layout(set = 0, binding = 0) uniform UBO {
  mat4 mvp;
} ubo;
layout(location = 0) out vec4 out_color;
void main() {
  gl_Position = ubo.mvp * vec4(in_pos, 1.0);
  out_color = vec4(normalize(in_pos), 1.0);
}
`;
  const spv = compileGlslToSpirv(vertGlsl, "vert");
  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, /@vertex/);
  assert.match(wgsl, /@group\(0\) @binding\(0\) var<uniform>/);
  assert.match(wgsl, /@location\(0\) in_pos: vec3<f32>/);
  assert.match(wgsl, /@builtin\(position\) gl_Position: vec4<f32>/);
  assert.match(wgsl, /@location\(0\) out_color: vec4<f32>/);
  assert.match(wgsl, /normalize\(/);
  assert.match(wgsl, /return out;/);
});

test("fragment shader SPIR-V -> WGSL", () => {
  const fragGlsl = `#version 450
layout(location = 0) in vec4 in_color;
layout(location = 0) out vec4 frag_color;
void main() {
  frag_color = clamp(in_color * 0.5, vec4(0.0), vec4(1.0));
}
`;
  const spv = compileGlslToSpirv(fragGlsl, "frag");
  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, /@fragment/);
  assert.match(wgsl, /@location\(0\) in_color: vec4<f32>/);
  assert.match(wgsl, /@location\(0\) frag_color: vec4<f32>/);
  assert.match(wgsl, /clamp\(/);
  assert.match(wgsl, /return out;/);
});

test("compute shader SPIR-V -> WGSL", () => {
  const compGlsl = `#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) buffer DataBuf {
  float data[];
} buf;
void main() {
  uint idx = gl_GlobalInvocationID.x;
  buf.data[idx] = float(idx) * 2.0 + 1.0;
}
`;
  const spv = compileGlslToSpirv(compGlsl, "comp");
  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, /@compute @workgroup_size\(64, 1, 1\)/);
  assert.match(wgsl, /@group\(0\) @binding\(0\) var<storage, read_write>/);
  assert.match(wgsl, /@builtin\(global_invocation_id\)/);
  assert.match(wgsl, /array<f32>/);
});

test("rejects malformed SPIR-V", () => {
  assert.throws(() => translateSpirvToWgsl(new Uint8Array([1, 2, 3, 4])), /invalid SPIR-V byte length/);
  assert.throws(() => translateSpirvToWgsl(new Uint8Array(20)), /bad SPIR-V magic/);
});
