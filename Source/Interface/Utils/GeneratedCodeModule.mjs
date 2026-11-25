// SPDX-License-Identifier: MIT

const header = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0];
const utf8 = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });

const invalid = message => {
  throw new TypeError(`invalid generated code module: ${message}`);
};

class Reader {
  constructor(bytes) {
    this.bytes = bytes;
    this.offset = 0;
  }

  get remaining() {
    return this.bytes.byteLength - this.offset;
  }

  byte() {
    if (!this.remaining) invalid("unexpected end");
    return this.bytes[this.offset++];
  }

  take(length) {
    if (length > this.remaining) invalid("truncated payload");
    const offset = this.offset;
    this.offset += length;
    return this.bytes.subarray(offset, this.offset);
  }

  u32() {
    let result = 0;
    for (let shift = 0; shift <= 28; shift += 7) {
      const byte = this.byte();
      if (shift === 28 && byte > 15) invalid("u32 overflow");
      result += (byte & 127) * 2 ** shift;
      if (!(byte & 128)) return result;
    }
    invalid("u32 overflow");
  }

  name() {
    return utf8.decode(this.take(this.u32()));
  }

  count() {
    const count = this.u32();
    if (count > this.remaining) invalid("truncated vector");
    return count;
  }
}

function readTypes(section) {
  const count = section.count();
  const blockTypes = new Set();
  for (let i = 0; i < count; i++) {
    if (section.byte() !== 0x60) invalid("expected a function type");
    const params = section.take(section.count());
    const results = section.take(section.count());
    if (params.length === 1 && params[0] === 0x7e && results.length === 1 && results[0] === 0x7e) {
      blockTypes.add(i);
    }
  }
  return blockTypes;
}

function readImports(section) {
  let importedFunctions = 0;
  let memory = false;
  let table = false;
  const count = section.count();
  for (let i = 0; i < count; i++) {
    const module = section.name();
    const name = section.name();
    const kind = section.byte();
    if (module !== "env") invalid("expected an env import");
    if (kind === 0 && name !== "memory" && name !== "__indirect_function_table") {
      section.u32(); // The engine validates the helper's declared type.
      importedFunctions++;
    } else if (kind === 1 && name === "__indirect_function_table" && !table) {
      if (section.byte() !== 0x70 || section.byte() !== 4 || section.u32() !== 0) {
        invalid("expected the arena's zero-minimum funcref table64");
      }
      table = true;
    } else if (kind === 2 && name === "memory" && !memory) {
      if (section.byte() !== 7 || section.u32() !== 0 || section.u32() === 0) {
        invalid("expected zero-minimum shared memory64 with a maximum");
      }
      memory = true;
    } else {
      invalid("unexpected import");
    }
  }
  if (!table || !memory) invalid("missing arena imports");
  return importedFunctions;
}

/**
 * Checks the structural contract of private CodeManager output. The engine
 * still validates function bodies and import matching. Only trusted emitter
 * output is eligible. Function bodies can access the memory and table.
 */
export function inspectGeneratedCode(bytes, functionCount) {
  if (!Number.isSafeInteger(functionCount) || functionCount <= 0) invalid("invalid block count");
  const source = new Reader(bytes);
  if (!header.every(byte => source.byte() === byte)) invalid("wrong WebAssembly header");
  let previousSection = 0;
  let importedFunctions;
  let blockTypes;
  let definitions = false;
  let exports = false;
  let code = false;
  while (source.remaining) {
    const id = source.byte();
    const section = new Reader(source.take(source.u32()));
    if (id === 0) continue;
    if (id <= previousSection) invalid("duplicate or out-of-order section");
    previousSection = id;
    switch (id) {
      case 1:
        blockTypes = readTypes(section);
        break;
      case 2:
        importedFunctions = readImports(section);
        break;
      case 3:
        if (section.count() !== functionCount) invalid("definition count mismatch");
        for (let i = 0; i < functionCount; i++) {
          if (!blockTypes?.has(section.u32())) invalid("expected the (i64) -> i64 block ABI");
        }
        definitions = true;
        break;
      case 7:
        if (importedFunctions === undefined || section.count() !== functionCount) {
          invalid("export count or imports mismatch");
        }
        for (let i = 0; i < functionCount; i++) {
          if (section.name() !== `b${i}` || section.byte() !== 0 || section.u32() !== importedFunctions + i) {
            invalid("unexpected block export");
          }
        }
        exports = true;
        break;
      case 10:
        // Compilation validates bodies. Admitting only these sections keeps
        // instantiation from running a start function or writing segments.
        code = true;
        continue;
      default:
        invalid(`unexpected section ${id}`);
    }
    if (section.remaining) invalid("unconsumed section payload");
  }
  if (!definitions || !exports || !code) invalid("missing definitions, exports, or code");
}
