// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

import { parseWgslResourceBindings, translateSpirvToWgsl } from "@wasys-dev/web-devices/gpu/spirv-to-wgsl.js";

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

test("gl_VertexIndex gradient triangle VS + FS + CS via glslangValidator", () => {
  const vsSpv = compileGlslToSpirv(
    `#version 450
layout(location = 0) out vec3 v_color;
const vec2 pos[3] = vec2[3](vec2(0.0, 0.75), vec2(-0.75, -0.75), vec2(0.75, -0.75));
const vec3 col[3] = vec3[3](vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0), vec3(0.0, 0.0, 1.0));
void main() {
  gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
  v_color = col[gl_VertexIndex];
}`,
    "vert",
  );
  const vsWgsl = translateSpirvToWgsl(vsSpv);
  assert.match(vsWgsl, /@builtin\(vertex_index\)\s+\w+:\s*u32/);
  assert.match(vsWgsl, /i32\(in\./);
  assert.equal((vsWgsl.match(/\bvar indexable\b/g) ?? []).length, 1);
  assert.match(vsWgsl, /\bvar indexable_\d+:/);

  const fsSpv = compileGlslToSpirv(
    `#version 450
layout(location = 0) in vec3 v_color;
layout(location = 0) out vec4 frag_color;
void main() {
  frag_color = vec4(v_color, 1.0);
}`,
    "frag",
  );
  const fsWgsl = translateSpirvToWgsl(fsSpv);
  assert.match(fsWgsl, /@fragment/);
  assert.match(fsWgsl, /@location\(0\)\s+\w+:\s*vec4<f32>/);

  const csSpv = compileGlslToSpirv(
    `#version 450
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
layout(set = 0, binding = 0) buffer Out { uint v[]; };
void main() { v[gl_GlobalInvocationID.x] = gl_GlobalInvocationID.x + 1u; }`,
    "comp",
  );
  const csWgsl = translateSpirvToWgsl(csSpv);
  assert.match(csWgsl, /@compute @workgroup_size\(1, 1, 1\)/);
  assert.match(csWgsl, /@builtin\(global_invocation_id\)/);
});

test("SpirvToWgsl FNV-1a LRU cache hits on repeated translation and reports getCacheStats()", async () => {
  const { getCacheStats } = await import("@wasys-dev/web-devices/gpu/spirv-to-wgsl.js");
  const spv = compileGlslToSpirv(
    `#version 450
layout(location = 0) out vec4 frag_color;
void main() { frag_color = vec4(0.25, 0.5, 0.75, 1.0); }`,
    "frag",
  );
  const before = getCacheStats();
  const wgsl1 = translateSpirvToWgsl(spv);
  const mid = getCacheStats();
  const wgsl2 = translateSpirvToWgsl(spv);
  const after = getCacheStats();
  assert.equal(wgsl1, wgsl2);
  assert.equal(mid.misses, before.misses + 1);
  assert.equal(after.hits, mid.hits + 1);
  assert.ok(after.size >= 1);

  // Unaligned Uint8Array view over same SPIR-V bytes must also hit cache cleanly.
  const padded = new Uint8Array(spv.byteLength + 1);
  padded.set(spv, 1);
  const unaligned = padded.subarray(1);
  const wgsl3 = translateSpirvToWgsl(unaligned);
  const afterUnaligned = getCacheStats();
  assert.equal(wgsl3, wgsl1);
  assert.equal(afterUnaligned.hits, after.hits + 1);
});

test("SpirvToWgsl decodes long identifiers, float/composite constants, and 1/2/3-arg GLSL builtins", () => {
  const longName = "very_long_uniform_field_" + "x".repeat(80);
  const spv = compileGlslToSpirv(
    `#version 450
layout(location = 0) in vec4 v_in;
layout(set = 0, binding = 0) uniform Params {
  vec4 ${longName};
} params;
layout(location = 0) out vec4 frag_color;
void main() {
  vec4 c = vec4(2.0, -0.5, 0.125, 1.0);
  vec4 s = sin(v_in);
  vec4 m = min(s, params.${longName});
  frag_color = clamp(m, vec4(0.0), c);
}`,
    "frag",
  );
  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, new RegExp(longName));
  assert.match(wgsl, /2\.0/);
  assert.match(wgsl, /-0\.5/);
  assert.match(wgsl, /0\.125/);
  assert.match(wgsl, /sin\(/);
  assert.match(wgsl, /min\(/);
  assert.match(wgsl, /clamp\(/);
});

test("SpirvToWgsl rejects invalid header/schema/bound/truncation and enforces 256-entry LRU bound", async () => {
  const { getCacheStats } = await import("@wasys-dev/web-devices/gpu/spirv-to-wgsl.js");

  assert.throws(() => translateSpirvToWgsl("not-uint8"), /expected Uint8Array/);
  assert.throws(() => translateSpirvToWgsl(new Uint8Array(16)), /invalid SPIR-V byte length/);
  assert.throws(() => translateSpirvToWgsl(new Uint8Array(21)), /invalid SPIR-V byte length/);

  // Valid magic, bound == 0 -> error
  const zeroBound = new Uint32Array([0x07230203, 0x00010000, 0, 0, 0]);
  assert.throws(() => translateSpirvToWgsl(new Uint8Array(zeroBound.buffer)), /invalid SPIR-V header bound or schema/);

  // Valid magic, schema != 0 -> error
  const badSchema = new Uint32Array([0x07230203, 0x00010000, 0, 4, 1]);
  assert.throws(() => translateSpirvToWgsl(new Uint8Array(badSchema.buffer)), /invalid SPIR-V header bound or schema/);

  // Truncated instruction (wc == 0)
  const trunc = new Uint32Array([0x07230203, 0x00010000, 0, 4, 0, 0]);
  assert.throws(() => translateSpirvToWgsl(new Uint8Array(trunc.buffer)), /truncated instruction/);

  // Stress LRU eviction beyond MAX_WGSL_LRU_ENTRIES (256)
  const baseSpv = compileGlslToSpirv(
    `#version 450
layout(location = 0) out vec4 frag_color;
void main() { frag_color = vec4(1.0, 0.25, 0.5, 1.0); }`,
    "frag",
  );
  // Locate the OpConstant word for 0.25f (0x3e800000) and mutate it for 270 unique shaders
  const baseWords = new Uint32Array(baseSpv.buffer, baseSpv.byteOffset, baseSpv.byteLength >>> 2);
  const patchIdx = baseWords.indexOf(0x3e800000);
  assert.ok(patchIdx > 5);

  const before = getCacheStats();
  const variant = new Uint8Array(baseSpv);
  const vWords = new Uint32Array(variant.buffer, variant.byteOffset, variant.byteLength >>> 2);
  let lastWgsl = "";
  for (let i = 0; i < 270; i++) {
    vWords[patchIdx] = (0x3f000000 + i * 0x1000) >>> 0;
    lastWgsl = translateSpirvToWgsl(variant);
  }
  const afterMisses = getCacheStats();
  assert.equal(afterMisses.size, 256);
  assert.equal(afterMisses.misses, before.misses + 270);
  // Re-translating the most recent variant hits MRU
  assert.equal(translateSpirvToWgsl(variant), lastWgsl);
  assert.equal(getCacheStats().hits, afterMisses.hits + 1);
});

test("SpirvToWgsl handles readonly vs read_write storage buffers, PushConstant group remap, and multi-line @binding/@group order", async () => {
  const { parseWgslResourceBindings } = await import("@wasys-dev/web-devices/gpu/spirv-to-wgsl.js");

  // 1. readonly buffer -> var<storage, read> even in compute/vertex
  const roSpv = compileGlslToSpirv(
    `#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) readonly buffer InBuf { float vals[]; } in_buf;
layout(set = 0, binding = 1) buffer OutBuf { float vals[]; } out_buf;
void main() {
  uint i = gl_GlobalInvocationID.x;
  out_buf.vals[i] = in_buf.vals[i] * 2.0;
}`,
    "comp",
  );
  const roWgsl = translateSpirvToWgsl(roSpv);
  assert.match(roWgsl, /@group\(0\) @binding\(0\) var<storage, read> in_buf:/);
  assert.match(roWgsl, /@group\(0\) @binding\(1\) var<storage, read_write> out_buf:/);

  // 2. push_constant shader remaps to unused group (group(1) when group(0) is used)
  const pcSpv = compileGlslToSpirv(
    `#version 450
layout(set = 0, binding = 0) uniform UBO { vec4 scale; } ubo;
layout(push_constant) uniform PC { vec4 bias; } pc;
layout(location = 0) out vec4 frag_color;
void main() {
  frag_color = ubo.scale + pc.bias;
}`,
    "frag",
  );
  const pcWgsl = translateSpirvToWgsl(pcSpv);
  assert.match(pcWgsl, /@group\(0\) @binding\(0\) var<uniform> ubo:/);
  assert.match(pcWgsl, /\/\* wasm_push_const \*\/ @group\(1\) @binding\(0\) var<uniform> pc:/);

  // 3. parseWgslResourceBindings handles @binding(B) @group(G) order and multi-line declarations
  const sampleWgsl = `
@binding(3) @group(2)
var<storage, read_write> rw_buf : array<u32>;
/* wasm_push_const */
@group(4)
@binding(0)
var<uniform> push_ubo : PushStruct;
@binding(1) @group(0) var smp : sampler;
`;
  const parsed = parseWgslResourceBindings(sampleWgsl);
  assert.deepEqual(parsed, [
    { group: 2, binding: 3, addrSpace: "storage, read_write", name: "rw_buf", type: "array<u32>", isPushConstant: false },
    { group: 4, binding: 0, addrSpace: "uniform", name: "push_ubo", type: "PushStruct", isPushConstant: true },
    { group: 0, binding: 1, addrSpace: null, name: "smp", type: "sampler", isPushConstant: false },
  ]);
});

test("DXVK D3D11 integer inter-stage @interpolate(flat), SV_Position+COLOR VS/PS, and SampleCmp WGSL bindings", () => {
  // 1. Integer inter-stage output in VS (execModel=0) and input in PS (execModel=4) must get @interpolate(flat)
  const intVsSpv = compileGlslToSpirv(
    `#version 450
layout(location = 0) in vec3 pos;
layout(location = 1) in uint draw_id;
layout(location = 0) flat out uint out_id;
void main() {
  gl_Position = vec4(pos, 1.0);
  out_id = draw_id;
}`,
    "vert",
  );
  const intVsWgsl = translateSpirvToWgsl(intVsSpv);
  assert.match(intVsWgsl, /@builtin\(position\)[^:]+:\s*vec4<f32>/);
  assert.match(intVsWgsl, /@location\(0\)\s+@interpolate\(flat\)\s+\w+:\s*u32/);
  // VS input @location(1) must NOT have @interpolate(flat)
  assert.doesNotMatch(intVsWgsl, /@location\(1\)\s+@interpolate\(flat\)/);

  const intFsSpv = compileGlslToSpirv(
    `#version 450
layout(location = 0) flat in uint in_id;
layout(location = 0) out vec4 color;
void main() {
  color = vec4(float(in_id), 0.0, 0.0, 1.0);
}`,
    "frag",
  );
  const intFsWgsl = translateSpirvToWgsl(intFsSpv);
  assert.match(intFsWgsl, /@location\(0\)\s+@interpolate\(flat\)\s+\w+:\s*u32/);

  // 2. d3d11_triangle-style VS (pos + color) & PS
  const d11VsSpv = compileGlslToSpirv(
    `#version 450
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec4 in_col;
layout(location = 0) out vec4 out_col;
void main() {
  gl_Position = vec4(in_pos, 1.0);
  out_col = in_col;
}`,
    "vert",
  );
  const d11VsWgsl = translateSpirvToWgsl(d11VsSpv);
  assert.match(d11VsWgsl, /@location\(0\)\s+\w+:\s*vec3<f32>/);
  assert.match(d11VsWgsl, /@location\(1\)\s+\w+:\s*vec4<f32>/);
  assert.match(d11VsWgsl, /@builtin\(position\)/);

  // 3. SampleCmp comparison sampler + depth texture WGSL resource parsing
  const cmpWgsl = `
@group(0) @binding(0) var shadow_tex: texture_depth_2d;
@group(0) @binding(16) var shadow_smp: sampler_comparison;
`;
  assert.deepEqual(parseWgslResourceBindings(cmpWgsl), [
    { group: 0, binding: 0, addrSpace: null, name: "shadow_tex", type: "texture_depth_2d", isPushConstant: false },
    { group: 0, binding: 16, addrSpace: null, name: "shadow_smp", type: "sampler_comparison", isPushConstant: false },
  ]);
});

test("SpirvToWgsl handles vec2 VectorShuffle, int Undef shuffle, CompositeInsert, and FUnord comparisons + Select", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  // Compute shader exercising vec2 OpVectorShuffle, vec2<i32> Undef shuffle, OpCompositeInsert, OpFUnordNotEqual, OpSelect
  const words = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1), // OpCapability Shader
    ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
    ...op(15, 5, 1, 0x6e69616d, 0), // OpEntryPoint GLCompute %1 "main"
    ...op(16, 1, 17, 1, 1, 1), // OpExecutionMode %1 LocalSize 1 1 1
    ...op(19, 2), // %2 = void
    ...op(33, 3, 2), // %3 = fn() -> void
    ...op(20, 4), // %4 = bool
    ...op(22, 5, 32), // %5 = f32
    ...op(21, 6, 32, 1), // %6 = i32
    ...op(23, 7, 5, 2), // %7 = vec2<f32>
    ...op(23, 8, 5, 4), // %8 = vec4<f32>
    ...op(23, 9, 6, 2), // %9 = vec2<i32>
    ...op(43, 5, 10, floatBits(1.0)), // %10 = 1.0
    ...op(43, 5, 11, floatBits(2.0)), // %11 = 2.0
    ...op(43, 6, 12, 7), // %12 = 7i
    ...op(44, 7, 13, 10, 11), // %13 = vec2<f32>(1.0, 2.0)
    ...op(44, 8, 14, 10, 10, 10, 10), // %14 = vec4<f32>(1,1,1,1)
    ...op(44, 9, 15, 12, 12), // %15 = vec2<i32>(7i, 7i)
    ...op(54, 2, 1, 0, 3), // OpFunction %2 %1 None %3
    ...op(248, 16), // OpLabel %16
    // %17 = OpVectorShuffle %7 %13 %13 1 2 -> must use v1.y, v2.x (NOT v1.z!)
    ...op(79, 7, 17, 13, 13, 1, 2),
    // %18 = OpVectorShuffle %9 %15 %15 0 0xffffffff -> must emit 0i (NOT 0.0!)
    ...op(79, 9, 18, 15, 15, 0, 0xffffffff),
    // %19 = OpCompositeInsert %8 %11 %14 2 -> var t...: vec4<f32> = ...; t....z = 2.0;
    ...op(82, 8, 19, 11, 14, 2),
    // %20 = OpFUnordNotEqual %4 %10 %11
    ...op(183, 4, 20, 10, 11),
    // %21 = OpSelect %5 %20 %10 %11
    ...op(169, 5, 21, 20, 10, 11),
    ...op(253), // OpReturn
    ...op(56), // OpFunctionEnd
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /vec2<f32>\(.*\.y,\s*.*\.x\)/);
  assert.doesNotMatch(wgsl, /\.z,\s/); // vec2 shuffle must not emit .z
  assert.match(wgsl, /vec2<i32>\(.*\.x,\s*0i\)/);
  assert.match(wgsl, /var \w+: vec4<f32> = vec4<f32>\(/);
  assert.match(wgsl, /\.z = 2\.0;/);
  assert.match(wgsl, /\(1\.0 != 2\.0\)/);
  assert.match(wgsl, /select\(2\.0, 1\.0,/);
});

test("SpirvToWgsl translates derivatives, logical ops, CopyObject, and GLSL step/trunc/atan2", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  const words = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1), // OpCapability Shader
    ...op(11, 1, 0x534c4c47, 0x6474732e, 0x3035342e, 0), // OpExtInstImport %1 "GLSL.std.450"
    ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
    ...op(15, 4, 2, 0x6e69616d, 0), // OpEntryPoint Fragment %2 "main"
    ...op(16, 2, 7), // OpExecutionMode %2 OriginUpperLeft
    ...op(19, 3), // %3 = void
    ...op(33, 4, 3), // %4 = fn() -> void
    ...op(20, 5), // %5 = bool
    ...op(22, 6, 32), // %6 = f32
    ...op(23, 7, 5, 2), // %7 = vec2<bool>
    ...op(41, 5, 8), // %8 = true
    ...op(42, 5, 9), // %9 = false
    ...op(43, 6, 10, floatBits(0.5)), // %10 = 0.5
    ...op(44, 7, 11, 8, 9), // %11 = vec2<bool>(true, false)
    ...op(54, 3, 2, 0, 4), // OpFunction %3 %2 None %4
    ...op(248, 12), // OpLabel %12
    ...op(207, 6, 13, 10), // OpDPdx
    ...op(208, 6, 14, 10), // OpDPdy
    ...op(209, 6, 15, 10), // OpFwidth
    ...op(167, 5, 16, 8, 9), // OpLogicalAnd
    ...op(168, 5, 17, 16), // OpLogicalNot
    ...op(154, 5, 18, 11), // OpAny
    ...op(83, 6, 19, 13), // OpCopyObject
    ...op(12, 6, 20, 1, 48, 10, 19), // step(0.5, t0)
    ...op(12, 6, 21, 1, 3, 20), // trunc(t...)
    ...op(12, 6, 22, 1, 25, 14, 15), // atan2(dy, fw)
    ...op(253), // OpReturn
    ...op(56), // OpFunctionEnd
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /dpdx\(0\.5\)/);
  assert.match(wgsl, /dpdy\(0\.5\)/);
  assert.match(wgsl, /fwidth\(0\.5\)/);
  assert.match(wgsl, /\(true && false\)/);
  assert.match(wgsl, /\(!\w+\)/);
  assert.match(wgsl, /any\(/);
  assert.match(wgsl, /step\(0\.5,/);
  assert.match(wgsl, /trunc\(/);
  assert.match(wgsl, /atan2\(/);
});

test("SpirvToWgsl translates ImageSampleProjImplicitLod, ImageQueryLevels/Size, and workgroup/storage atomics", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  // Fragment shader with sampled_image -> ImageSampleProjImplicitLod, ImageQueryLevels, ImageQuerySize
  const fsWords = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1), // OpCapability Shader
    ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
    ...op(15, 4, 1, 0x6e69616d, 0), // OpEntryPoint Fragment %1 "main"
    ...op(16, 1, 7), // OpExecutionMode %1 OriginUpperLeft
    ...op(71, 20, 34, 0), // OpDecorate %20 DescriptorSet 0
    ...op(71, 20, 33, 0), // OpDecorate %20 Binding 0
    ...op(19, 2), // %2 = void
    ...op(33, 3, 2), // %3 = fn() -> void
    ...op(22, 4, 32), // %4 = f32
    ...op(21, 5, 32, 1), // %5 = i32
    ...op(23, 6, 4, 4), // %6 = vec4<f32>
    ...op(23, 7, 5, 2), // %7 = vec2<i32>
    ...op(25, 8, 4, 1, 0, 0, 0, 1, 0), // %8 = OpTypeImage f32 2D
    ...op(27, 9, 8), // %9 = OpTypeSampledImage %8
    ...op(32, 10, 0, 9), // %10 = ptr UniformConstant %9
    ...op(59, 10, 20, 0), // %20 = OpVariable %10 UniformConstant
    ...op(43, 4, 11, floatBits(1.0)), // %11 = 1.0
    ...op(44, 6, 12, 11, 11, 11, 11), // %12 = vec4<f32>(1,1,1,1)
    ...op(54, 2, 1, 0, 3),
    ...op(248, 13),
    ...op(61, 9, 14, 20), // %14 = OpLoad %9 %20
    ...op(91, 6, 15, 14, 12), // %15 = OpImageSampleProjImplicitLod %6 %14 %12
    ...op(100, 8, 16, 14), // %16 = OpImage %8 %14
    ...op(106, 5, 17, 16), // %17 = OpImageQueryLevels %5 %16
    ...op(104, 7, 18, 16), // %18 = OpImageQuerySize %7 %16
    ...op(253),
    ...op(56),
  ];
  const fsWgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(fsWords).buffer));
  assert.match(fsWgsl, /textureSample\(tex_20, tex_20_sampler, \(.*vec4<f32>\(.*\)\.xy \/ .*\.w\)\)/);
  assert.match(fsWgsl, /i32\(textureNumLevels\(tex_20\)\)/);
  assert.match(fsWgsl, /vec2<i32>\(textureDimensions\(tex_20\)\)/);

  // Compute shader with workgroup atomicAdd and storage buffer atomicExchange
  const csWords = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1),
    ...op(14, 0, 1),
    ...op(15, 5, 1, 0x6e69616d, 0), // OpEntryPoint GLCompute %1 "main"
    ...op(16, 1, 17, 1, 1, 1),
    ...op(71, 10, 2), // Block
    ...op(72, 10, 0, 35, 0), // Offset 0
    ...op(71, 21, 34, 0), // DescriptorSet 0
    ...op(71, 21, 33, 0), // Binding 0
    ...op(19, 2),
    ...op(33, 3, 2),
    ...op(21, 4, 32, 0), // %4 = u32
    ...op(43, 4, 5, 1), // %5 = 1u
    ...op(43, 4, 6, 0), // %6 = 0u
    ...op(30, 10, 4), // %10 = struct { u32 }
    ...op(32, 11, 12, 10), // ptr StorageBuffer %10
    ...op(32, 12, 12, 4), // ptr StorageBuffer u32
    ...op(32, 13, 4, 4), // ptr Workgroup u32
    ...op(59, 11, 21, 12), // %21 = storage buffer var
    ...op(59, 13, 22, 4), // %22 = workgroup var
    ...op(54, 2, 1, 0, 3),
    ...op(248, 14),
    ...op(234, 4, 15, 22, 5, 6, 5), // OpAtomicIAdd on workgroup var %22
    ...op(224, 5, 5, 6), // OpControlBarrier -> workgroupBarrier()
    ...op(65, 12, 16, 21, 6), // OpAccessChain into storage struct member 0
    ...op(229, 4, 17, 16, 5, 6, 5), // OpAtomicExchange on storage member
    ...op(253),
    ...op(56),
  ];
  const csWgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(csWords).buffer));
  assert.match(csWgsl, /var<workgroup> wg_22: atomic<u32>;/);
  assert.match(csWgsl, /m0: atomic<u32>,/);
  assert.match(csWgsl, /atomicAdd\(&wg_22, 1u\)/);
  assert.match(csWgsl, /workgroupBarrier\(\);/);
  assert.match(csWgsl, /atomicExchange\(&buf_21\.m0, 1u\)/);
});

