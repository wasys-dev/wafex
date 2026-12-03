// SPDX-License-Identifier: MIT
import test from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

import { parseWgslResourceBindings, translateSpirvToWgsl } from "../runtime/private-gpu/SpirvToWgsl.js";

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
  const { getCacheStats } = await import("../runtime/private-gpu/SpirvToWgsl.js");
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
  const { getCacheStats } = await import("../runtime/private-gpu/SpirvToWgsl.js");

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
  const { parseWgslResourceBindings } = await import("../runtime/private-gpu/SpirvToWgsl.js");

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
  assert.match(pcWgsl, /\/\* fex_push_const \*\/ @group\(1\) @binding\(0\) var<uniform> pc:/);

  // 3. parseWgslResourceBindings handles @binding(B) @group(G) order and multi-line declarations
  const sampleWgsl = `
@binding(3) @group(2)
var<storage, read_write> rw_buf : array<u32>;
/* fex_push_const */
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
