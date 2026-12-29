// SPDX-License-Identifier: MIT
// Compare the exact views. Cache admission never substitutes for MM validation.
const compare = typeof process !== 'undefined' && process.versions?.node
  ? globalThis.Buffer?.compare : undefined;

export function sameBytes(a, b) {
  const length = a.length;
  if (length !== b.length) return false;
  if (compare) return compare(a, b) === 0;
  let i = 0;
  // Large compiler snapshots are often unaligned slices of Wasm memory.
  // Check a short prefix before creating views, then compare complete words.
  if (length >= 512) {
    for (; i < 8; ++i) if (a[i] !== b[i]) return false;
    const x = new DataView(a.buffer, a.byteOffset, length);
    const y = new DataView(b.buffer, b.byteOffset, length);
    for (; i + 16 <= length; i += 16) {
      if ((x.getUint32(i, true) ^ y.getUint32(i, true)) |
          (x.getUint32(i + 4, true) ^ y.getUint32(i + 4, true)) |
          (x.getUint32(i + 8, true) ^ y.getUint32(i + 8, true)) |
          (x.getUint32(i + 12, true) ^ y.getUint32(i + 12, true))) return false;
    }
  }
  for (; i < length; ++i) if (a[i] !== b[i]) return false;
  return true;
}