test("SpirvToWgsl translates Dref shadow sampling, OpImageWrite storage textures, BitField ops, and BitCount/FindILsb/FindUMsb", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  // Fragment shader with depth2d shadow sampling (DrefImplicitLod + DrefExplicitLod)
  const fsWords = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1),
    ...op(14, 0, 1),
    ...op(15, 4, 1, 0x6e69616d, 0),
    ...op(16, 1, 7),
    ...op(71, 20, 34, 0), // DescriptorSet 0
    ...op(71, 20, 33, 0), // Binding 0
    ...op(19, 2),
    ...op(33, 3, 2),
    ...op(22, 4, 32), // f32
    ...op(23, 5, 4, 2), // vec2<f32>
    ...op(25, 6, 4, 1, 1, 0, 0, 1, 0), // OpTypeImage f32 2D depth=1
    ...op(27, 7, 6), // OpTypeSampledImage %6
    ...op(32, 8, 0, 7),
    ...op(59, 8, 20, 0),
    ...op(43, 4, 9, floatBits(0.5)), // 0.5
    ...op(44, 5, 10, 9, 9), // vec2<f32>(0.5, 0.5)
    ...op(54, 2, 1, 0, 3),
    ...op(248, 11),
    ...op(61, 7, 12, 20), // OpLoad
    ...op(89, 4, 13, 12, 10, 9), // OpImageSampleDrefImplicitLod
    ...op(90, 4, 14, 12, 10, 9, 2, 9), // OpImageSampleDrefExplicitLod
    ...op(253),
    ...op(56),
  ];
  const fsWgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(fsWords).buffer));
  assert.match(fsWgsl, /var tex_20: texture_depth_2d;/);
  assert.match(fsWgsl, /var tex_20_sampler: sampler_comparison;/);
  assert.match(fsWgsl, /textureSampleCompare\(tex_20, tex_20_sampler,/);
  assert.match(fsWgsl, /textureSampleCompareLevel\(tex_20, tex_20_sampler,/);

  // Compute shader with OpImageWrite (storage texture), BitField ops, BitCount, FindILsb, FindUMsb
  const csWords = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1),
    ...op(11, 1, 0x534c4c47, 0x6474732e, 0x3035342e, 0), // GLSL.std.450
    ...op(14, 0, 1),
    ...op(15, 5, 2, 0x6e69616d, 0),
    ...op(16, 2, 17, 1, 1, 1),
    ...op(71, 20, 34, 0),
    ...op(71, 20, 33, 0),
    ...op(19, 3),
    ...op(33, 4, 3),
    ...op(21, 5, 32, 0), // u32
    ...op(21, 6, 32, 1), // i32
    ...op(22, 7, 32), // f32
    ...op(23, 8, 6, 2), // vec2<i32>
    ...op(23, 9, 7, 4), // vec4<f32>
    ...op(25, 10, 7, 1, 0, 0, 0, 2, 4), // storage 2D rgba8unorm (sampled=2, fmt=4)
    ...op(32, 11, 0, 10),
    ...op(59, 11, 20, 0),
    ...op(43, 5, 12, 0xff), // 255u
    ...op(43, 6, 13, 4), // 4i
    ...op(43, 6, 14, 0), // 0i
    ...op(43, 7, 15, floatBits(1.0)),
    ...op(44, 8, 16, 14, 14), // vec2<i32>(0, 0)
    ...op(44, 9, 17, 15, 15, 15, 15), // vec4<f32>(1,1,1,1)
    ...op(54, 3, 2, 0, 4),
    ...op(248, 18),
    ...op(61, 10, 19, 20), // OpLoad storage image
    ...op(99, 19, 16, 17), // OpImageWrite
    ...op(204, 5, 21, 12, 13, 13), // OpBitFieldUExtract
    ...op(202, 5, 22, 12, 21, 13, 13), // OpBitFieldInsert
    ...op(206, 5, 23, 22), // OpBitCount
    ...op(12, 5, 24, 1, 73, 22), // FindILsb
    ...op(12, 5, 25, 1, 75, 22), // FindUMsb
    ...op(253),
    ...op(56),
  ];
  const csWgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(csWords).buffer));
  assert.match(csWgsl, /var tex_20: texture_storage_2d<rgba8unorm, write>;/);
  assert.match(csWgsl, /textureStore\(tex_20,/);
  assert.match(csWgsl, /extractBits\(/);
  assert.match(csWgsl, /insertBits\(/);
  assert.match(csWgsl, /u32\(countOneBits\(/);
  assert.match(csWgsl, /firstTrailingBit\(/);
  assert.match(csWgsl, /firstLeadingBit\(/);
});

test("SpirvToWgsl translates SpecConstants, OpArrayLength on SSBO, OpCopyMemory, and Matrix/Vector multiplies", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  const words = [
    0x07230203, 0x00010000, 0, 40, 0,
    ...op(17, 1), // OpCapability Shader
    ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
    ...op(15, 5, 1, 0x6e69616d, 0), // OpEntryPoint GLCompute %1 "main"
    ...op(16, 1, 17, 1, 1, 1),
    ...op(71, 20, 1, 0), // OpDecorate %20 SpecId 0
    ...op(71, 21, 1, 1), // OpDecorate %21 SpecId 1
    ...op(71, 11, 2), // Block
    ...op(72, 11, 0, 35, 0), // Offset 0
    ...op(71, 22, 34, 0), // DescriptorSet 0
    ...op(71, 22, 33, 0), // Binding 0
    ...op(19, 2), // void
    ...op(33, 3, 2), // fn() -> void
    ...op(20, 4), // bool
    ...op(21, 5, 32, 0), // u32
    ...op(22, 6, 32), // f32
    ...op(23, 7, 6, 4), // vec4<f32>
    ...op(24, 8, 7, 4), // mat4x4<f32>
    ...op(29, 10, 5), // runtime array<u32>
    ...op(30, 11, 10), // struct { array<u32> }
    ...op(32, 12, 12, 11), // ptr StorageBuffer %11
    ...op(32, 13, 7, 5), // ptr Function u32
    ...op(59, 12, 22, 12), // %22 = SSBO var
    ...op(48, 4, 20), // %20 = OpSpecConstantTrue
    ...op(50, 5, 21, 42), // %21 = OpSpecConstant u32 42
    ...op(43, 6, 23, floatBits(1.0)), // 1.0
    ...op(44, 7, 24, 23, 23, 23, 23), // vec4<f32>(1,1,1,1)
    ...op(44, 8, 25, 24, 24, 24, 24), // mat4x4<f32>
    ...op(54, 2, 1, 0, 3),
    ...op(59, 13, 26, 7), // local var %26: u32
    ...op(59, 13, 27, 7), // local var %27: u32
    ...op(248, 28),
    ...op(62, 26, 21), // OpStore %26 %21 (spec constant)
    ...op(63, 27, 26), // OpCopyMemory %27 %26
    ...op(268, 5, 29, 22, 0), // OpArrayLength %5 %29 %22 0
    ...op(144, 7, 30, 24, 25), // OpVectorTimesMatrix
    ...op(145, 7, 31, 25, 24), // OpMatrixTimesVector
    ...op(146, 8, 32, 25, 25), // OpMatrixTimesMatrix
    ...op(253),
    ...op(56),
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /@id\(0\) override \w+: bool = true;/);
  assert.match(wgsl, /@id\(1\) override \w+: u32 = 42u;/);
  assert.match(wgsl, /arrayLength\(&buf_22\.m0\)/);
  assert.match(wgsl, /loc_27 = loc_26;/);
  assert.match(wgsl, /\(vec4<f32>\(.*\) \* mat4x4<f32>\(/);
  assert.match(wgsl, /\(mat4x4<f32>\(.*\) \* vec4<f32>\(/);
  assert.match(wgsl, /\(mat4x4<f32>\(.*\) \* mat4x4<f32>\(/);
});

test("SpirvToWgsl translates OpFRem, OpIsNan/OpIsInf, OpDemoteToHelperInvocation, and SpecConstant fixed array length", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  const words = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1), // OpCapability Shader
    ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
    ...op(15, 4, 1, 0x6e69616d, 0), // OpEntryPoint Fragment %1 "main"
    ...op(16, 1, 7), // OriginUpperLeft
    ...op(71, 10, 1, 0), // OpDecorate %10 SpecId 0
    ...op(19, 2), // void
    ...op(33, 3, 2), // fn() -> void
    ...op(20, 4), // bool
    ...op(21, 5, 32, 0), // u32
    ...op(22, 6, 32), // f32
    ...op(23, 7, 6, 4), // vec4<f32>
    ...op(23, 8, 4, 4), // vec4<bool>
    ...op(50, 5, 10, 4), // %10 = OpSpecConstant u32 4
    ...op(28, 9, 6, 10), // %9 = OpTypeArray f32 %10
    ...op(32, 11, 7, 9), // ptr Function array<f32, 4u>
    ...op(43, 6, 12, floatBits(3.5)), // 3.5
    ...op(43, 6, 13, floatBits(2.0)), // 2.0
    ...op(44, 7, 14, 12, 12, 12, 12), // vec4<f32>(3.5...)
    ...op(54, 2, 1, 0, 3),
    ...op(59, 11, 15, 7), // local fixed array
    ...op(248, 16),
    ...op(140, 6, 17, 12, 13), // OpFRem
    ...op(156, 4, 18, 17), // OpIsNan scalar
    ...op(157, 8, 19, 14), // OpIsInf vec4
    ...op(5380), // OpDemoteToHelperInvocation
    ...op(253),
    ...op(56),
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /var loc_15: array<f32, 4u>;/);
  assert.match(wgsl, /\(3\.5 % 2\.0\)/);
  assert.match(wgsl, /\(\(bitcast<u32>\(.*\) & u32\(0x7fffffffu\)\) > u32\(0x7f800000u\)\)/);
  assert.match(wgsl, /\(\(bitcast<vec4<u32>>\(.*\) & vec4<u32>\(0x7fffffffu\)\) == vec4<u32>\(0x7f800000u\)\)/);
  assert.match(wgsl, /discard;/);
});

test("SpirvToWgsl translates OpImageSampleProjExplicitLod, OpImageQuerySamples, bitwise vector-scalar coercion, and u32 shift coercion", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  const words = [
    0x07230203, 0x00010000, 0, 40, 0,
    ...op(17, 1), // OpCapability Shader
    ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
    ...op(15, 4, 1, 0x6e69616d, 0), // OpEntryPoint Fragment %1 "main"
    ...op(16, 1, 7), // OriginUpperLeft
    ...op(71, 20, 34, 0), // DescriptorSet 0
    ...op(71, 20, 33, 0), // Binding 0
    ...op(71, 21, 34, 0), // DescriptorSet 0
    ...op(71, 21, 33, 1), // Binding 1
    ...op(19, 2), // void
    ...op(33, 3, 2), // fn() -> void
    ...op(22, 4, 32), // f32
    ...op(21, 5, 32, 1), // i32
    ...op(21, 6, 32, 0), // u32
    ...op(23, 7, 4, 4), // vec4<f32>
    ...op(23, 8, 6, 2), // vec2<u32>
    ...op(25, 9, 4, 1, 0, 0, 0, 1, 0), // 2D f32 image
    ...op(27, 10, 9), // sampled 2D image
    ...op(32, 11, 0, 10), // ptr UniformConstant %10
    ...op(25, 12, 4, 1, 0, 0, 1, 1, 0), // MSAA 2D f32 image (ms=1)
    ...op(32, 13, 0, 12), // ptr UniformConstant %12
    ...op(59, 11, 20, 0), // %20 = sampled 2D
    ...op(59, 13, 21, 0), // %21 = MSAA 2D
    ...op(43, 4, 14, floatBits(1.0)), // 1.0
    ...op(43, 5, 15, 3), // 3i
    ...op(43, 6, 16, 0xff), // 255u
    ...op(44, 7, 17, 14, 14, 14, 14), // vec4<f32>
    ...op(44, 8, 18, 16, 16), // vec2<u32>
    ...op(54, 2, 1, 0, 3),
    ...op(248, 19),
    ...op(61, 10, 22, 20), // OpLoad sampled 2D
    ...op(61, 12, 23, 21), // OpLoad MSAA 2D
    ...op(92, 7, 24, 22, 17, 2, 14), // OpImageSampleProjExplicitLod
    ...op(107, 5, 25, 23), // OpImageQuerySamples -> i32(textureNumSamples(...))
    ...op(199, 8, 26, 18, 16), // OpBitwiseAnd vec2<u32> & u32
    ...op(196, 5, 27, 15, 15), // OpShiftLeftLogical i32 << i32 -> u32(3i)
    ...op(194, 8, 28, 18, 15), // OpShiftRightLogical vec2<u32> >> i32 -> vec2<u32>(3i)
    ...op(253),
    ...op(56),
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /textureSampleLevel\(tex_20, tex_20_sampler, \(.*vec4<f32>\(.*\)\.xy \/ .*\.w\), 1\.0\)/);
  assert.match(wgsl, /i32\(textureNumSamples\(tex_21\)\)/);
  assert.match(wgsl, /\(vec2<u32>\(255u, 255u\) & vec2<u32>\(255u\)\)/);
  assert.match(wgsl, /\(3i << u32\(3i\)\)/);
  assert.match(wgsl, /\(vec2<u32>\(255u, 255u\) >> vec2<u32>\(3i\)\)/);
});

test("SpirvToWgsl translates VectorExtractDynamic/InsertDynamic, QuantizeToF16, and vector-scalar comparisons", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  const words = [
    0x07230203, 0x00010000, 0, 32, 0,
    ...op(17, 1),
    ...op(14, 0, 1),
    ...op(15, 5, 1, 0x6e69616d, 0), // GLCompute %1 "main"
    ...op(16, 1, 17, 1, 1, 1),
    ...op(19, 2), // void
    ...op(33, 3, 2), // fn() -> void
    ...op(20, 4), // bool
    ...op(21, 5, 32, 0), // u32
    ...op(22, 6, 32), // f32
    ...op(23, 7, 6, 4), // vec4<f32>
    ...op(23, 8, 4, 4), // vec4<bool>
    ...op(43, 5, 9, 2), // 2u
    ...op(43, 6, 10, floatBits(1.5)), // 1.5
    ...op(44, 7, 11, 10, 10, 10, 10), // vec4<f32>(1.5...)
    ...op(54, 2, 1, 0, 3),
    ...op(248, 12),
    ...op(77, 6, 13, 11, 9), // OpVectorExtractDynamic
    ...op(78, 7, 14, 11, 10, 9), // OpVectorInsertDynamic
    ...op(116, 6, 15, 13), // OpQuantizeToF16 scalar
    ...op(116, 7, 16, 14), // OpQuantizeToF16 vec4
    ...op(180, 8, 17, 14, 10), // OpFOrdEqual vec4 == scalar -> splat
    ...op(253),
    ...op(56),
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /vec4<f32>\(.*\)\[2u\]/);
  assert.match(wgsl, /\[2u\] = 1\.5;/);
  assert.match(wgsl, /unpack2x16float\(pack2x16float\(vec2<f32>\(/);
  assert.match(wgsl, /vec4<f32>\(unpack2x16float\(pack2x16float\(.*\.xy\)\), unpack2x16float\(pack2x16float\(.*\.zw\)\)\)/);
  assert.match(wgsl, /== vec4<f32>\(1\.5\)\)/);
});

test("SpirvToWgsl translates Fine/Coarse derivatives, Transpose, MatrixTimesScalar, OuterProduct, ImageFetch Sample, and ConstOffset/MinLod", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const floatBits = (f) => {
    const buf = new ArrayBuffer(4);
    new Float32Array(buf)[0] = f;
    return new Uint32Array(buf)[0];
  };
  const words = [
    0x07230203, 0x00010000, 0, 44, 0,
    ...op(17, 1),
    ...op(14, 0, 1),
    ...op(15, 4, 1, 0x6e69616d, 0), // Fragment %1 "main"
    ...op(16, 1, 7), // OriginUpperLeft
    ...op(71, 20, 34, 0), // DescriptorSet 0
    ...op(71, 20, 33, 0), // Binding 0
    ...op(71, 21, 34, 0), // DescriptorSet 0
    ...op(71, 21, 33, 1), // Binding 1
    ...op(19, 2), // void
    ...op(33, 3, 2), // fn() -> void
    ...op(22, 4, 32), // f32
    ...op(21, 5, 32, 1), // i32
    ...op(23, 6, 4, 2), // vec2<f32>
    ...op(23, 7, 4, 4), // vec4<f32>
    ...op(23, 8, 5, 2), // vec2<i32>
    ...op(24, 9, 6, 2), // mat2x2<f32>
    ...op(25, 10, 4, 1, 0, 0, 0, 1, 0), // 2D f32
    ...op(27, 11, 10), // sampled 2D
    ...op(32, 12, 0, 11),
    ...op(25, 13, 4, 1, 0, 0, 1, 1, 0), // MSAA 2D f32
    ...op(32, 14, 0, 13),
    ...op(59, 12, 20, 0), // %20 sampled 2D
    ...op(59, 14, 21, 0), // %21 MSAA 2D
    ...op(43, 4, 15, floatBits(1.0)), // 1.0
    ...op(43, 5, 16, 1), // 1i
    ...op(44, 6, 17, 15, 15), // vec2<f32>(1.0, 1.0)
    ...op(44, 8, 18, 16, 16), // vec2<i32>(1i, 1i)
    ...op(44, 9, 19, 17, 17), // mat2x2<f32>
    ...op(54, 2, 1, 0, 3),
    ...op(248, 22),
    ...op(61, 11, 23, 20), // OpLoad sampled 2D
    ...op(61, 13, 24, 21), // OpLoad MSAA 2D
    ...op(210, 4, 25, 15), // OpDPdxFine
    ...op(214, 4, 26, 15), // OpDPdyCoarse
    ...op(212, 4, 27, 15), // OpFwidthFine
    ...op(84, 9, 28, 19), // OpTranspose
    ...op(143, 9, 29, 28, 15), // OpMatrixTimesScalar
    ...op(147, 9, 30, 17, 17), // OpOuterProduct
    ...op(87, 7, 31, 23, 17, 0x88, 18, 15), // OpImageSampleImplicitLod ConstOffset|MinLod
    ...op(88, 7, 32, 23, 17, 0x0a, 15, 18), // OpImageSampleExplicitLod Lod|ConstOffset
    ...op(95, 7, 33, 24, 18, 0x40, 16), // OpImageFetch Sample=1i
    ...op(253),
    ...op(56),
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /dpdxFine\(1\.0\)/);
  assert.match(wgsl, /dpdyCoarse\(1\.0\)/);
  assert.match(wgsl, /fwidthFine\(1\.0\)/);
  assert.match(wgsl, /transpose\(/);
  assert.match(wgsl, /\* 1\.0\)/);
  assert.match(wgsl, /mat2x2<f32>\(\(.*\.x\), \(.*\.y\)\)/);
  assert.match(wgsl, /textureSample\(tex_20, tex_20_sampler, vec2<f32>\(1\.0, 1\.0\), vec2<i32>\(1i, 1i\)\)/);
  assert.match(wgsl, /textureSampleLevel\(tex_20, tex_20_sampler, vec2<f32>\(1\.0, 1\.0\), 1\.0, vec2<i32>\(1i, 1i\)\)/);
  assert.match(wgsl, /textureLoad\(tex_21, vec2<i32>\(1i, 1i\), 1i\)/);
});

test("SpirvToWgsl translates ImageQuerySize/SizeLod/Levels (incl. 2D array vec3), BitCount/BitReverse, and FindILsb/SMsb/UMsb", () => {
  const op = (code, ...args) => [((args.length + 1) << 16) | code, ...args];
  const words = [
    0x07230203, 0x00010000, 0, 36, 0,
    ...op(17, 1),
    ...op(11, 1, 0x534c4c47, 0x6474732e, 0x3035342e, 0), // GLSL.std.450
    ...op(14, 0, 1),
    ...op(15, 5, 2, 0x6e69616d, 0), // GLCompute %2 "main"
    ...op(16, 2, 17, 1, 1, 1),
    ...op(71, 20, 34, 0), // DescriptorSet 0
    ...op(71, 20, 33, 0), // Binding 0
    ...op(19, 3), // void
    ...op(33, 4, 3), // fn() -> void
    ...op(21, 5, 32, 1), // i32
    ...op(21, 6, 32, 0), // u32
    ...op(22, 7, 32), // f32
    ...op(23, 8, 5, 2), // vec2<i32>
    ...op(23, 9, 5, 3), // vec3<i32>
    ...op(25, 10, 7, 1, 0, 1, 0, 1, 0), // 2D array f32 image (arrayed=1)
    ...op(32, 11, 0, 10), // ptr UniformConstant %10
    ...op(59, 11, 20, 0), // %20 = 2D array
    ...op(43, 5, 12, 1), // 1i
    ...op(43, 6, 13, 0xaa), // 0xaau
    ...op(54, 3, 2, 0, 4),
    ...op(248, 14),
    ...op(61, 10, 15, 20), // OpLoad 2D array
    ...op(104, 9, 16, 15), // OpImageQuerySize -> vec3<i32>
    ...op(103, 9, 17, 15, 12), // OpImageQuerySizeLod -> vec3<i32>
    ...op(106, 5, 18, 15), // OpImageQueryLevels -> i32
    ...op(205, 6, 19, 13), // OpBitReverse
    ...op(206, 6, 21, 19), // OpBitCount
    ...op(12, 5, 22, 1, 73, 12), // FindILsb
    ...op(12, 5, 23, 1, 74, 12), // FindSMsb
    ...op(12, 6, 24, 1, 75, 13), // FindUMsb
    ...op(253),
    ...op(56),
  ];
  const wgsl = translateSpirvToWgsl(new Uint8Array(new Uint32Array(words).buffer));
  assert.match(wgsl, /vec3<i32>\(vec2<i32>\(textureDimensions\(tex_20\)\), i32\(textureNumLayers\(tex_20\)\)\)/);
  assert.match(wgsl, /vec3<i32>\(vec2<i32>\(textureDimensions\(tex_20, 1i\)\), i32\(textureNumLayers\(tex_20\)\)\)/);
  assert.match(wgsl, /i32\(textureNumLevels\(tex_20\)\)/);
  assert.match(wgsl, /reverseBits\(170u\)/);
  assert.match(wgsl, /u32\(countOneBits\(/);
  assert.match(wgsl, /firstTrailingBit\(1i\)/);
  assert.match(wgsl, /firstLeadingBit\(1i\)/);
  assert.match(wgsl, /firstLeadingBit\(170u\)/);
});

test("SpirvToWgsl reuses cached translations across alternating shaders and caches parseWgslResourceBindings", async () => {
  const { getCacheStats } = await import("@wasys-dev/web-devices/gpu/spirv-to-wgsl.js");
  const op = (opcode, ...args) => [((args.length + 1) << 16) | opcode, ...args];
  const makeCompute = (val) =>
    new Uint8Array(
      new Uint32Array([
        0x07230203, 0x00010000, 0, 10, 0,
        ...op(17, 1),
        ...op(14, 0, 1),
        ...op(15, 5, 2, 0x6e69616d, 0),
        ...op(16, 2, 17, 1, 1, 1),
        ...op(19, 3),
        ...op(33, 4, 3),
        ...op(21, 5, 32, 0),
        ...op(43, 5, 6, val),
        ...op(54, 3, 2, 0, 4),
        ...op(248, 7),
        ...op(253),
        ...op(56),
      ]).buffer,
    );

  const spvA = makeCompute(0x101);
  const spvB = makeCompute(0x202);
  const unalignedB = new Uint8Array(spvB.byteLength + 2).subarray(2);
  unalignedB.set(spvB);

  const before = getCacheStats();
  const wgslA1 = translateSpirvToWgsl(spvA);
  const wgslB1 = translateSpirvToWgsl(spvB);
  const afterMisses = getCacheStats();
  assert.equal(afterMisses.misses, before.misses + 2);

  // Alternating A -> B -> unaligned B -> A all hit the LRU cache with 0 misses
  assert.equal(translateSpirvToWgsl(spvA), wgslA1);
  assert.equal(translateSpirvToWgsl(spvB), wgslB1);
  assert.equal(translateSpirvToWgsl(unalignedB), wgslB1);
  assert.equal(translateSpirvToWgsl(spvA), wgslA1);
  const afterHits = getCacheStats();
  assert.equal(afterHits.misses, afterMisses.misses);
  assert.equal(afterHits.hits, afterMisses.hits + 4);

  // parseWgslResourceBindings returns cached frozen array for identical WGSL
  assert.equal(parseWgslResourceBindings(""), parseWgslResourceBindings(""));
  const sample = "@group(0) @binding(1) var<uniform> ubo : vec4<f32>;\n";
  const b1 = parseWgslResourceBindings(sample);
  const b2 = parseWgslResourceBindings(sample);
  assert.equal(b1, b2);
  assert.equal(Object.isFrozen(b1), true);
  assert.equal(b1.length, 1);
  assert.equal(b1[0].group, 0);
  assert.equal(b1[0].binding, 1);
});

test("SpirvToWgsl avoids Uint32Array allocation on cache hits and promotes parseWgslResourceBindings LRU", () => {
  const op = (word0, ...args) => [word0 | ((1 + args.length) << 16), ...args];
  const spv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 12, 0,
      ...op(17, 1),
      ...op(14, 0, 1),
      ...op(15, 5, 4, "main"),
      ...op(16, 4, 17),
      ...op(19, 2),
      ...op(33, 3, 2),
      ...op(54, 2, 4, 0, 3),
      ...op(248, 5),
      ...op(253),
      ...op(56),
    ]).buffer,
  );
  // Warm cache
  const expectedWgsl = translateSpirvToWgsl(spv);
  assert.match(expectedWgsl, /@compute/);

  // Intercept globalThis.Uint32Array to verify cache hits perform 0 Uint32Array allocations
  const OrigUint32Array = globalThis.Uint32Array;
  let u32AllocCount = 0;
  globalThis.Uint32Array = function (...args) {
    u32AllocCount++;
    return new OrigUint32Array(...args);
  };
  try {
    const hitWgsl = translateSpirvToWgsl(spv);
    assert.equal(hitWgsl, expectedWgsl);
    assert.equal(u32AllocCount, 0);
  } finally {
    globalThis.Uint32Array = OrigUint32Array;
  }

  // Verify parseWgslResourceBindings promotes LRU hits so a hot entry survives >256 cold entries
  const hotWgsl = "@group(0) @binding(7) var<uniform> hot_ubo : vec4<f32>;\n";
  const hotParsed = parseWgslResourceBindings(hotWgsl);
  for (let i = 0; i < 200; i++) {
    parseWgslResourceBindings(`@group(0) @binding(${i}) var<uniform> cold_a_${i} : vec4<f32>;\n`);
  }
  // Re-access hotWgsl -> promoted to MRU tail
  assert.equal(parseWgslResourceBindings(hotWgsl), hotParsed);
  for (let i = 200; i < 300; i++) {
    parseWgslResourceBindings(`@group(0) @binding(${i}) var<uniform> cold_b_${i} : vec4<f32>;\n`);
  }
  // Still cached because it was promoted
  assert.equal(parseWgslResourceBindings(hotWgsl), hotParsed);
});

test("SpirvToWgsl rejects truncated operand word counts, avoids extra Uint32Array on cache miss, and reuses EMPTY_WGSL_BINDINGS", () => {
  // 1. Truncated OpEntryPoint (wc=2 < 4) -> throws truncated instruction
  const truncEp = new Uint8Array(
    new Uint32Array([0x07230203, 0x00010000, 0, 8, 0, 15 | (2 << 16), 5]).buffer,
  );
  assert.throws(() => translateSpirvToWgsl(truncEp), /truncated instruction at word 5/);

  // 2. Truncated OpTypeInt (wc=2 < 4) -> throws truncated instruction
  const truncInt = new Uint8Array(
    new Uint32Array([0x07230203, 0x00010000, 0, 8, 0, 21 | (2 << 16), 2]).buffer,
  );
  assert.throws(() => translateSpirvToWgsl(truncInt), /truncated instruction at word 5/);

  // 3. Cache miss allocates only 1 Uint32Array (words), not a second temporary view over bytes
  const op = (word0, ...args) => [word0 | ((1 + args.length) << 16), ...args];
  const spv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 16, 0,
      ...op(17, 1),
      ...op(14, 0, 1),
      ...op(15, 5, 4, 0x6e69616d, 0), // "main\0"
      ...op(16, 4, 17, 2, 1, 1),
      ...op(19, 2),
      ...op(33, 3, 2),
      ...op(54, 2, 4, 0, 3),
      ...op(248, 5),
      ...op(253),
      ...op(56),
    ]).buffer,
  );
  const OrigUint32Array = globalThis.Uint32Array;
  let u32MissAllocs = 0;
  globalThis.Uint32Array = function (...args) {
    u32MissAllocs++;
    return new OrigUint32Array(...args);
  };
  let wgsl = "";
  try {
    wgsl = translateSpirvToWgsl(spv);
  } finally {
    globalThis.Uint32Array = OrigUint32Array;
  }
  assert.match(wgsl, /@compute/);
  assert.equal(u32MissAllocs, 1);

  // 4. parseWgslResourceBindings reuses EMPTY_WGSL_BINDINGS when no bindings exist
  const emptyA = parseWgslResourceBindings("@compute @workgroup_size(1) fn main() {}");
  const emptyB = parseWgslResourceBindings("@vertex fn vs() -> @builtin(position) vec4<f32> { return vec4<f32>(0.0); }");
  assert.equal(emptyA.length, 0);
  assert.equal(emptyA, emptyB);

  // 5. parseWgslResourceBindings hits 1-entry MRU cache without Map.prototype.get on consecutive calls
  const mruWgsl = "@group(1) @binding(3) var<uniform> mru_ubo : vec4<f32>;\n";
  const mruFirst = parseWgslResourceBindings(mruWgsl);
  const origMapGet = Map.prototype.get;
  let mapGetCalls = 0;
  Map.prototype.get = function (...args) {
    mapGetCalls += 1;
    return origMapGet.apply(this, args);
  };
  try {
    assert.equal(parseWgslResourceBindings(mruWgsl), mruFirst);
    assert.equal(mapGetCalls, 0);
  } finally {
    Map.prototype.get = origMapGet;
  }
});

test("SpirvToWgsl translates D3D9/D3D11 depth/stencil BuiltIns (FrontFacing, SampleId, FragDepth), Flat/NoPerspective interpolation, and dynamic SSBO/UB AccessChain", () => {
  const op = (word0, ...args) => [word0 | ((1 + args.length) << 16), ...args];
  const spv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 42, 0,
      ...op(17, 1), // OpCapability Shader
      ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
      // Fragment entryPoint (execModel=4, id=1, "main", interfaces 10,11,12,13,14,15)
      ...op(15, 4, 1, 0x6e69616d, 0, 10, 11, 12, 13, 14, 15),
      ...op(16, 1, 7), // OpExecutionMode OriginUpperLeft
      // Decorations
      ...op(71, 10, 11, 17), // BuiltIn FrontFacing
      ...op(71, 11, 11, 18), // BuiltIn SampleId
      ...op(71, 12, 30, 0),  // Location 0
      ...op(71, 12, 14),     // Flat
      ...op(71, 13, 30, 1),  // Location 1
      ...op(71, 13, 13),     // NoPerspective
      ...op(71, 14, 30, 0),  // Location 0 (output color)
      ...op(71, 15, 11, 22), // BuiltIn FragDepth
      // Dynamic SSBO (BufferBlock on struct 25, set 0, binding 2)
      ...op(71, 25, 3),      // BufferBlock
      ...op(72, 25, 0, 35, 0), // MemberDecorate Offset 0
      ...op(71, 27, 34, 0),  // DescriptorSet 0
      ...op(71, 27, 33, 2),  // Binding 2
      // Types
      ...op(19, 2),          // void
      ...op(20, 3),          // bool
      ...op(21, 4, 32, 1),   // i32
      ...op(22, 5, 32),      // f32
      ...op(23, 6, 5, 4),    // vec4<f32>
      ...op(33, 7, 2),       // fn () -> void
      ...op(32, 8, 1, 3),    // ptr Input bool
      ...op(32, 9, 1, 4),    // ptr Input i32
      ...op(32, 16, 1, 6),   // ptr Input vec4<f32>
      ...op(32, 17, 3, 6),   // ptr Output vec4<f32>
      ...op(32, 18, 3, 5),   // ptr Output f32
      ...op(29, 24, 6),      // OpTypeRuntimeArray vec4<f32>
      ...op(30, 25, 24),     // OpTypeStruct { rarray<vec4<f32>> }
      ...op(32, 26, 2, 25),  // ptr Uniform struct 25 (BufferBlock -> storage, read_write)
      ...op(32, 28, 2, 6),   // ptr Uniform vec4<f32>
      // Constants
      ...op(43, 4, 29, 0),   // i32 0
      ...op(43, 5, 30, 0x3f000000), // f32 0.5
      // Variables
      ...op(59, 8, 10, 1),   // FrontFacing
      ...op(59, 9, 11, 1),   // SampleId
      ...op(59, 16, 12, 1),  // flat vec4<f32>
      ...op(59, 16, 13, 1),  // noperspective vec4<f32>
      ...op(59, 17, 14, 3),  // out color
      ...op(59, 18, 15, 3),  // out FragDepth
      ...op(59, 26, 27, 2),  // SSBO var
      // Function body
      ...op(54, 2, 1, 0, 7),
      ...op(248, 31),
      ...op(61, 3, 32, 10),  // load FrontFacing
      ...op(61, 4, 33, 11),  // load SampleId -> i32(...)
      ...op(65, 28, 34, 27, 29, 33), // AccessChain into SSBO[0][SampleId] -> %34
      ...op(61, 6, 35, 34),  // load SSBO[SampleId]
      ...op(62, 14, 35),     // store color
      ...op(62, 15, 30),     // store FragDepth = 0.5
      ...op(253),
      ...op(56),
    ]).buffer,
  );

  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, /@builtin\(front_facing\) .*?: bool/);
  assert.match(wgsl, /@builtin\(sample_index\) .*?: u32/);
  assert.match(wgsl, /@location\(0\) @interpolate\(flat\) .*?: vec4<f32>/);
  assert.match(wgsl, /@location\(1\) @interpolate\(linear\) .*?: vec4<f32>/);
  assert.match(wgsl, /@builtin\(frag_depth\) .*?: f32/);
  assert.match(wgsl, /var<storage, read_write>/);
  assert.match(wgsl, /i32\(in\./);
  assert.match(wgsl, /\[.*\]/);

  // Verify AccessChain on out-of-bounds struct member throws a clear SpirvToWgsl error
  const badChainSpv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 20, 0,
      ...op(17, 1),
      ...op(14, 0, 1),
      ...op(15, 5, 1, 0x6e69616d, 0),
      ...op(16, 1, 17, 1, 1, 1),
      ...op(19, 2),
      ...op(21, 3, 32, 1),
      ...op(30, 4, 3),
      ...op(32, 5, 12, 4),
      ...op(32, 6, 12, 3),
      ...op(33, 7, 2),
      ...op(43, 3, 8, 9), // member index 9 (OOB)
      ...op(59, 5, 9, 12),
      ...op(54, 2, 1, 0, 7),
      ...op(248, 10),
      ...op(65, 6, 11, 9, 8, 8), // extra index into undefined member type
      ...op(253),
      ...op(56),
    ]).buffer,
  );
  assert.throws(() => translateSpirvToWgsl(badChainSpv), /AccessChain on unknown type/);
});

