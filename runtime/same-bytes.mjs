// SPDX-License-Identifier: MIT
// Compare the exact views. Cache admission never substitutes for MM validation.
const compare = typeof process !== 'undefined' && process.versions?.node
  ? globalThis.Buffer?.compare : undefined;

// The memo owns these views alongside its staged and saved byte spans.
// Cache the addressing metadata only. The bytes are read again on every hit.
export function comparisonView(bytes) {
  return !compare && bytes.length >= 512
    ? new DataView(bytes.buffer, bytes.byteOffset, bytes.length) : null;
}

export function sameViews(x, y) {
  const length = x.byteLength;
  if (length !== y.byteLength) return false;
  let i = 0;
  for (; i + 16 <= length; i += 16) {
    if ((x.getUint32(i, true) ^ y.getUint32(i, true)) |
        (x.getUint32(i + 4, true) ^ y.getUint32(i + 4, true)) |
        (x.getUint32(i + 8, true) ^ y.getUint32(i + 8, true)) |
        (x.getUint32(i + 12, true) ^ y.getUint32(i + 12, true))) return false;
  }
  for (; i < length; ++i) if (x.getUint8(i) !== y.getUint8(i)) return false;
  return true;
}

export function sameBytes(a, b) {
  const length = a.length;
  if (length !== b.length) return false;
  if (compare) return compare(a, b) === 0;
  if (length >= 512) {
    // Avoid allocating views on early mismatches outside the memo.
    for (let i = 0; i < 8; ++i) if (a[i] !== b[i]) return false;
    return sameViews(comparisonView(a), comparisonView(b));
  }
  for (let i = 0; i < length; ++i) if (a[i] !== b[i]) return false;
  return true;
}
