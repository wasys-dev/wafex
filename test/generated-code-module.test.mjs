// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import test from "node:test";

import { inspectGeneratedCode } from "../Source/Interface/Utils/GeneratedCodeModule.mjs";

function uleb(value) {
  const out = [];
  do {
    const next = value % 128;
    value = Math.floor(value / 128);
    out.push(next | (value ? 0x80 : 0));
  } while (value);
  return out;
}

const vec = (entries) => [...uleb(entries.length), ...entries.flat()];
const ascii = (s) => vec(Array.from(new TextEncoder().encode(s)));
const sec = (id, payload) => [id, ...vec(payload)];
const envImport = (field, kind, desc) => [...ascii("env"), ...ascii(field), kind, ...desc];

function buildModule({
  typeCount = 1,
  blockTypeIdx = 0,
  blockCount = 1,
  helperCount = 0,
  memoryDesc = [7, 0, 2],
  tableDesc = [0x70, 4, 0],
  exportNameFn = (i) => `b${i}`,
  extraSection = null,
} = {}) {
  const types = [];
  for (let i = 0; i < typeCount; i++) {
    types.push(i === blockTypeIdx ? [0x60, 1, 0x7e, 1, 0x7e] : [0x60, 0, 0]);
  }
  const imports = [
    envImport("memory", 2, memoryDesc),
    envImport("__indirect_function_table", 1, tableDesc),
  ];
  for (let h = 0; h < helperCount; h++) {
    imports.push(envImport(`h${h}`, 0, uleb(0)));
  }
  const funcs = Array.from({ length: blockCount }, () => uleb(blockTypeIdx));
  const exports = Array.from({ length: blockCount }, (_, i) => [
    ...ascii(exportNameFn(i)),
    0,
    ...uleb(helperCount + i),
  ]);
  const bodies = Array.from({ length: blockCount }, () => vec([0, 0x20, 0, 0x0b]));

  return Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec(types)),
    ...sec(2, vec(imports)),
    ...sec(3, vec(funcs)),
    ...sec(7, vec(exports)),
    ...(extraSection ?? []),
    ...sec(10, vec(bodies)),
  ]);
}

test("inspectGeneratedCode validates standard, multi-block, helper-import, and >31 type-index modules", () => {
  const simple = buildModule({ blockCount: 12, helperCount: 2 });
  inspectGeneratedCode(simple, 12);

  // Exercise extraBlockTypes (type index >= 31)
  const manyTypes = buildModule({ typeCount: 35, blockTypeIdx: 33, blockCount: 2 });
  inspectGeneratedCode(manyTypes, 2);
});

test("inspectGeneratedCode rejects malformed headers, bad counts, unexpected sections, and ABI/export mismatches", () => {
  const valid = buildModule();
  assert.throws(() => inspectGeneratedCode(null, 1), TypeError);
  assert.throws(() => inspectGeneratedCode(valid, 0), TypeError);
  assert.throws(() => inspectGeneratedCode(valid, 1.5), TypeError);
  assert.throws(() => inspectGeneratedCode(new Uint8Array([0, 0x61, 0x73, 0x6d]), 1), TypeError);
  assert.throws(() => inspectGeneratedCode(valid, 2), TypeError);

  // Unexpected start section (id = 8)
  const withStart = buildModule({ extraSection: sec(8, [0]) });
  assert.throws(() => inspectGeneratedCode(withStart, 1), /unexpected section 8/);

  // Non-zero memory min or missing memory max or non-shared memory
  assert.throws(() => inspectGeneratedCode(buildModule({ memoryDesc: [7, 1, 2] }), 1), TypeError);
  assert.throws(() => inspectGeneratedCode(buildModule({ memoryDesc: [7, 0, 0] }), 1), TypeError);
  assert.throws(() => inspectGeneratedCode(buildModule({ memoryDesc: [5, 0, 2] }), 1), TypeError);

  // Wrong block ABI (type 0 is () -> () when blockTypeIdx = 1 and type 0 is empty)
  const badAbi = buildModule({ typeCount: 2, blockTypeIdx: 1 });
  // Flip function 0's type index to 0 by constructing a 2-type module with blockTypeIdx=0? No, use typeCount=2 where type 0 is ()->() and func uses 0:
  const badAbiBytes = Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 0, 0], [0x60, 1, 0x7e, 1, 0x7e]])),
    ...sec(2, vec([envImport("memory", 2, [7, 0, 2]), envImport("__indirect_function_table", 1, [0x70, 4, 0])])),
    ...sec(3, vec([[0]])),
    ...sec(7, vec([[...ascii("b0"), 0, 0]])),
    ...sec(10, vec([vec([0, 0x0b])])),
  ]);
  assert.throws(() => inspectGeneratedCode(badAbiBytes, 1), /block ABI/);
  assert.doesNotThrow(() => inspectGeneratedCode(badAbi, 1));

  // Bad export names ("b00", "c0")
  assert.throws(() => inspectGeneratedCode(buildModule({ exportNameFn: () => "b00" }), 1), /unexpected block export/);
  assert.throws(() => inspectGeneratedCode(buildModule({ exportNameFn: () => "c0" }), 1), /unexpected block export/);
});