test("SpirvToWgsl forwards ConstOffset on Dref shadow sampling and Grad/ConstOffset on Proj sampling", () => {
  const op = (word0, ...args) => [word0 | ((1 + args.length) << 16), ...args];
  const spv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 42, 0,
      ...op(17, 1), // OpCapability Shader
      ...op(14, 0, 1), // OpMemoryModel Logical GLSL450
      ...op(15, 4, 1, 0x6e69616d, 0, 14), // Fragment "main"
      ...op(16, 1, 7), // OriginUpperLeft
      ...op(71, 12, 34, 0), // DescriptorSet 0
      ...op(71, 12, 33, 0), // Binding 0 (depth sampler)
      ...op(71, 13, 34, 0), // DescriptorSet 0
      ...op(71, 13, 33, 1), // Binding 1 (color sampler)
      ...op(71, 14, 30, 0), // Location 0 output
      // Types
      ...op(19, 2), // void
      ...op(21, 3, 32, 1), // i32
      ...op(22, 4, 32), // f32
      ...op(23, 5, 4, 2), // vec2<f32>
      ...op(23, 6, 4, 4), // vec4<f32>
      ...op(23, 7, 3, 2), // vec2<i32>
      ...op(33, 8, 2), // fn () -> void
      ...op(25, 9, 4, 1, 1, 0, 0, 1, 0), // depth 2d image
      ...op(27, 10, 9), // sampled depth image
      ...op(25, 11, 4, 1, 0, 0, 0, 1, 0), // color 2d image
      ...op(27, 15, 11), // sampled color image
      ...op(32, 16, 0, 10), // ptr UniformConstant sampled depth
      ...op(32, 17, 0, 15), // ptr UniformConstant sampled color
      ...op(32, 18, 3, 6), // ptr Output vec4<f32>
      // Constants
      ...op(43, 3, 20, 1), // i32 1
      ...op(44, 7, 21, 20, 20), // vec2<i32>(1, 1)
      ...op(43, 4, 22, 0x3f000000), // f32 0.5
      ...op(44, 5, 23, 22, 22), // vec2<f32>(0.5, 0.5)
      ...op(44, 6, 24, 22, 22, 22, 22), // vec4<f32>(0.5)
      // Variables
      ...op(59, 16, 12, 0), // depth sampled_image
      ...op(59, 17, 13, 0), // color sampled_image
      ...op(59, 18, 14, 3), // out color
      // Body
      ...op(54, 2, 1, 0, 8),
      ...op(248, 30),
      ...op(61, 10, 31, 12), // load depth sampled_image
      ...op(61, 15, 32, 13), // load color sampled_image
      // Dref implicit + ConstOffset (0x08)
      ...op(89, 4, 33, 31, 23, 22, 0x08, 21),
      // Dref explicit + Lod | ConstOffset (0x0a)
      ...op(90, 4, 34, 31, 23, 22, 0x0a, 22, 21),
      // Proj explicit + Grad | ConstOffset (0x0c)
      ...op(92, 6, 35, 32, 24, 0x0c, 23, 23, 21),
      ...op(62, 14, 35),
      ...op(253),
      ...op(56),
    ]).buffer,
  );

  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, /textureSampleCompare\(tex_12, tex_12_sampler, .*vec2<i32>\(1i, 1i\)\)/);
  assert.match(wgsl, /textureSampleCompareLevel\(tex_12, tex_12_sampler, .*vec2<i32>\(1i, 1i\)\)/);
  assert.match(wgsl, /textureSampleGrad\(tex_13, tex_13_sampler, .*\.xy \/ .*\.w\).*vec2<i32>\(1i, 1i\)\)/);
});

