// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

import {
  createNagaSpirvCompiler,
  lowerPushConstantsWgsl,
  sanitizeSpirvForWebGpu,
  splitCombinedImageSamplers,
} from "@wasys-dev/web-devices/gpu/naga-spirv-bridge.js";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");

function findNagaWasmPath() {
  const candidates = [
    process.env.NAGA_SPV_WGSL_WASM,
    path.resolve(REPO_ROOT, "../naga_spv_wgsl.wasm"),
    path.resolve(REPO_ROOT, "../../.swarm-tmp/naga_spv_wgsl.wasm"),
    path.resolve(REPO_ROOT, ".swarm-tmp/naga_spv_wgsl.wasm"),
  ].filter(Boolean);
  for (const p of candidates) {
    if (fs.existsSync(p)) return p;
  }
  return null;
}

function hasGlslang() {
  try {
    execFileSync("glslangValidator", ["--version"], { stdio: "ignore" });
    return true;
  } catch {
    return false;
  }
}

function compileGlslToSpirv(source, stage) {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "fex-naga-cube-"));
  try {
    const srcPath = path.join(tmpDir, `shader.${stage}`);
    const spvPath = path.join(tmpDir, "shader.spv");
    fs.writeFileSync(srcPath, source, "utf8");
    execFileSync("glslangValidator", ["-V", "-S", stage, srcPath, "-o", spvPath], {
      stdio: "pipe",
    });
    return fs.readFileSync(spvPath);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

test("NagaSpirvBridge compiles DXVK-style 3D Cube VS (cbuffer mat4 MVP + DrawParameters) and PS (combined sampler2D + Index 0) via naga_spv_wgsl.wasm", (t) => {
  const wasmPath = findNagaWasmPath();
  if (!wasmPath || !hasGlslang()) {
    t.skip("naga_spv_wgsl.wasm or glslangValidator unavailable");
    return;
  }
  const nagaCompile = createNagaSpirvCompiler(fs.readFileSync(wasmPath));

  // 1. D3D11 3D Cube VS with cbuffer MVP (mat4), pos(vec3), uv(vec2), color(vec3), and DrawParameters
  const cubeVsGlsl = `#version 450
#extension GL_ARB_shader_draw_parameters : require
layout(set = 0, binding = 0) uniform CubeCBuffer {
  mat4 uMvp;
} ubo;
layout(location = 0) in vec3 inPos;
layout(location = 1) in vec2 inUv;
layout(location = 2) in vec3 inColor;
layout(location = 0) out vec2 outUv;
layout(location = 1) out vec3 outColor;
void main() {
  float bv = float(gl_BaseVertexARB) * 0.0;
  gl_Position = ubo.uMvp * vec4(inPos + vec3(bv), 1.0);
  outUv = inUv;
  outColor = inColor;
}
`;
  const rawVsSpv = compileGlslToSpirv(cubeVsGlsl, "vert");
  const sanitizedVs = sanitizeSpirvForWebGpu(rawVsSpv);
  assert.ok(sanitizedVs.byteLength < rawVsSpv.byteLength, "DrawParameters must be stripped");
  const vsWgsl = lowerPushConstantsWgsl(nagaCompile(sanitizedVs)).wgsl;
  assert.match(vsWgsl, /@vertex/);
  assert.match(vsWgsl, /@group\(0\)\s+@binding\(0\)\s+var<uniform>/);
  assert.match(vsWgsl, /mat4x4<f32>/);
  assert.match(vsWgsl, /@builtin\(position\)/);

  // 2. D3D11 3D Cube PS with combined sampler2D (OpTypeImage + OpTypeSampler + OpSampledImage + OpImageSampleImplicitLod) + Index 0 (blend_src)
  const cubePsGlsl = `#version 450
layout(set = 0, binding = 1) uniform sampler2D uTex;
layout(location = 0) in vec2 inUv;
layout(location = 1) in vec3 inColor;
layout(location = 0, index = 0) out vec4 outColor;
void main() {
  vec4 texel = texture(uTex, inUv);
  outColor = vec4(texel.rgb * inColor, texel.a);
}
`;
  const rawPsSpv = compileGlslToSpirv(cubePsGlsl, "frag");
  const splitPs = splitCombinedImageSamplers(rawPsSpv);
  const sanitizedPs = sanitizeSpirvForWebGpu(splitPs);
  const psWgsl = lowerPushConstantsWgsl(nagaCompile(sanitizedPs)).wgsl;
  assert.match(psWgsl, /@fragment/);
  assert.match(psWgsl, /@group\(0\)\s+@binding\(1\)\s+var\s+\w+:\s+texture_2d<f32>/);
  assert.match(psWgsl, /@group\(0\)\s+@binding\(17\)\s+var\s+\w+:\s+sampler/);
  assert.match(psWgsl, /textureSample\(/);
  assert.doesNotMatch(psWgsl, /@blend_src/);
});