test("inspectGeneratedCode enforces u64NonZero, u32 overflow, custom sections, out-of-order sections, and oversized export names", () => {
  // Custom section (id=0) is allowed anywhere without breaking section order
  const withCustom = buildModule({ extraSection: sec(0, [1, 2, 3, 4]) });
  assert.doesNotThrow(() => inspectGeneratedCode(withCustom, 1));

  // Duplicate / out-of-order section (e.g. second type section id=1 after code)
  assert.throws(() => inspectGeneratedCode(buildModule({ extraSection: sec(1, [0]) }), 1), /duplicate or out-of-order section/);

  // Non-zero table64 minimum (flags=4, min=1) rejected
  assert.throws(
    () =>
      inspectGeneratedCode(
        Uint8Array.from([
          0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
          ...sec(1, vec([[0x60, 1, 0x7e, 1, 0x7e]])),
          ...sec(2, vec([envImport("memory", 2, [7, 0, 2]), envImport("__indirect_function_table", 1, [0x70, 4, 1])])),
          ...sec(3, vec([[0]])),
          ...sec(7, vec([[...ascii("b0"), 0, 0]])),
          ...sec(10, vec([vec([0, 0x0b])])),
        ]),
        1,
      ),
    /zero-minimum funcref table64/,
  );

  // u64 overflow in memory maximum (10th LEB128 byte > 1)
  assert.throws(
    () =>
      inspectGeneratedCode(
        buildModule({ memoryDesc: [7, 0, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02] }),
        1,
      ),
    /u64 overflow/,
  );

  // u32 overflow in section length (5th LEB128 byte > 15)
  assert.throws(
    () => inspectGeneratedCode(Uint8Array.from([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1, 0x80, 0x80, 0x80, 0x80, 0x10]), 1),
    /u32 overflow/,
  );

  // Oversized (>11 char) block export name rejected
  assert.throws(
    () => inspectGeneratedCode(buildModule({ exportNameFn: () => "b12345678901" }), 1),
    /unexpected block export/,
  );
});

test("inspectGeneratedCode rejects trailing section payload, duplicate/missing arena imports, missing sections, and handles subarray slices", () => {
  // Trailing unconsumed byte in export section (id=7)
  const trailingExport = Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 1, 0x7e, 1, 0x7e]])),
    ...sec(2, vec([envImport("memory", 2, [7, 0, 2]), envImport("__indirect_function_table", 1, [0x70, 4, 0])])),
    ...sec(3, vec([[0]])),
    ...sec(7, [...vec([[...ascii("b0"), 0, 0]]), 0x00]),
    ...sec(10, vec([vec([0, 0x0b])])),
  ]);
  assert.throws(() => inspectGeneratedCode(trailingExport, 1), /unconsumed section payload/);

  // Duplicate memory import
  const dupMemory = Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 1, 0x7e, 1, 0x7e]])),
    ...sec(
      2,
      vec([
        envImport("memory", 2, [7, 0, 2]),
        envImport("memory", 2, [7, 0, 2]),
        envImport("__indirect_function_table", 1, [0x70, 4, 0]),
      ]),
    ),
    ...sec(3, vec([[0]])),
    ...sec(7, vec([[...ascii("b0"), 0, 0]])),
    ...sec(10, vec([vec([0, 0x0b])])),
  ]);
  assert.throws(() => inspectGeneratedCode(dupMemory, 1), /unexpected import/);

  // Missing table import
  const missingTable = Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 1, 0x7e, 1, 0x7e]])),
    ...sec(2, vec([envImport("memory", 2, [7, 0, 2])])),
    ...sec(3, vec([[0]])),
    ...sec(7, vec([[...ascii("b0"), 0, 0]])),
    ...sec(10, vec([vec([0, 0x0b])])),
  ]);
  assert.throws(() => inspectGeneratedCode(missingTable, 1), /missing arena imports/);

  // Missing code section
  const missingCode = Uint8Array.from([
    0x00, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...sec(1, vec([[0x60, 1, 0x7e, 1, 0x7e]])),
    ...sec(2, vec([envImport("memory", 2, [7, 0, 2]), envImport("__indirect_function_table", 1, [0x70, 4, 0])])),
    ...sec(3, vec([[0]])),
    ...sec(7, vec([[...ascii("b0"), 0, 0]])),
  ]);
  assert.throws(() => inspectGeneratedCode(missingCode, 1), /missing definitions, exports, or code/);

  // Non-zero byteOffset subarray works cleanly even after prior thrown errors
  const valid = buildModule({ blockCount: 3 });
  const padded = new Uint8Array(valid.length + 16);
  padded.set(valid, 8);
  assert.doesNotThrow(() => inspectGeneratedCode(padded.subarray(8, 8 + valid.length), 3));
});
