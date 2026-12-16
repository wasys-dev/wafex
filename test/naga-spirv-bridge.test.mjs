// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { execFileSync } from "node:child_process";

import {
  createIndexedDbWgslCache,
  createNagaSpirvCompiler,
  lowerPushConstantsWgsl,
  remapPushConstantGroupWgsl,
  sanitizeNonFiniteBitcastWgsl,
  sanitizeSpirvForWebGpu,
  splitCombinedImageSamplers,
} from "@wasys-dev/web-devices/gpu/naga-spirv-bridge.js";
import {
  compileSpirvToWgsl,
  createVulkanWebGPUExecutor,
  hashSpirvWords,
} from "@wasys-dev/web-devices/gpu/vulkan-webgpu-executor.js";

function findNagaWasmPath() {
  if (process.env.NAGA_SPV_WGSL_WASM) {
    return process.env.NAGA_SPV_WGSL_WASM;
  }
  const candidates = [
    path.resolve(import.meta.dirname, "../../naga-target/wasm32-unknown-unknown/release/naga_spv_wgsl.wasm"),
    "/symlink-mnt/s/VirtualHuman2026/repos/web86/FEX-exp/.swarm-tmp/x87-fwait/naga-target/wasm32-unknown-unknown/release/naga_spv_wgsl.wasm",
    "/symlink-mnt/s/VirtualHuman2026/repos/web86/FEX-exp/.swarm-tmp/naga_spv_wgsl.wasm",
  ];
  for (const p of candidates) {
    if (fs.existsSync(p)) return p;
  }
  throw new Error(`naga_spv_wgsl.wasm not found; searched: ${candidates.join(", ")}`);
}

function compileGlslToSpirv(source, ext) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "naga-spv-test-"));
  const inPath = path.join(dir, `shader.${ext}`);
  const outPath = path.join(dir, `shader.spv`);
  try {
    fs.writeFileSync(inPath, source, "utf8");
    execFileSync("/usr/bin/glslangValidator", ["-V", inPath, "-o", outPath], {
      stdio: "pipe",
    });
    return new Uint8Array(fs.readFileSync(outPath));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

const wasmBytes = fs.readFileSync(findNagaWasmPath());
const nagaCompile = createNagaSpirvCompiler(wasmBytes);

test("naga-wasm compiles complex vertex shader with UBO mat4 and vec3/vec2 attributes", () => {
  const vs = `#version 450
layout(set = 0, binding = 0) uniform UBO {
  mat4 mvp;
  vec4 tint;
} ubo;
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 0) out vec2 vUv;
layout(location = 1) out vec4 vTint;
void main() {
  gl_Position = ubo.mvp * vec4(aPos, 1.0);
  vUv = aUv;
  vTint = ubo.tint;
}
`;
  const spv = compileGlslToSpirv(vs, "vert");
  const { wgsl } = compileSpirvToWgsl(spv, { nagaCompile });
  assert.match(wgsl, /@vertex/);
  assert.match(wgsl, /@group\(0\)\s*@binding\(0\)/);
  assert.match(wgsl, /var<uniform>/);
  assert.match(wgsl, /mat4x4<f32>/);
  assert.match(wgsl, /@builtin\(position\)/);
});

test("naga-wasm compiles complex fragment shader with texture2D/sampler2D and for loop", () => {
  const fsSrc = `#version 450
layout(set = 0, binding = 1) uniform texture2D uTex;
layout(set = 0, binding = 2) uniform sampler uSamp;
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vTint;
layout(location = 0) out vec4 fragColor;
void main() {
  vec4 acc = vec4(0.0);
  for (int i = 0; i < 4; ++i) {
    float f = float(i) * 0.25;
    acc += texture(sampler2D(uTex, uSamp), vUv + vec2(f, 0.0)) * 0.25;
  }
  fragColor = acc * vTint;
}
`;
  const spv = compileGlslToSpirv(fsSrc, "frag");
  const { wgsl } = compileSpirvToWgsl(spv, { nagaCompile });
  assert.match(wgsl, /@fragment/);
  assert.match(wgsl, /texture_2d<f32>/);
  assert.match(wgsl, /sampler/);
  assert.match(wgsl, /loop\s*\{|for\s*\(/);
});

test("naga-wasm compiles compute shader with storage buffer and loop", () => {
  const cs = `#version 450
layout(local_size_x = 8, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0, std430) buffer Data {
  uint values[];
} buf;
void main() {
  uint idx = gl_GlobalInvocationID.x;
  uint sum = 0u;
  for (uint i = 0u; i < 4u; ++i) {
    sum += buf.values[idx] + i;
  }
  buf.values[idx] = sum;
}
`;
  const spv = compileGlslToSpirv(cs, "comp");
  const { wgsl } = compileSpirvToWgsl(spv, { nagaCompile });
  assert.match(wgsl, /@compute/);
  assert.match(wgsl, /@workgroup_size\(8,\s*1,\s*1\)/);
  assert.match(wgsl, /var<storage,\s*read_write>/);
});

test("naga-wasm rejects malformed SPIR-V cleanly", () => {
  const bad = new Uint8Array([0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08]);
  assert.throws(() => nagaCompile(bad), /naga spv parse error/);
});

test("splitCombinedImageSamplers splits sampler2D for naga-wasm and compiles vkcube shaders", () => {
  const fsCombined = `#version 450
layout(set = 0, binding = 1) uniform sampler2D uTex;
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;
void main() {
  fragColor = texture(uTex, vUv);
}
`;
  const spv = compileGlslToSpirv(fsCombined, "frag");
  const split = splitCombinedImageSamplers(spv);
  assert.notEqual(split.byteLength, spv.byteLength);
  const { wgsl } = compileSpirvToWgsl(spv, { nagaCompile });
  assert.match(wgsl, /@group\(0\)\s*@binding\(1\)/);
  assert.match(wgsl, /texture_2d<f32>/);
  assert.match(wgsl, /@group\(0\)\s*@binding\(17\)/);
  assert.match(wgsl, /sampler/);

  if (fs.existsSync("/usr/bin/vkcube")) {
    const bin = fs.readFileSync("/usr/bin/vkcube");
    const vkVs = bin.subarray(0x19940, 0x19940 + 1560);
    const vkFs = bin.subarray(0x19f60, 0x19f60 + 2644);
    if (
      vkVs.readUInt32LE(0) === 0x07230203 &&
      vkFs.readUInt32LE(0) === 0x07230203
    ) {
      const vsWgsl = nagaCompile(vkVs);
      const fsWgsl = nagaCompile(vkFs);
      assert.match(vsWgsl, /@vertex/);
      assert.match(fsWgsl, /@fragment/);
      assert.match(fsWgsl, /@group\(0\)\s*@binding\(1\)/);
      assert.match(fsWgsl, /@group\(0\)\s*@binding\(17\)/);
    }
  }
});

test("createIndexedDbWgslCache hydrates createVulkanWebGPUExecutor with in-memory fallback", async () => {
  const cache = createIndexedDbWgslCache("fex-wgsl-test-db");
  assert.equal(cache.backend, "memory");
  const vs = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", "vert");
  const hash = hashSpirvWords(vs);
  const preWgsl = "@vertex fn main() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }";
  await cache.set(hash, preWgsl);
  await cache.flush();
  assert.ok(cache.size() >= 1);
  assert.equal(await cache.get(hash), preWgsl);

  let nagaCalls = 0;
  const mockDevice = {
    queue: { submit() {}, writeBuffer() {} },
    createShaderModule: ({ code }) => ({ code }),
  };
  const exec = createVulkanWebGPUExecutor({
    device: mockDevice,
    persistentCache: cache,
    nagaCompile: () => {
      nagaCalls++;
      return preWgsl;
    },
  });
  await exec.ready;
  const res = compileSpirvToWgsl(vs, { cache: exec.wgslCache, persistentCache: cache, nagaCompile });
  assert.equal(res.cached, true);
  assert.equal(res.wgsl, preWgsl);
  assert.equal(nagaCalls, 0);
  exec.destroy();
});

test("lowerPushConstantsWgsl rewrites var<immediate>/var<push_constant> and compiles vkgears SPIR-V", () => {
  const sample = `@group(0) @binding(0) var<uniform> ubo: mat4x4<f32>;\nvar<push_constant> pc: vec4<f32>;\n`;
  const lowered = lowerPushConstantsWgsl(sample);
  assert.equal(lowered.pushConstantGroup, 1);
  assert.match(lowered.wgsl, /@group\(1\)\s*@binding\(0\)\s*var<uniform>\s+pc:\s*vec4<f32>;/);
  assert.equal(lowerPushConstantsWgsl(lowered.wgsl).pushConstantGroup, 1);

  if (fs.existsSync("/usr/bin/vkgears")) {
    const bin = fs.readFileSync("/usr/bin/vkgears");
    const fsSpv = bin.subarray(0xe060, 0xe060 + 380);
    const vsSpv = bin.subarray(0xe1e0, 0xe1e0 + 2288);
    if (fsSpv.readUInt32LE(0) === 0x07230203 && vsSpv.readUInt32LE(0) === 0x07230203) {
      const vsWgsl = nagaCompile(vsSpv);
      const fsWgsl = nagaCompile(fsSpv);
      assert.doesNotMatch(vsWgsl, /var<(?:immediate|push_constant)>/);
      assert.match(vsWgsl, /@group\(0\)\s*@binding\(0\)/);
      assert.match(vsWgsl, /@group\(1\)\s*@binding\(0\)\s*var<uniform>/);
      assert.match(fsWgsl, /@fragment/);
    }
  }
});

test("splitCombinedImageSamplers + lowerPushConstantsWgsl handles multi-sampler multi-set + push constants", () => {
  const spv = compileGlslToSpirv(
    `#version 450
layout(set = 0, binding = 1) uniform sampler2D texA;
layout(set = 1, binding = 2) uniform sampler2D texB;
layout(push_constant) uniform PC { vec4 tint; } pc;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 fragColor;
void main() {
  fragColor = (texture(texA, uv) + texture(texB, uv)) * pc.tint;
}
`,
    "frag",
  );
  const wgsl = nagaCompile(spv);
  assert.match(wgsl, /@group\(0\)\s*@binding\(1\)/);
  assert.match(wgsl, /@group\(0\)\s*@binding\(17\)/);
  assert.match(wgsl, /@group\(1\)\s*@binding\(2\)/);
  assert.match(wgsl, /@group\(1\)\s*@binding\(18\)/);
  assert.match(wgsl, /@group\(2\)\s*@binding\(0\)\s*var<uniform>/);
  assert.doesNotMatch(wgsl, /var<(?:immediate|push_constant)>/);
});

test("createNagaSpirvCompiler FNV-1a LRU cache hits on repeated compiles and evicts LRU", async () => {
  const { getCacheStats } = await import("@wasys-dev/web-devices/gpu/naga-spirv-bridge.js");
  const compiler = createNagaSpirvCompiler(wasmBytes, { maxCacheEntries: 2 });

  const spv1 = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(1.0); }\n", "vert");
  const spv2 = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(2.0); }\n", "vert");
  const spv3 = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(3.0); }\n", "vert");

  const w1a = compiler(spv1);
  const w1b = compiler(spv1);
  assert.equal(w1a, w1b);
  assert.deepEqual(compiler.getCacheStats(), { hits: 1, misses: 1, size: 1 });
  assert.deepEqual(getCacheStats(), { hits: 1, misses: 1, size: 1 });

  compiler(spv2);
  compiler(spv1); // touch spv1 so spv2 is LRU
  compiler(spv3); // evicts spv2
  assert.deepEqual(compiler.getCacheStats(), { hits: 2, misses: 3, size: 2 });

  // Unaligned Uint8Array view over spv1 must also hit MRU/LRU cache cleanly.
  const padded = new Uint8Array(spv1.byteLength + 1);
  padded.set(spv1, 1);
  const w1c = compiler(padded.subarray(1));
  assert.equal(w1c, w1a);
  assert.deepEqual(compiler.getCacheStats(), { hits: 3, misses: 3, size: 2 });

  // ArrayBuffer and Uint32Array views over spv1 also hit cache cleanly, and getCacheStats returns a copy.
  const abCopy = spv1.slice().buffer;
  assert.equal(compiler(abCopy), w1a);
  assert.equal(compiler(new Uint32Array(abCopy)), w1a);
  const snap = getCacheStats();
  assert.deepEqual(snap, { hits: 5, misses: 3, size: 2 });
  snap.hits = 999;
  assert.deepEqual(getCacheStats(), { hits: 5, misses: 3, size: 2 });
});

