// SPDX-License-Identifier: MIT

const IS_LITTLE_ENDIAN = (() => {
  const buf = new ArrayBuffer(4);
  new Uint32Array(buf)[0] = 0x01020304;
  return new Uint8Array(buf)[0] === 4;
})();

function clampByte(v) {
  if (!Number.isFinite(v)) return v === Infinity ? 255 : 0;
  const n = Math.round(v * 255);
  return n < 0 ? 0 : n > 255 ? 255 : n;
}

export function clearRgbaBuffer(fb, width, height, viewport, r, g, b, a) {
  if (!fb || typeof fb.byteLength !== "number" || width <= 0 || height <= 0 || fb.byteLength < width * height * 4) {
    return;
  }
  const cr = clampByte(r);
  const cg = clampByte(g);
  const cb = clampByte(b);
  const ca = clampByte(a);
  const vx = viewport ? Math.max(0, viewport.x | 0) : 0;
  const vy = viewport ? Math.max(0, viewport.y | 0) : 0;
  const vw = viewport ? Math.min(width - vx, Math.max(0, viewport.width | 0)) : width;
  const vh = viewport ? Math.min(height - vy, Math.max(0, viewport.height | 0)) : height;
  if (vw <= 0 || vh <= 0) return;

  if (IS_LITTLE_ENDIAN && ArrayBuffer.isView(fb) && (fb.byteOffset & 3) === 0 && (fb.byteLength & 3) === 0) {
    const rgba32 = (cr | (cg << 8) | (cb << 16) | (ca << 24)) >>> 0;
    const fb32 = new Uint32Array(fb.buffer, fb.byteOffset, fb.byteLength >>> 2);
    if (vx === 0 && vw === width) {
      fb32.fill(rgba32, vy * width, (vy + vh) * width);
      return;
    }
    const yEnd = vy + vh;
    for (let y = vy; y < yEnd; y++) {
      const rowStart = y * width + vx;
      fb32.fill(rgba32, rowStart, rowStart + vw);
    }
    return;
  }

  for (let y = vy; y < vy + vh; y++) {
    let off = (y * width + vx) * 4;
    for (let x = 0; x < vw; x++) {
      fb[off] = cr;
      fb[off + 1] = cg;
      fb[off + 2] = cb;
      fb[off + 3] = ca;
      off += 4;
    }
  }
}

function edgeFn(ax, ay, bx, by, cx, cy) {
  return (cx - ax) * (by - ay) - (cy - ay) * (bx - ax);
}

/**
 * Deterministic software triangle rasterizer for headless / no-WebGPU fallback.
 * Reads (x, y) NDC positions from vertexBytes when available, or synthesizes a
 * centered NDC triangle when vertexBytes is absent.
 */