test("SpirvToWgsl handles ImageFetch on 2D array / storage textures and ImageQuerySizeLod on 3D vs 2D array", () => {
  const op = (word0, ...args) => [word0 | ((1 + args.length) << 16), ...args];
  const spv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 50, 0,
      ...op(17, 1), // Shader
      ...op(14, 0, 1), // Logical GLSL450
      ...op(15, 4, 1, 0x6e69616d, 0, 14), // Fragment "main"
      ...op(16, 1, 7), // OriginUpperLeft
      ...op(71, 10, 34, 0), // DescriptorSet 0
      ...op(71, 10, 33, 0), // Binding 0 (2d_array)
      ...op(71, 11, 34, 0), // DescriptorSet 0
      ...op(71, 11, 33, 1), // Binding 1 (storage_2d)
      ...op(71, 12, 34, 0), // DescriptorSet 0
      ...op(71, 12, 33, 2), // Binding 2 (3d)
      ...op(71, 14, 30, 0), // Location 0 out
      // Types
      ...op(19, 2), // void
      ...op(21, 3, 32, 1), // i32
      ...op(22, 4, 32), // f32
      ...op(23, 5, 4, 4), // vec4<f32>
      ...op(23, 6, 3, 2), // vec2<i32>
      ...op(23, 7, 3, 3), // vec3<i32>
      ...op(33, 8, 2), // fn () -> void
      ...op(25, 20, 4, 1, 0, 1, 0, 1, 0), // texture_2d_array<f32> (dim=1, arrayed=1, sampled=1)
      ...op(25, 21, 4, 1, 0, 0, 0, 2, 1), // texture_storage_2d (dim=1, arrayed=0, sampled=2)
      ...op(25, 22, 4, 2, 0, 0, 0, 1, 0), // texture_3d<f32> (dim=2, arrayed=0, sampled=1)
      ...op(32, 23, 0, 20), // ptr UniformConstant 2d_array
      ...op(32, 24, 0, 21), // ptr UniformConstant storage_2d
      ...op(32, 25, 0, 22), // ptr UniformConstant 3d
      ...op(32, 26, 3, 5), // ptr Output vec4<f32>
      // Constants
      ...op(43, 3, 30, 0), // i32 0
      ...op(43, 3, 31, 1), // i32 1
      ...op(44, 6, 32, 30, 31), // vec2<i32>(0, 1)
      ...op(44, 7, 33, 30, 31, 31), // vec3<i32>(0, 1, 1)
      // Vars
      ...op(59, 23, 10, 0),
      ...op(59, 24, 11, 0),
      ...op(59, 25, 12, 0),
      ...op(59, 26, 14, 3),
      // Body
      ...op(54, 2, 1, 0, 8),
      ...op(248, 40),
      ...op(61, 20, 41, 10), // load 2d_array
      ...op(61, 21, 42, 11), // load storage_2d
      ...op(61, 22, 43, 12), // load 3d
      ...op(95, 5, 44, 41, 33, 0x02, 31), // ImageFetch 2d_array with Lod=1
      ...op(95, 5, 45, 42, 32), // ImageFetch storage_2d (no lod)
      ...op(103, 7, 46, 43, 30), // ImageQuerySizeLod 3d -> vec3<i32>
      ...op(103, 7, 47, 41, 30), // ImageQuerySizeLod 2d_array -> vec3<i32>
      ...op(62, 14, 44),
      ...op(253),
      ...op(56),
    ]).buffer,
  );

  const wgsl = translateSpirvToWgsl(spv);
  assert.match(wgsl, /textureLoad\(tex_10, \(vec3<i32>\(0i, 1i, 1i\)\)\.xy, \(vec3<i32>\(0i, 1i, 1i\)\)\.z, 1i\)/);
  assert.match(wgsl, /textureLoad\(tex_11, vec2<i32>\(0i, 1i\)\)/);
  assert.match(wgsl, /vec3<i32>\(textureDimensions\(tex_12, 0i\)\)/);
  assert.match(wgsl, /vec3<i32>\(vec2<i32>\(textureDimensions\(tex_10, 0i\)\), i32\(textureNumLayers\(tex_10\)\)\)/);
});