test("createNagaSpirvCompiler aligned Uint32Array/ArrayBuffer/Uint8Array cache hits avoid extra Uint8Array copies and isolate caller mutations", () => {
  const compiler = createNagaSpirvCompiler(wasmBytes, { maxCacheEntries: 4 });
  const spv = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.5); }\n", "vert");
  const u32 = new Uint32Array(spv.buffer, spv.byteOffset, spv.byteLength >>> 2);

  // First compile via Uint32Array (miss)
  const expectedWgsl = compiler(u32);
  assert.deepEqual(compiler.getCacheStats(), { hits: 0, misses: 1, size: 1 });

  // Mutate a copy after caching to ensure cached entry owns its bytes.
  const mutableCopy = spv.slice();
  assert.equal(compiler(mutableCopy), expectedWgsl);
  mutableCopy.fill(0);
  assert.equal(compiler(u32), expectedWgsl);
  assert.equal(compiler(spv.buffer.slice(spv.byteOffset, spv.byteOffset + spv.byteLength)), expectedWgsl);

  // Unaligned view of the exact same SPIR-V bytes must hash identically and hit the cache.
  const unalignedBuf = new Uint8Array(spv.byteLength + 3);
  unalignedBuf.set(spv, 3);
  assert.equal(compiler(unalignedBuf.subarray(3)), expectedWgsl);
  assert.deepEqual(compiler.getCacheStats(), { hits: 4, misses: 1, size: 1 });
});

test("createNagaSpirvCompiler maxCacheEntries=1 eviction, stress cycling, and invalid input isolation", () => {
  const compiler = createNagaSpirvCompiler(wasmBytes, { maxCacheEntries: 3 });
  const baseSpv = compileGlslToSpirv(
    "#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(0.25, 0.5, 0.75, 1.0); }\n",
    "frag",
  );
  const baseWords = new Uint32Array(baseSpv.buffer, baseSpv.byteOffset, baseSpv.byteLength >>> 2);
  const patchIdx = baseWords.indexOf(0x3e800000);
  assert.ok(patchIdx > 5);

  const variants = [];
  for (let i = 0; i < 8; i++) {
    const copy = new Uint8Array(baseSpv);
    const w = new Uint32Array(copy.buffer, copy.byteOffset, copy.byteLength >>> 2);
    w[patchIdx] = (0x3f000000 + i * 0x10000) >>> 0;
    variants.push(copy);
  }

  // Compile all 8 variants -> bounded at size 3
  const outputs = variants.map((v) => compiler(v));
  assert.deepEqual(compiler.getCacheStats(), { hits: 0, misses: 8, size: 3 });

  // Last 3 variants (5, 6, 7) are still cached; earlier ones were evicted
  assert.equal(compiler(variants[5]), outputs[5]);
  assert.equal(compiler(variants[6]), outputs[6]);
  assert.equal(compiler(variants[7]), outputs[7]);
  assert.deepEqual(compiler.getCacheStats(), { hits: 3, misses: 8, size: 3 });

  // Invalid input throws without changing cache size or hit count
  assert.throws(() => compiler(new Uint8Array(12)));
  assert.deepEqual(compiler.getCacheStats(), { hits: 3, misses: 9, size: 3 });
});

test("splitCombinedImageSamplers rewrites SPIR-V 1.6 OpEntryPoint interface vars and OpName targets", async () => {
  const { splitCombinedImageSamplers } = await import("@wasys-dev/web-devices/gpu/naga-spirv-bridge.js");
  // Minimal SPIR-V 1.6 module with OpEntryPoint listing combined var %8 and OpName %8 "tex"
  const enc = (op, wc) => ((wc & 0xffff) << 16) | (op & 0xffff);
  const words = [
    0x07230203, 0x00010600, 0, 10, 0,
    enc(15, 6), 4, 1, 0x6e69616d, 0, 8,     // OpEntryPoint Fragment %1 "main" %8
    enc(5, 3), 8, 0x00786574,               // OpName %8 "tex"
    enc(71, 4), 8, 34, 0,                   // OpDecorate %8 DescriptorSet 0
    enc(71, 4), 8, 33, 2,                   // OpDecorate %8 Binding 2
    enc(25, 9), 5, 2, 1, 0, 0, 0, 1, 0,     // OpTypeImage %5 ...
    enc(27, 3), 6, 5,                       // OpTypeSampledImage %6 %5
    enc(32, 4), 7, 0, 6,                    // OpTypePointer %7 UniformConstant %6
    enc(59, 4), 7, 8, 0,                    // OpVariable %7 %8 UniformConstant
    enc(54, 5), 3, 1, 0, 4,                 // OpFunction %1
    enc(61, 4), 6, 9, 8,                    // OpLoad %6 %9 %8
    enc(56, 1),                             // OpFunctionEnd
  ];
  const spv = new Uint8Array(new Uint32Array(words).buffer);
  const out = splitCombinedImageSamplers(spv);
  const outWords = new Uint32Array(out.buffer, out.byteOffset, out.byteLength >>> 2);

  let idx = 5;
  let epIface = null;
  let nameTarget = null;
  while (idx < outWords.length) {
    const wc = outWords[idx] >>> 16;
    const op = outWords[idx] & 0xffff;
    if (op === 15) epIface = Array.from(outWords.subarray(idx + 5, idx + wc));
    if (op === 5) nameTarget = outWords[idx + 1];
    idx += wc;
  }
  assert.ok(epIface && epIface.length === 2, `expected 2 split interface ids, got ${JSON.stringify(epIface)}`);
  assert.ok(!epIface.includes(8), "dangling combined var %8 remained in OpEntryPoint");
  assert.equal(nameTarget, epIface[0]);
});