export function drawTrianglesToRgbaBuffer(
  fb,
  width,
  height,
  viewport,
  { vertexBytes = null, stride = 0, offset = 0, first = 0, count = 3 } = {},
) {
  if (!fb || typeof fb.byteLength !== "number" || width <= 0 || height <= 0 || fb.byteLength < width * height * 4) {
    return;
  }
  const vx = viewport ? Math.max(0, viewport.x | 0) : 0;
  const vy = viewport ? Math.max(0, viewport.y | 0) : 0;
  const vw = viewport ? Math.min(width - vx, Math.max(0, viewport.width | 0)) : width;
  const vh = viewport ? Math.min(height - vy, Math.max(0, viewport.height | 0)) : height;
  if (vw <= 0 || vh <= 0 || count < 3) return;

  let view = null;
  if (vertexBytes != null) {
    if (!vertexBytes.buffer || vertexBytes.buffer.byteLength === 0) {
      return;
    }
    view = new DataView(vertexBytes.buffer, vertexBytes.byteOffset, vertexBytes.byteLength);
  }
  const effectiveStride = stride > 0 ? stride : 8;
  const safeOffset = Number.isFinite(offset) && offset >= 0 ? offset : 0;
  const safeFirst = Number.isFinite(first) && first >= 0 ? first : 0;

  const halfW = vw * 0.5;
  const halfH = vh * 0.5;
  const centerX = vx + halfW;
  const centerY = vy + halfH;
  const viewLen = view ? view.byteLength : 0;

  const readScreenX = (index) => {
    let nx;
    if (view) {
      const byteOff = safeOffset + index * effectiveStride;
      if (byteOff >= 0 && byteOff + 8 <= viewLen) {
        nx = view.getFloat32(byteOff, true);
        return centerX + nx * halfW;
      }
    }
    const mod = index % 3;
    nx = mod === 0 ? 0.0 : mod === 1 ? -0.5 : 0.5;
    return centerX + nx * halfW;
  };

  const readScreenY = (index) => {
    let ny;
    if (view) {
      const byteOff = safeOffset + index * effectiveStride;
      if (byteOff >= 0 && byteOff + 8 <= viewLen) {
        ny = view.getFloat32(byteOff + 4, true);
        return centerY - ny * halfH;
      }
    }
    const mod = index % 3;
    ny = mod === 0 ? 0.5 : -0.5;
    return centerY - ny * halfH;
  };

  for (let i = 0; i + 2 < count; i += 3) {
    const idx0 = safeFirst + i;
    const x0 = readScreenX(idx0);
    const y0 = readScreenY(idx0);
    const x1 = readScreenX(idx0 + 1);
    const y1 = readScreenY(idx0 + 1);
    const x2 = readScreenX(idx0 + 2);
    const y2 = readScreenY(idx0 + 2);

    const area = edgeFn(x0, y0, x1, y1, x2, y2);
    if (!Number.isFinite(area) || area === 0) continue;
    const sign = area > 0 ? 1 : -1;
    const invArea = 1 / Math.abs(area);

    const minX = Math.max(vx, Math.floor(Math.min(x0, x1, x2)));
    const maxX = Math.min(vx + vw - 1, Math.ceil(Math.max(x0, x1, x2)));
    const minY = Math.max(vy, Math.floor(Math.min(y0, y1, y2)));
    const maxY = Math.min(vy + vh - 1, Math.ceil(Math.max(y0, y1, y2)));
    if (minX > maxX || minY > maxY) continue;

    const dx0 = (y2 - y1) * sign;
    const dy0 = -(x2 - x1) * sign;
    const dx1 = (y0 - y2) * sign;
    const dy1 = -(x0 - x2) * sign;
    const dx2 = (y1 - y0) * sign;
    const dy2 = -(x1 - x0) * sign;

    const startPx = minX + 0.5;
    const startPy = minY + 0.5;
    let w0Row = edgeFn(x1, y1, x2, y2, startPx, startPy) * sign;
    let w1Row = edgeFn(x2, y2, x0, y0, startPx, startPy) * sign;
    let w2Row = edgeFn(x0, y0, x1, y1, startPx, startPy) * sign;
    let rowBaseOff = (minY * width + minX) * 4;
    const rowStrideBytes = width * 4;

    for (let y = minY; y <= maxY; y++) {
      let w0 = w0Row;
      let w1 = w1Row;
      let w2 = w2Row;
      let off = rowBaseOff;
      for (let x = minX; x <= maxX; x++) {
        if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
          const b0 = w0 * invArea;
          const b1 = w1 * invArea;
          const b2 = w2 * invArea;
          fb[off] = Math.round(b0 * 255 + b1 * 64 + b2 * 64);
          fb[off + 1] = Math.round(b0 * 64 + b1 * 255 + b2 * 64);
          fb[off + 2] = Math.round(b0 * 64 + b1 * 64 + b2 * 255);
          fb[off + 3] = 255;
        }
        w0 += dx0;
        w1 += dx1;
        w2 += dx2;
        off += 4;
      }
      w0Row += dy0;
      w1Row += dy1;
      w2Row += dy2;
      rowBaseOff += rowStrideBytes;
    }
  }
}