test("SpirvToWgsl handles OpDot (DP3/DP4), arrayed 2d_array sampling, and 3D/1D projective sampling", () => {
  const op = (word0, ...args) => [word0 | ((1 + args.length) << 16), ...args];
  const f32Bits = (v) => {
    const dv = new DataView(new ArrayBuffer(4));
    dv.setFloat32(0, v, true);
    return dv.getUint32(0, true);
  };
  const spv = new Uint8Array(
    new Uint32Array([
      0x07230203, 0x00010000, 0, 70, 0,
      ...op(17, 1), // Shader
      ...op(14, 0, 1), // Logical GLSL450
      ...op(15, 4, 1, 0x6e69616d, 0, 14), // Fragment "main"
      ...op(16, 1, 7), // OriginUpperLeft
      ...op(71, 10, 34, 0), // DescriptorSet 0
      ...op(71, 10, 33, 0), // Binding 0 (2d_array)
      ...op(71, 11, 34, 0), // DescriptorSet 0
      ...op(71, 11, 33, 1), // Binding 1 (3d)
      ...op(71, 12, 34, 0), // DescriptorSet 0
      ...op(71, 12, 33, 2), // Binding 2 (1d)
      ...op(71, 14, 30, 0), // Location 0 out
      // Types
      ...op(19, 2), // void
      ...op(22, 4, 32), // f32
      ...op(23, 5, 4, 2), // vec2<f32>
      ...op(23, 6, 4, 3), // vec3<f32>
      ...op(23, 7, 4, 4), // vec4<f32>
      ...op(33, 8, 2), // fn () -> void
      ...op(25, 20, 4, 1, 0, 1, 0, 1, 0), // texture_2d_array<f32> (dim=1, arrayed=1, sampled=1)
      ...op(25, 21, 4, 2, 0, 0, 0, 1, 0), // texture_3d<f32> (dim=2, arrayed=0, sampled=1)
      ...op(25, 22, 4, 0, 0, 0, 0, 1, 0), // texture_1d<f32> (dim=0, arrayed=0, sampled=1)
      ...op(27, 23, 20), // SampledImage 2d_array
      ...op(27, 24, 21), // SampledImage 3d
      ...op(27, 25, 22), // SampledImage 1d
      ...op(32, 26, 0, 23), // ptr UniformConstant SampledImage 2d_array
      ...op(32, 27, 0, 24), // ptr UniformConstant SampledImage 3d
      ...op(32, 28, 0, 25), // ptr UniformConstant SampledImage 1d
      ...op(32, 29, 3, 7), // ptr Output vec4<f32>
      // Constants
      ...op(43, 4, 30, f32Bits(0.5)), // f32 0.5
      ...op(43, 4, 31, f32Bits(1.0)), // f32 1.0
      ...op(44, 5, 32, 30, 31), // vec2<f32>(0.5, 1.0)
      ...op(44, 6, 33, 30, 30, 31), // vec3<f32>(0.5, 0.5, 1.0)
      ...op(44, 7, 34, 30, 30, 30, 31), // vec4<f32>(0.5, 0.5, 0.5, 1.0)
      // Vars
      ...op(59, 26, 10, 0),
      ...op(59, 27, 11, 0),
      ...op(59, 28, 12, 0),
      ...op(59, 29, 14, 3),
      // Body
      ...op(54, 2, 1, 0, 8),
      ...op(248, 40),
      ...op(61, 23, 41, 10), // load SampledImage 2d_array
      ...op(61, 24, 42, 11), // load SampledImage 3d
      ...op(61, 25, 43, 12), // load SampledImage 1d
      // OpImageSampleExplicitLod on 2d_array with Lod=0.5
      ...op(88, 7, 44, 41, 33, 0x02, 30),
      // OpImageSampleProjImplicitLod on 3d (vec4 -> .xyz / .w)
      ...op(91, 7, 45, 42, 34),
      // OpImageSampleProjImplicitLod on 1d (vec2 -> .x / .y)
      ...op(91, 7, 46, 43, 32),
      // OpDot DP3 & DP4
      ...op(148, 4, 47, 33, 33),
      ...op(148, 4, 48, 34, 34),
      ...op(80, 7, 49, 47, 48, 47, 48), // CompositeConstruct vec4(dp3, dp4, dp3, dp4)
      ...op(62, 14, 49),
      ...op(253),
      ...op(56),
    ]).buffer,
  );

  const wgsl = translateSpirvToWgsl(spv);
  assert.match(
    wgsl,
    /textureSampleLevel\(tex_10, tex_10_sampler, \(vec3<f32>\([^)]+\)\)\.xy, i32\(\(vec3<f32>\([^)]+\)\)\.z\), 0\.5\)/,
  );
  assert.match(wgsl, /textureSample\(tex_11, tex_11_sampler, \(vec4<f32>\([^)]+\)\.xyz \/ vec4<f32>\([^)]+\)\.w\)\)/);
  assert.match(wgsl, /textureSample\(tex_12, tex_12_sampler, \(vec2<f32>\([^)]+\)\.x \/ vec2<f32>\([^)]+\)\.y\)\)/);
  assert.match(wgsl, /dot\(vec3<f32>\([^)]+\), vec3<f32>\([^)]+\)\)/);
  assert.match(wgsl, /dot\(vec4<f32>\([^)]+\), vec4<f32>\([^)]+\)\)/);
});