test("sanitizeSpirvForWebGpu rewrites PointSize and DemoteToHelperInvocation for naga-wasm", () => {
  const compiler = createNagaSpirvCompiler(fs.readFileSync(findNagaWasmPath()));
  const enc = (op, wc) => ((wc & 0xffff) << 16) | (op & 0xffff);
  // Vertex shader writing BuiltIn Position + BuiltIn PointSize
  const vsWords = [
    0x07230203, 0x00010500, 0, 20, 0,
    enc(17, 2), 1,                          // OpCapability Shader
    enc(14, 3), 0, 1,                       // OpMemoryModel Logical GLSL450
    enc(15, 7), 0, 1, 0x6e69616d, 0, 10, 11,// OpEntryPoint Vertex %1 "main" %10 %11
    enc(71, 4), 10, 11, 0,                  // OpDecorate %10 BuiltIn Position
    enc(71, 4), 11, 11, 1,                  // OpDecorate %11 BuiltIn PointSize
    enc(19, 2), 2,                          // OpTypeVoid %2
    enc(33, 3), 3, 2,                       // OpTypeFunction %3 %2
    enc(22, 3), 4, 32,                      // OpTypeFloat %4 32
    enc(23, 4), 5, 4, 4,                    // OpTypeVector %5 %4 4
    enc(32, 4), 6, 3, 5,                    // OpTypePointer %6 Output %5
    enc(32, 4), 7, 3, 4,                    // OpTypePointer %7 Output %4
    enc(43, 4), 4, 8, 0x3f800000,           // OpConstant %4 %8 1.0
    enc(44, 7), 5, 9, 8, 8, 8, 8,           // OpConstantComposite %5 %9 (1,1,1,1)
    enc(59, 4), 6, 10, 3,                   // OpVariable %6 %10 Output
    enc(59, 4), 7, 11, 3,                   // OpVariable %7 %11 Output
    enc(54, 5), 2, 1, 0, 3,                 // OpFunction %2 %1 None %3
    enc(248, 2), 12,                        // OpLabel %12
    enc(62, 3), 10, 9,                      // OpStore %10 %9
    enc(62, 3), 11, 8,                      // OpStore %11 %8
    enc(253, 1),                            // OpReturn
    enc(56, 1),                             // OpFunctionEnd
  ];
  const vsWgsl = compiler(new Uint8Array(new Uint32Array(vsWords).buffer));
  assert.match(vsWgsl, /@vertex/);
  assert.doesNotMatch(vsWgsl, /PointSize/);

  // Fragment shader using DemoteToHelperInvocation (5379/5380) + OpIsHelperInvocationEXT (5381) + trailing OpBranch
  const fsWords = [
    0x07230203, 0x00010500, 0, 20, 0,
    enc(17, 2), 1,                          // OpCapability Shader
    enc(17, 2), 5379,                       // OpCapability DemoteToHelperInvocation
    // "SPV_EXT_demote_to_helper_invocation\0" = 36 bytes = 9 words
    enc(10, 10), 0x5f565053, 0x5f545845, 0x6f6d6564, 0x745f6574, 0x65685f6f, 0x7265706c, 0x766e695f, 0x7461636f, 0x006e6f69,
    enc(14, 3), 0, 1,                       // OpMemoryModel Logical GLSL450
    enc(15, 6), 4, 1, 0x6e69616d, 0, 10,    // OpEntryPoint Fragment %1 "main" %10
    enc(16, 3), 1, 7,                       // OpExecutionMode %1 OriginUpperLeft
    enc(71, 4), 10, 30, 0,                  // OpDecorate %10 Location 0
    enc(19, 2), 2,                          // OpTypeVoid %2
    enc(33, 3), 3, 2,                       // OpTypeFunction %3 %2
    enc(22, 3), 4, 32,                      // OpTypeFloat %4 32
    enc(23, 4), 5, 4, 4,                    // OpTypeVector %5 %4 4
    enc(32, 4), 6, 3, 5,                    // OpTypePointer %6 Output %5
    enc(20, 2), 7,                          // OpTypeBool %7
    enc(41, 3), 7, 8,                       // OpConstantTrue %7 %8
    enc(59, 4), 6, 10, 3,                   // OpVariable %6 %10 Output
    enc(54, 5), 2, 1, 0, 3,                 // OpFunction %2 %1 None %3
    enc(248, 2), 12,                        // OpLabel %12
    enc(5381, 3), 7, 16,                    // OpIsHelperInvocationEXT %7 %16
    enc(247, 3), 15, 13,                    // OpSelectionMerge %15 None
    enc(250, 4), 16, 14, 15,                // OpBranchConditional %16 %14 %15
    enc(248, 2), 14,                        // OpLabel %14
    enc(5380, 1),                           // OpDemoteToHelperInvocation
    enc(249, 2), 15,                        // OpBranch %15 (must be skipped!)
    enc(248, 2), 15,                        // OpLabel %15
    enc(253, 1),                            // OpReturn
    enc(56, 1),                             // OpFunctionEnd
  ];
  const fsWgsl = compiler(new Uint8Array(new Uint32Array(fsWords).buffer));
  assert.match(fsWgsl, /@fragment/);
  assert.match(fsWgsl, /discard;/);

  // Fragment shader using BuiltIn PointCoord (16) via both OpLoad and OpAccessChain
  const pcWords = [
    0x07230203, 0x00010500, 0, 25, 0,
    enc(17, 2), 1,                          // OpCapability Shader
    enc(14, 3), 0, 1,                       // OpMemoryModel Logical GLSL450
    enc(15, 6), 4, 1, 0x6e69616d, 0, 10,    // OpEntryPoint Fragment %1 "main" %10
    enc(16, 3), 1, 7,                       // OpExecutionMode %1 OriginUpperLeft
    enc(71, 4), 10, 11, 16,                 // OpDecorate %10 BuiltIn PointCoord
    enc(19, 2), 2,                          // OpTypeVoid %2
    enc(33, 3), 3, 2,                       // OpTypeFunction %3 %2
    enc(22, 3), 4, 32,                      // OpTypeFloat %4 32
    enc(23, 4), 5, 4, 2,                    // OpTypeVector %5 %4 2
    enc(32, 4), 6, 1, 5,                    // OpTypePointer %6 Input %5
    enc(32, 4), 7, 1, 4,                    // OpTypePointer %7 Input %4
    enc(21, 4), 8, 32, 0,                   // OpTypeInt %8 32 0
    enc(43, 4), 8, 9, 0,                    // OpConstant %8 %9 0
    enc(59, 4), 6, 10, 1,                   // OpVariable %6 %10 Input
    enc(54, 5), 2, 1, 0, 3,                 // OpFunction %2 %1 None %3
    enc(248, 2), 12,                        // OpLabel %12
    enc(61, 4), 5, 13, 10,                  // OpLoad %5 %13 %10
    enc(65, 5), 7, 14, 10, 9,               // OpAccessChain %7 %14 %10 %9
    enc(61, 4), 4, 15, 14,                  // OpLoad %4 %15 %14
    enc(253, 1),                            // OpReturn
    enc(56, 1),                             // OpFunctionEnd
  ];
  const pcWgsl = compiler(new Uint8Array(new Uint32Array(pcWords).buffer));
  assert.match(pcWgsl, /@fragment/);
  assert.doesNotMatch(pcWgsl, /PointCoord/);
});

test("lowerPushConstantsWgsl avoids colliding with D3D11 @group(0)/@group(1) bindings and remaps cleanly", () => {
  const wgsl = [
    "@group(0) @binding(0) var<uniform> cb0 : vec4<f32>;",
    "@group(1) @binding(0) var<uniform> cb1 : vec4<f32>;",
    "var<push_constant> pc : vec4<f32>;",
    "@vertex fn main() -> @builtin(position) vec4<f32> { return cb0 + cb1 + pc; }",
  ].join("\n");

  const lowered = lowerPushConstantsWgsl(wgsl);
  assert.equal(lowered.pushConstantGroup, 2);
  assert.match(lowered.wgsl, /\/\* wasm_push_const \*\/ @group\(2\) @binding\(0\)/);

  const remapped = remapPushConstantGroupWgsl(lowered.wgsl, 2, 3);
  assert.match(remapped, /\/\* wasm_push_const \*\/ @group\(3\) @binding\(0\)/);
  assert.match(remapped, /\/\/ wasm_push_group=3/);
});

test("createNagaSpirvCompiler handles large SPIR-V memory.grow, invalid SPIR-V recovery, and multi-round IndexedDB cache", async () => {
  const wasmBytes = fs.readFileSync(findNagaWasmPath());
  const compiler = createNagaSpirvCompiler(wasmBytes, { maxCacheEntries: 4 });

  // 1. Compile a valid large (>128 KiB) GLSL vertex shader to exercise Wasm buffer growth
  const lines = ["#version 450", "void main() {", "  vec4 v = vec4(0.0);"];
  for (let i = 0; i < 3000; i++) {
    lines.push(`  v += vec4(0.0001);`);
  }
  lines.push("  gl_Position = v;", "}");
  const largeWords = compileGlslToSpirv(lines.join("\n"), "vert");
  assert.ok(largeWords.byteLength > 128 * 1024);

  const largeWgsl = compiler(largeWords);
  assert.match(largeWgsl, /@vertex/);
  assert.equal(compiler.getCacheStats().misses, 1);

  // 2. Invalid SPIR-V throws cleanly without poisoning LRU cache; valid compile still succeeds after
  const badSpv = new Uint32Array([0x07230203, 0x00010000, 0, 10, 0, (4 << 16) | 9999]);
  assert.throws(() => compiler(badSpv));
  const largeWgslHit = compiler(largeWords);
  assert.equal(largeWgslHit, largeWgsl);
  assert.equal(compiler.getCacheStats().hits, 1);

  // 3. IndexedDB cache recovers from transient open failure, persists across close/reopen rounds, and ignores non-string writes
  const origIdb = globalThis.indexedDB;
  const backing = new Map();
  let openAttempts = 0;
  let dbCloseCalls = 0;
  globalThis.indexedDB = {
    open() {
      openAttempts += 1;
      const req = { result: null, error: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        if (openAttempts === 1) {
          req.error = new Error("transient IDB open failure");
          req.onerror?.();
          return;
        }
        const db = {
          objectStoreNames: { contains: () => true },
          close() {
            dbCloseCalls += 1;
          },
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              objectStore() {
                return {
                  put(row) {
                    backing.set(row.hash, row.wgsl);
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                  get(key) {
                    const gReq = { result: backing.has(key) ? { hash: key, wgsl: backing.get(key) } : undefined, onsuccess: null, onerror: null };
                    queueMicrotask(() => gReq.onsuccess?.());
                    return gReq;
                  },
                  getAll() {
                    const rows = [...backing.entries()].map(([hash, wgsl]) => ({ hash, wgsl }));
                    const aReq = { result: rows, onsuccess: null, onerror: null };
                    queueMicrotask(() => aReq.onsuccess?.());
                    return aReq;
                  },
                };
              },
            };
            return tx;
          },
        };
        req.result = db;
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const cache1 = createIndexedDbWgslCache("test-multi-round");
    assert.equal(await cache1.get("missing"), undefined); // triggers transient open failure #1
    await cache1.set("h1", largeWgsl); // retries open #2 and persists
    await cache1.set(123, "bad-key"); // ignored safely
    assert.equal(cache1.size(), 1);
    await cache1.close();
    assert.equal(dbCloseCalls, 1);

    const cache2 = createIndexedDbWgslCache("test-multi-round");
    const loaded = new Map();
    const count = await cache2.loadAll(loaded);
    assert.equal(count, 1);
    assert.equal(loaded.get("h1"), largeWgsl);
    await cache2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("sanitizeNonFiniteBitcastWgsl rewrites NaN/Inf literal bitcasts and heals cached IndexedDB WGSL", async () => {
  const input =
    "fn main() -> vec4<f32> {\n" +
    "  let a = bitcast<f32>(4294967295u);\n" +
    "  let b = bitcast<f32>(0x7f800000u);\n" +
    "  let c = bitcast<f32>(-1);\n" +
    "  let d = bitcast<f32>(1065353216u);\n" +
    "  return vec4<f32>(a, b, c, d);\n" +
    "}\n";
  const out = sanitizeNonFiniteBitcastWgsl(input);
  assert.ok(out.startsWith("fn _fex_bitcast_u32_f32(v: u32) -> f32"));
  assert.ok(out.includes("_fex_bitcast_u32_f32(4294967295u)"));
  assert.ok(out.includes("_fex_bitcast_u32_f32(2139095040u)"));
  assert.ok(out.includes("let d = bitcast<f32>(1065353216u);"));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out), out);
  assert.equal(sanitizeNonFiniteBitcastWgsl("let x = 1.0;"), "let x = 1.0;");

  const origIdb = globalThis.indexedDB;
  const rows = new Map([["bad", { hash: "bad", wgsl: "let x = bitcast<f32>(4294967295u);" }]]);
  globalThis.indexedDB = {
    open() {
      const req = { onsuccess: null, onerror: null, onupgradeneeded: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            return {
              ...tx,
              objectStore() {
                return {
                  get(key) {
                    const g = { onsuccess: null, onerror: null };
                    queueMicrotask(() => {
                      g.result = rows.get(key);
                      g.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return g;
                  },
                  getAll() {
                    const g = { onsuccess: null, onerror: null };
                    queueMicrotask(() => {
                      g.result = [...rows.values()];
                      g.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return g;
                  },
                };
              },
            };
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };
  try {
    const c1 = createIndexedDbWgslCache("w136-heal-wgsl");
    const got = await c1.get("bad");
    assert.ok(got.includes("_fex_bitcast_u32_f32(4294967295u)"));
    const hydrated = new Map();
    await c1.loadAll(hydrated);
    assert.ok(hydrated.get("bad").includes("_fex_bitcast_u32_f32(4294967295u)"));
    await c1.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("sanitizeNonFiniteBitcastWgsl handles vector NaN/Inf bitcasts, const div/rem by zero, and derivative_uniformity", () => {
  const input =
    "fn main(uv: vec2<f32>, t: texture_2d<f32>, s: sampler) -> vec4<f32> {\n" +
    "  let v2 = bitcast<vec2<f32>>(vec2<u32>(4294967295u, 0u));\n" +
    "  let v3 = bitcast<vec3<f32>>(vec3(0x7f800000u));\n" +
    "  let v4 = bitcast<vec4<f32>>(vec4<i32>(-1, 0, 0, 1065353216));\n" +
    "  let v4ok = bitcast<vec4<f32>>(vec4<u32>(1065353216u, 0u, 0u, 1065353216u));\n" +
    "  let fz = 0.0 / 0.0;\n" +
    "  let uz = 0u / 0u;\n" +
    "  let iz = 1 - 1 / 0;\n" +
    "  let rz = 5u % 0u;\n" +
    "  let okDiv = 1.0 / 0.5;\n" +
    "  let tex = textureSample(t, s, uv);\n" +
    "  let dx = dpdx(uv.x);\n" +
    "  return tex + vec4<f32>(v2.x, v3.x, v4.x, v4ok.x) + vec4<f32>(fz, f32(uz + rz), f32(iz), okDiv + dx);\n" +
    "}\n";

  const out = sanitizeNonFiniteBitcastWgsl(input);
  assert.ok(out.startsWith("diagnostic(off, derivative_uniformity);\n"));
  assert.ok(out.includes("fn _fex_bitcast_u32x2_f32x2(v: vec2<u32>) -> vec2<f32>"));
  assert.ok(out.includes("fn _fex_bitcast_u32x3_f32x3(v: vec3<u32>) -> vec3<f32>"));
  assert.ok(out.includes("fn _fex_bitcast_u32x4_f32x4(v: vec4<u32>) -> vec4<f32>"));
  assert.ok(out.includes("_fex_bitcast_u32x2_f32x2(vec2<u32>(4294967295u, 0u))"));
  assert.ok(out.includes("_fex_bitcast_u32x3_f32x3(vec3<u32>(2139095040u))"));
  assert.ok(out.includes("_fex_bitcast_u32x4_f32x4(vec4<u32>(4294967295u, 0u, 0u, 1065353216u))"));
  assert.ok(out.includes("let v4ok = bitcast<vec4<f32>>(vec4<u32>(1065353216u, 0u, 0u, 1065353216u));"));
  assert.ok(out.includes("_fex_div_f32(0.0, 0.0)"));
  assert.ok(out.includes("_fex_div_u32(0u, 0u)"));
  assert.ok(out.includes("1 - _fex_div_i32(1, 0)"));
  assert.ok(out.includes("_fex_rem_u32(5u, 0u)"));
  assert.ok(out.includes("let okDiv = 1.0 / 0.5;"));
  // Idempotent on second pass
  assert.equal(sanitizeNonFiniteBitcastWgsl(out), out);
});

test("sanitizeNonFiniteBitcastWgsl places diagnostic(off, derivative_uniformity) on line 1 before _fex_bitcast_u32_f32", () => {
  const combined =
    "fn frag(uv: vec2<f32>, t: texture_2d<f32>, s: sampler) -> vec4<f32> {\n" +
    "  let m = bitcast<f32>(4294967295u);\n" +
    "  return textureSample(t, s, uv) + vec4<f32>(m);\n" +
    "}\n";
  const out = sanitizeNonFiniteBitcastWgsl(combined);
  const lines = out.split("\n");
  assert.equal(lines[0], "diagnostic(off, derivative_uniformity);");
  assert.ok(lines[1].startsWith("fn _fex_bitcast_u32_f32("));
  assert.ok(out.includes("_fex_bitcast_u32_f32(4294967295u)"));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out), out);

  // Also when diagnostic(...) already exists before a later bitcast rewrite: helper must stay after diagnostic(...)
  const preDiag =
    "diagnostic(off, derivative_uniformity);\n" +
    "fn frag2() -> f32 { return bitcast<f32>(4294967295u); }\n";
  const out2 = sanitizeNonFiniteBitcastWgsl(preDiag);
  const lines2 = out2.split("\n");
  assert.equal(lines2[0], "diagnostic(off, derivative_uniformity);");
  assert.ok(lines2[1].startsWith("fn _fex_bitcast_u32_f32("));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out2), out2);

  // Also with leading enable directive + .0/.0 div-by-zero + f16 (0.0h untouched):
  // diagnostic(...) and enable f16; must BOTH precede injected fn helpers!
  const withEnable =
    "// header comment\n" +
    "enable f16;\n" +
    "fn frag3(uv: vec2<f32>, t: texture_2d<f32>, s: sampler) -> vec4<f32> {\n" +
    "  let a = .0 / .0;\n" +
    "  let b = 1.0 / .0;\n" +
    "  let h = 0.0h / 0.0h;\n" +
    "  return textureSample(t, s, uv) + vec4<f32>(a + b + f32(h));\n" +
    "}\n";
  const out3 = sanitizeNonFiniteBitcastWgsl(withEnable);
  const lines3 = out3.split("\n");
  assert.equal(lines3[0], "diagnostic(off, derivative_uniformity);");
  assert.equal(lines3[1], "// header comment");
  assert.equal(lines3[2], "enable f16;");
  assert.ok(lines3[3].startsWith("fn _fex_div_f32("));
  assert.ok(out3.includes("_fex_div_f32(.0, .0)"));
  assert.ok(out3.includes("_fex_div_f32(1.0, .0)"));
  assert.ok(out3.includes("let h = 0.0h / 0.0h;"));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out3), out3);
});

test("lowerPushConstantsWgsl and remapPushConstantGroupWgsl handle inline wasm_push_const, @binding/@group order, and invalid group guards", () => {
  // 1. Inline /* wasm_push_const */ without // wasm_push_group=N (e.g. from SpirvToWgsl)
  const inlineWgsl = `/* wasm_push_const */ @binding(0) @group(2) var<uniform> pc: vec4<f32>;`;
  const loweredInline = lowerPushConstantsWgsl(inlineWgsl);
  assert.equal(loweredInline.pushConstantGroup, 2);

  // 2. Remap tagged @binding(0) @group(2) -> @group(5) @binding(0)
  const remapped = remapPushConstantGroupWgsl(inlineWgsl, 2, 5);
  assert.match(remapped, /\/\* wasm_push_const \*\/ @group\(5\) @binding\(0\)/);
  assert.match(remapped, /\/\/ wasm_push_group=5/);

  // 3. Re-lower after remap must report new group 5
  assert.equal(lowerPushConstantsWgsl(remapped).pushConstantGroup, 5);

  // 4. Untagged reversed @binding(0) @group(1) var<uniform> remapping
  const untagged = `@binding(0) @group(1) var<uniform> pc2: vec4<f32>;`;
  const remappedUntagged = remapPushConstantGroupWgsl(untagged, 1, 3);
  assert.match(remappedUntagged, /\/\* wasm_push_const \*\/ @group\(3\) @binding\(0\)/);

  // 5. Invalid newGroup (-1 / null) is a safe no-op
  assert.equal(remapPushConstantGroupWgsl(inlineWgsl, 2, -1), inlineWgsl);
  assert.equal(remapPushConstantGroupWgsl(inlineWgsl, 2, null), inlineWgsl);
});

test("sanitizeSpirvForWebGpu strips DrawParameters capability/extension/BuiltIn BaseVertex so naga compiles DXVK VS", () => {
  const vs = `#version 450
#extension GL_ARB_shader_draw_parameters : require
layout(location = 0) in vec2 aPos;
layout(location = 0) out vec4 vColor;
void main() {
  float bv = float(gl_BaseVertexARB);
  gl_Position = vec4(aPos, bv * 0.0, 1.0);
  vColor = vec4(1.0, 0.0, 0.0, 1.0);
}
`;
  const rawSpv = compileGlslToSpirv(vs, "vert");
  const rawWords = new Uint32Array(rawSpv.buffer, rawSpv.byteOffset, rawSpv.byteLength >>> 2);
  assert.ok(Array.from(rawWords).includes((2 << 16) | 17), "raw SPIR-V has OpCapability");
  const sanitized = sanitizeSpirvForWebGpu(rawSpv);
  assert.ok(sanitized.byteLength < rawSpv.byteLength, "sanitized SPIR-V stripped DrawParameters");
  const wgsl = nagaCompile(sanitized);
  assert.match(wgsl, /@vertex/);
  assert.match(wgsl, /@builtin\(position\)/);
});

test("sanitizeSpirvForWebGpu strips Index 0 (blend_src) decoration so naga compiles DXVK PS", () => {
  const fsSrc = `#version 450
layout(location = 0) in vec4 vColor;
layout(location = 0, index = 0) out vec4 fragColor;
void main() {
  fragColor = vColor;
}
`;
  const rawSpv = compileGlslToSpirv(fsSrc, "frag");
  const sanitized = sanitizeSpirvForWebGpu(rawSpv);
  const wgsl = nagaCompile(sanitized);
  assert.match(wgsl, /@fragment/);
  assert.doesNotMatch(wgsl, /@blend_src/);
});

test("sanitizeSpirvForWebGpu strips Invariant, ClipDistance, and ShaderNonUniform/NonUniform for naga-wasm", () => {
  const nagaPath = findNagaWasmPath();
  assert.ok(nagaPath, "naga_spv_wgsl.wasm must exist for test");
  const nagaCompile = createNagaSpirvCompiler(fs.readFileSync(nagaPath));

  const vsSrc = `#version 450
layout(location = 0) in vec3 inPos;
invariant gl_Position;
void main() {
  gl_Position = vec4(inPos, 1.0);
  gl_ClipDistance[0] = inPos.y + 0.5;
}
`;
  const rawSpv = compileGlslToSpirv(vsSrc, "vert");
  const sanitized = sanitizeSpirvForWebGpu(rawSpv);
  assert.ok(sanitized.byteLength < rawSpv.byteLength);
  const wgsl = nagaCompile(sanitized);
  assert.match(wgsl, /@vertex/);
  assert.match(wgsl, /@builtin\(position\)/);

  // Also verify synthetic OpCapability ShaderNonUniform (5301) + OpDecorate NonUniform (5300) are stripped
  const synth = new Uint32Array([
    0x07230203, 0x00010000, 0, 4, 0,
    (2 << 16) | 17, 5301, // OpCapability ShaderNonUniform
    (3 << 16) | 71, 1, 5300, // OpDecorate %1 NonUniform
    (3 << 16) | 71, 2, 18, // OpDecorate %2 Invariant
  ]);
  const outSynth = sanitizeSpirvForWebGpu(new Uint8Array(synth.buffer));
  assert.equal(outSynth.byteLength, 20); // header only, all 3 stripped
});

test("sanitizeSpirvForWebGpu zero-copy fast-path returns clean aligned/unaligned SPIR-V unchanged and matches rewrite equivalence", () => {
  // 1. Clean SPIR-V (aligned and unaligned view) must return exact same Uint8Array zero-copy
  const cleanSrc = `#version 450
layout(location = 0) in vec3 inPos;
void main() {
  gl_Position = vec4(inPos, 1.0);
}
`;
  const cleanSpv = compileGlslToSpirv(cleanSrc, "vert");
  const cleanOut = sanitizeSpirvForWebGpu(cleanSpv);
  assert.equal(cleanOut, cleanSpv);
  assert.equal(cleanOut.buffer, cleanSpv.buffer);

  const unalignedBuf = new Uint8Array(cleanSpv.byteLength + 1);
  unalignedBuf.set(cleanSpv, 1);
  const unalignedClean = unalignedBuf.subarray(1);
  assert.equal(unalignedClean.byteOffset & 3, 1);
  const unalignedOut = sanitizeSpirvForWebGpu(unalignedClean);
  assert.equal(unalignedOut, unalignedClean);
  assert.equal(unalignedOut.buffer, unalignedBuf.buffer);

  // 2. Dirty SPIR-V (aligned vs unaligned) must produce byte-identical sanitized output
  const dirtyWords = new Uint32Array([
    0x07230203, 0x00010000, 0, 5, 0,
    (2 << 16) | 17, 4427, // OpCapability DrawParameters
    (3 << 16) | 71, 1, 18, // OpDecorate %1 Invariant
    (4 << 16) | 71, 2, 32, 0, // OpDecorate %2 Index 0
  ]);
  const alignedDirty = new Uint8Array(dirtyWords.buffer);
  const unalignedDirtyBuf = new Uint8Array(alignedDirty.byteLength + 3);
  unalignedDirtyBuf.set(alignedDirty, 3);
  const unalignedDirty = unalignedDirtyBuf.subarray(3);

  const outAligned = sanitizeSpirvForWebGpu(alignedDirty);
  const outUnaligned = sanitizeSpirvForWebGpu(unalignedDirty);
  assert.notEqual(outAligned, alignedDirty);
  assert.equal(outAligned.byteLength, 20);
  assert.deepEqual(outUnaligned, outAligned);
});

test("createNagaSpirvCompiler isolates cache keys by stageHint/executionModel and same-length SPIR-V content", async () => {
  const { getCacheStats } = await import("@wasys-dev/web-devices/gpu/naga-spirv-bridge.js");
  const nagaPath = findNagaWasmPath();
  assert.ok(nagaPath, "naga_spv_wgsl.wasm must exist for test");
  const compiler = createNagaSpirvCompiler(fs.readFileSync(nagaPath));

  const vs1 = compileGlslToSpirv(`#version 450
layout(location = 0) in vec3 p;
void main() { gl_Position = vec4(p, 1.0); }
`, "vert");
  const vs2 = compileGlslToSpirv(`#version 450
layout(location = 0) in vec3 p;
void main() { gl_Position = vec4(p, 2.0); }
`, "vert");
  assert.equal(vs1.byteLength, vs2.byteLength);

  // Distinct stageHint values must not alias in the cache
  compiler(vs1, { stageHint: 0 });
  assert.equal(getCacheStats().misses, 1);
  compiler(vs1, { stageHint: 4 });
  assert.equal(getCacheStats().misses, 2);
  compiler(vs1, { stageHint: 0 });
  assert.equal(getCacheStats().hits, 1);

  // Same-length, different-content SPIR-V with same stageHint must miss and compile separately
  const wgsl1 = compiler(vs1, { stageHint: 0 });
  const wgsl2 = compiler(vs2, { stageHint: 0 });
  assert.equal(getCacheStats().misses, 3);
  assert.notEqual(wgsl1, wgsl2);
});

test("createIndexedDbWgslCache exposes getStats(), settles tx.onabort cleanly, and persists across rounds", async () => {
  const { createIndexedDbWgslCache } = await import("@wasys-dev/web-devices/gpu/naga-spirv-bridge.js");

  // 1. Memory fallback stats
  const origIdb = globalThis.indexedDB;
  delete globalThis.indexedDB;
  try {
    const memCache = createIndexedDbWgslCache("w127-mem-wgsl");
    assert.equal(memCache.backend, "memory");
    await memCache.set("h1", "@vertex fn main() {}");
    assert.equal(await memCache.get("h1"), "@vertex fn main() {}");
    assert.equal(await memCache.get("missing"), undefined);
    assert.deepEqual(memCache.getStats(), {
      backend: "memory",
      entries: 1,
      maxEntries: 1024,
      hits: 1,
      misses: 1,
      evictions: 0,
      idbErrors: 0,
    });
  } finally {
    if (origIdb !== undefined) globalThis.indexedDB = origIdb;
  }

  // 2. IndexedDB mode with tx.onabort + cross-round persistence
  const storeMap = new Map();
  let abortWrites = false;
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  get(key) {
                    const getReq = { result: storeMap.has(key) ? { hash: key, wgsl: storeMap.get(key) } : undefined, onsuccess: null, onerror: null };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  getAll() {
                    const rows = [...storeMap.entries()].map(([hash, wgsl]) => ({ hash, wgsl }));
                    const getReq = { result: rows, onsuccess: null, onerror: null };
                    queueMicrotask(() => getReq.onsuccess?.());
                    return getReq;
                  },
                  put(row) {
                    if (abortWrites) {
                      queueMicrotask(() => tx.onabort?.());
                      return;
                    }
                    storeMap.set(row.hash, row.wgsl);
                    queueMicrotask(() => tx.oncomplete?.());
                  },
                };
              },
            };
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const c1 = createIndexedDbWgslCache("w127-idb-wgsl");
    await c1.set("k1", "// wgsl-1");
    abortWrites = true;
    await c1.set("k2", "// wgsl-2-aborted"); // must settle instead of hanging on tx.onabort
    await c1.flush();
    assert.equal(c1.getStats().idbErrors, 1);
    assert.equal(c1.getStats().entries, 2); // in-memory fallback retained
    await c1.close();

    abortWrites = false;
    const c2 = createIndexedDbWgslCache("w127-idb-wgsl");
    const hydrated = new Map();
    const loaded = await c2.loadAll(hydrated);
    assert.equal(loaded, 1);
    assert.equal(hydrated.get("k1"), "// wgsl-1");
    assert.equal(await c2.get("k1"), "// wgsl-1");
    assert.equal(await c2.get("k-miss"), undefined);
    assert.deepEqual(c2.getStats(), {
      backend: "indexeddb",
      entries: 1,
      maxEntries: 1024,
      hits: 1,
      misses: 1,
      evictions: 0,
      idbErrors: 0,
    });
    await c2.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("sanitizeNonFiniteBitcastWgsl rewrites NaN/Inf literal bitcasts and heals cached IndexedDB WGSL", async () => {
  const input =
    "fn main() -> vec4<f32> {\n" +
    "  let a = bitcast<f32>(4294967295u);\n" +
    "  let b = bitcast<f32>(0x7f800000u);\n" +
    "  let c = bitcast<f32>(-1);\n" +
    "  let d = bitcast<f32>(1065353216u);\n" +
    "  return vec4<f32>(a, b, c, d);\n" +
    "}\n";
  const out = sanitizeNonFiniteBitcastWgsl(input);
  assert.ok(out.startsWith("fn _fex_bitcast_u32_f32(v: u32) -> f32"));
  assert.ok(out.includes("_fex_bitcast_u32_f32(4294967295u)"));
  assert.ok(out.includes("_fex_bitcast_u32_f32(2139095040u)"));
  assert.ok(out.includes("let d = bitcast<f32>(1065353216u);"));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out), out);
  assert.equal(sanitizeNonFiniteBitcastWgsl("let x = 1.0;"), "let x = 1.0;");

  const origIdb = globalThis.indexedDB;
  const rows = new Map([["bad", { hash: "bad", wgsl: "let x = bitcast<f32>(4294967295u);" }]]);
  globalThis.indexedDB = {
    open() {
      const req = { onsuccess: null, onerror: null, onupgradeneeded: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = { oncomplete: null, onerror: null, onabort: null };
            return {
              ...tx,
              objectStore() {
                return {
                  get(key) {
                    const g = { onsuccess: null, onerror: null };
                    queueMicrotask(() => {
                      g.result = rows.get(key);
                      g.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return g;
                  },
                  getAll() {
                    const g = { onsuccess: null, onerror: null };
                    queueMicrotask(() => {
                      g.result = [...rows.values()];
                      g.onsuccess?.();
                      tx.oncomplete?.();
                    });
                    return g;
                  },
                };
              },
            };
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };
  try {
    const c1 = createIndexedDbWgslCache("w136-heal-wgsl");
    const got = await c1.get("bad");
    assert.ok(got.includes("_fex_bitcast_u32_f32(4294967295u)"));
    const hydrated = new Map();
    await c1.loadAll(hydrated);
    assert.ok(hydrated.get("bad").includes("_fex_bitcast_u32_f32(4294967295u)"));
    await c1.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }
});

test("sanitizeNonFiniteBitcastWgsl handles vector NaN/Inf bitcasts, const div/rem by zero, and derivative_uniformity", () => {
  const input =
    "fn main(uv: vec2<f32>, t: texture_2d<f32>, s: sampler) -> vec4<f32> {\n" +
    "  let v2 = bitcast<vec2<f32>>(vec2<u32>(4294967295u, 0u));\n" +
    "  let v3 = bitcast<vec3<f32>>(vec3(0x7f800000u));\n" +
    "  let v4 = bitcast<vec4<f32>>(vec4<i32>(-1, 0, 0, 1065353216));\n" +
    "  let v4ok = bitcast<vec4<f32>>(vec4<u32>(1065353216u, 0u, 0u, 1065353216u));\n" +
    "  let fz = 0.0 / 0.0;\n" +
    "  let uz = 0u / 0u;\n" +
    "  let iz = 1 - 1 / 0;\n" +
    "  let rz = 5u % 0u;\n" +
    "  let okDiv = 1.0 / 0.5;\n" +
    "  let tex = textureSample(t, s, uv);\n" +
    "  let dx = dpdx(uv.x);\n" +
    "  return tex + vec4<f32>(v2.x, v3.x, v4.x, v4ok.x) + vec4<f32>(fz, f32(uz + rz), f32(iz), okDiv + dx);\n" +
    "}\n";

  const out = sanitizeNonFiniteBitcastWgsl(input);
  assert.ok(out.startsWith("diagnostic(off, derivative_uniformity);\n"));
  assert.ok(out.includes("fn _fex_bitcast_u32x2_f32x2(v: vec2<u32>) -> vec2<f32>"));
  assert.ok(out.includes("fn _fex_bitcast_u32x3_f32x3(v: vec3<u32>) -> vec3<f32>"));
  assert.ok(out.includes("fn _fex_bitcast_u32x4_f32x4(v: vec4<u32>) -> vec4<f32>"));
  assert.ok(out.includes("_fex_bitcast_u32x2_f32x2(vec2<u32>(4294967295u, 0u))"));
  assert.ok(out.includes("_fex_bitcast_u32x3_f32x3(vec3<u32>(2139095040u))"));
  assert.ok(out.includes("_fex_bitcast_u32x4_f32x4(vec4<u32>(4294967295u, 0u, 0u, 1065353216u))"));
  assert.ok(out.includes("let v4ok = bitcast<vec4<f32>>(vec4<u32>(1065353216u, 0u, 0u, 1065353216u));"));
  assert.ok(out.includes("_fex_div_f32(0.0, 0.0)"));
  assert.ok(out.includes("_fex_div_u32(0u, 0u)"));
  assert.ok(out.includes("1 - _fex_div_i32(1, 0)"));
  assert.ok(out.includes("_fex_rem_u32(5u, 0u)"));
  assert.ok(out.includes("let okDiv = 1.0 / 0.5;"));
  // Idempotent on second pass
  assert.equal(sanitizeNonFiniteBitcastWgsl(out), out);
});

test("sanitizeNonFiniteBitcastWgsl places diagnostic(off, derivative_uniformity) on line 1 before _fex_bitcast_u32_f32", () => {
  const combined =
    "fn frag(uv: vec2<f32>, t: texture_2d<f32>, s: sampler) -> vec4<f32> {\n" +
    "  let m = bitcast<f32>(4294967295u);\n" +
    "  return textureSample(t, s, uv) + vec4<f32>(m);\n" +
    "}\n";
  const out = sanitizeNonFiniteBitcastWgsl(combined);
  const lines = out.split("\n");
  assert.equal(lines[0], "diagnostic(off, derivative_uniformity);");
  assert.ok(lines[1].startsWith("fn _fex_bitcast_u32_f32("));
  assert.ok(out.includes("_fex_bitcast_u32_f32(4294967295u)"));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out), out);

  // Also when diagnostic(...) already exists before a later bitcast rewrite: helper must stay after diagnostic(...)
  const preDiag =
    "diagnostic(off, derivative_uniformity);\n" +
    "fn frag2() -> f32 { return bitcast<f32>(4294967295u); }\n";
  const out2 = sanitizeNonFiniteBitcastWgsl(preDiag);
  const lines2 = out2.split("\n");
  assert.equal(lines2[0], "diagnostic(off, derivative_uniformity);");
  assert.ok(lines2[1].startsWith("fn _fex_bitcast_u32_f32("));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out2), out2);

  // Also with leading enable directive + .0/.0 div-by-zero + f16 (0.0h untouched):
  // diagnostic(...) and enable f16; must BOTH precede injected fn helpers!
  const withEnable =
    "// header comment\n" +
    "enable f16;\n" +
    "fn frag3(uv: vec2<f32>, t: texture_2d<f32>, s: sampler) -> vec4<f32> {\n" +
    "  let a = .0 / .0;\n" +
    "  let b = 1.0 / .0;\n" +
    "  let h = 0.0h / 0.0h;\n" +
    "  return textureSample(t, s, uv) + vec4<f32>(a + b + f32(h));\n" +
    "}\n";
  const out3 = sanitizeNonFiniteBitcastWgsl(withEnable);
  const lines3 = out3.split("\n");
  assert.equal(lines3[0], "diagnostic(off, derivative_uniformity);");
  assert.equal(lines3[1], "// header comment");
  assert.equal(lines3[2], "enable f16;");
  assert.ok(lines3[3].startsWith("fn _fex_div_f32("));
  assert.ok(out3.includes("_fex_div_f32(.0, .0)"));
  assert.ok(out3.includes("_fex_div_f32(1.0, .0)"));
  assert.ok(out3.includes("let h = 0.0h / 0.0h;"));
  assert.equal(sanitizeNonFiniteBitcastWgsl(out3), out3);
});


test("createIndexedDbWgslCache loadAll enforces maxEntries cap and createNagaSpirvCompiler supports clearCache()", async () => {
  const origIdb = globalThis.indexedDB;
  const rows = [
    { hash: "h1", wgsl: "fn f1() {}" },
    { hash: "h2", wgsl: "fn f2() {}" },
    { hash: "h3", wgsl: "fn f3() {}" },
    { hash: "h4", wgsl: "fn f4() {}" },
  ];
  globalThis.indexedDB = {
    open() {
      const req = { result: null, onupgradeneeded: null, onsuccess: null, onerror: null };
      queueMicrotask(() => {
        req.result = {
          objectStoreNames: { contains: () => true },
          close() {},
          transaction() {
            const tx = {
              oncomplete: null,
              onerror: null,
              onabort: null,
              objectStore() {
                return {
                  getAll() {
                    const r = { result: rows, onsuccess: null, onerror: null };
                    queueMicrotask(() => r.onsuccess?.());
                    return r;
                  },
                };
              },
            };
            return tx;
          },
        };
        req.onsuccess?.();
      });
      return req;
    },
  };

  try {
    const cache = createIndexedDbWgslCache("w198-cap-db", { maxEntries: 2 });
    const loaded = await cache.loadAll();
    assert.equal(loaded, 4);
    assert.equal(cache.size(), 2);
    assert.equal(cache.getStats().evictions, 2);
    assert.equal(await cache.get("h1"), undefined);
    assert.equal(await cache.get("h3"), "fn f3() {}");
    assert.equal(await cache.get("h4"), "fn f4() {}");
    await cache.close();
  } finally {
    if (origIdb === undefined) delete globalThis.indexedDB;
    else globalThis.indexedDB = origIdb;
  }

  const compiler = createNagaSpirvCompiler(fs.readFileSync(findNagaWasmPath()));
  const vs = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", "vert");
  compiler(vs);
  assert.equal(compiler.getCacheStats().size, 1);
  compiler.clearCache();
  assert.equal(compiler.getCacheStats().size, 0);
  compiler(vs);
  assert.equal(compiler.getCacheStats().size, 1);
});

test("createNagaSpirvCompiler Uint8Array cache hits perform zero Uint32Array allocations", () => {
  const compiler = createNagaSpirvCompiler(fs.readFileSync(findNagaWasmPath()));
  const vs = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", "vert");
  const expected = compiler(vs);
  assert.equal(compiler.getCacheStats().misses, 1);

  const OrigUint32Array = globalThis.Uint32Array;
  let u32Allocs = 0;
  globalThis.Uint32Array = function (...args) {
    u32Allocs++;
    return new OrigUint32Array(...args);
  };
  try {
    assert.equal(compiler(vs), expected);
    assert.equal(compiler(vs), expected);
    assert.equal(u32Allocs, 0);
  } finally {
    globalThis.Uint32Array = OrigUint32Array;
  }
  assert.equal(compiler.getCacheStats().hits, 2);
});

test("createNagaSpirvCompiler validates wasmBytes input and avoids DataView on aligned scratch", () => {
  assert.throws(() => createNagaSpirvCompiler(null), TypeError);
  assert.throws(() => createNagaSpirvCompiler("bad"), TypeError);
  assert.throws(() => createNagaSpirvCompiler(new Uint8Array(0)), RangeError);

  const OrigDataView = globalThis.DataView;
  let dvAllocs = 0;
  globalThis.DataView = class CountingDataView extends OrigDataView {
    constructor(...args) {
      dvAllocs++;
      super(...args);
    }
  };
  try {
    const compiler = createNagaSpirvCompiler(fs.readFileSync(findNagaWasmPath()));
    const vs = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", "vert");
    const wgsl = compiler(vs);
    assert.match(wgsl, /@vertex/);
    assert.equal(dvAllocs, 0);
  } finally {
    globalThis.DataView = OrigDataView;
  }
});

test("lowerPushConstantsWgsl avoids dynamic RegExp allocations and unaligned compiler cache hit reuses word comparison", () => {
  const OrigRegExp = globalThis.RegExp;
  let regexpAllocs = 0;
  globalThis.RegExp = function (...args) {
    regexpAllocs += 1;
    return new OrigRegExp(...args);
  };
  try {
    const noPush = lowerPushConstantsWgsl("@group(1) @binding(0) var<uniform> u: vec4<f32>;\n");
    assert.equal(noPush.pushConstantGroup, null);
    const withPush = lowerPushConstantsWgsl(
      "@group(1) @binding(0) var<uniform> u: vec4<f32>;\nvar<push_constant> pc: vec4<f32>;\n",
    );
    assert.equal(withPush.pushConstantGroup, 2);
    assert.equal(regexpAllocs, 0);
  } finally {
    globalThis.RegExp = OrigRegExp;
  }

  // Unaligned Uint8Array cache hit uses word comparison and increments hits cleanly
  const compiler = createNagaSpirvCompiler(fs.readFileSync(findNagaWasmPath()));
  const vs = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", "vert");
  const raw = new ArrayBuffer(vs.byteLength + 2);
  const unaligned = new Uint8Array(raw, 2, vs.byteLength);
  unaligned.set(vs);
  const expected = compiler(unaligned);
  assert.equal(compiler(unaligned), expected);
  assert.equal(compiler.getCacheStats().hits, 1);
});

test("remapPushConstantGroupWgsl guards non-integer/unmatched inputs and splitCombinedImageSamplers skips DataView on unaligned SPIR-V", () => {
  const sampleWgsl = "@group(0) @binding(0) var<uniform> ubo: vec4<f32>;\n";
  assert.equal(remapPushConstantGroupWgsl(sampleWgsl, 1, Number.NaN), sampleWgsl);
  assert.equal(remapPushConstantGroupWgsl(sampleWgsl, 1, 1.5), sampleWgsl);
  assert.equal(remapPushConstantGroupWgsl(sampleWgsl, Number.NaN, 2), sampleWgsl);
  // Unmatched group 3 must not append a bogus // wasm_push_group=5 tag
  assert.equal(remapPushConstantGroupWgsl(sampleWgsl, 3, 5), sampleWgsl);

  const vs = compileGlslToSpirv("#version 450\nvoid main() { gl_Position = vec4(0.0); }\n", "vert");
  const raw = new ArrayBuffer(vs.byteLength + 2);
  const unaligned = new Uint8Array(raw, 2, vs.byteLength);
  unaligned.set(vs);

  const OrigDataView = globalThis.DataView;
  let dvAllocs = 0;
  globalThis.DataView = class CountingDataView extends OrigDataView {
    constructor(...args) {
      dvAllocs += 1;
      super(...args);
    }
  };
  try {
    const res = splitCombinedImageSamplers(unaligned);
    assert.equal(res, unaligned);
    assert.equal(dvAllocs, 0);
  } finally {
    globalThis.DataView = OrigDataView;
  }
});

test("NagaSpirvBridge compiles compute push_constant shader, sanitizes splat NaN/div0, and evicts memory WGSL cache", async () => {
  const compiler = createNagaSpirvCompiler(fs.readFileSync(findNagaWasmPath()));
  const cs = compileGlslToSpirv(
    `#version 450
    layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
    layout(set = 0, binding = 0) buffer Buf { vec4 data[]; };
    layout(push_constant) uniform PC { vec4 val; } pc;
    void main() {
      data[gl_GlobalInvocationID.x] = pc.val;
    }`,
    "comp",
  );
  const wgsl = compiler(cs);
  assert.match(wgsl, /@compute/);
  assert.match(wgsl, /@workgroup_size\(8,\s*8,\s*1\)/);
  assert.match(wgsl, /@group\(1\)\s*@binding\(0\)/);
  const remapped = remapPushConstantGroupWgsl(wgsl, 1, 2);
  assert.match(remapped, /@group\(2\)\s*@binding\(0\)/);
  assert.match(remapped, /\/\/ wasm_push_group=2/);

  // sanitizeNonFiniteBitcastWgsl handles vec4 splat NaN + float/uint div0
  const dirtyWgsl =
    "fn f() -> vec4<f32> {\n" +
    "  let a = bitcast<vec4<f32>>(vec4<u32>(0x7fc00000u));\n" +
    "  let b = 0.0 / 0.0;\n" +
    "  let c = 1u % 0u;\n" +
    "  return a + vec4<f32>(b + f32(c));\n" +
    "}\n";
  const cleanWgsl = sanitizeNonFiniteBitcastWgsl(dirtyWgsl);
  assert.match(cleanWgsl, /_fex_bitcast_u32x4_f32x4\(vec4<u32>\(2143289344u\)\)/);
  assert.match(cleanWgsl, /_fex_div_f32\(0\.0, 0\.0\)/);
  assert.match(cleanWgsl, /_fex_rem_u32\(1u, 0u\)/);

  // createIndexedDbWgslCache memory fallback LRU eviction + loadAll
  const cache = createIndexedDbWgslCache("test-mem-cache", { maxEntries: 2 });
  assert.equal(cache.backend, "memory");
  await cache.set("h1", "wgsl1");
  await cache.set("h2", "wgsl2");
  assert.equal(await cache.get("h1"), "wgsl1"); // promote h1 -> h2 is LRU
  await cache.set("h3", "wgsl3"); // evicts h2
  assert.equal(await cache.get("h2"), undefined);
  assert.equal(cache.getStats().evictions, 1);
  const loaded = new Map();
  assert.equal(await cache.loadAll(loaded), 2);
  assert.equal(loaded.get("h1"), "wgsl1");
  assert.equal(loaded.get("h3"), "wgsl3");
  await cache.close();
});

test("sanitizeNonFiniteBitcastWgsl rewrites overflowed decimal f32::MAX literals to 0x1.fffffep+127f", () => {
  const input =
    "fn main() -> vec4<f32> {\n" +
    "  let pos_max = 340282350000000000000000000000000000000f;\n" +
    "  let neg_max = -340282350000000000000000000000000000000f;\n" +
    "  let sci_max = 3.4028235e+38f;\n" +
    "  let dec_max = 340282350000000000000000000000000000000.0;\n" +
    "  let below_max = 340282330000000000000000000000000000000f;\n" +
    "  return vec4<f32>(pos_max + neg_max, sci_max, dec_max, below_max);\n" +
    "}\n";
  const out = sanitizeNonFiniteBitcastWgsl(input);
  assert.match(out, /let pos_max = 0x1\.fffffep\+127f;/);
  assert.match(out, /let neg_max = -0x1\.fffffep\+127f;/);
  assert.match(out, /let sci_max = 0x1\.fffffep\+127f;/);
  assert.match(out, /let dec_max = 0x1\.fffffep\+127f;/);
  assert.match(out, /let below_max = 340282330000000000000000000000000000000f;/);

  const infInput = "fn inf_test() -> f32 { return 1.0e+39f; }\n";
  const infOut = sanitizeNonFiniteBitcastWgsl(infInput);
  assert.match(infOut, /fn _fex_bitcast_u32_f32\(/);
  assert.match(infOut, /return _fex_bitcast_u32_f32\(0x7f800000u\);/);
});
