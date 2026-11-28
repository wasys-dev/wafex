// SPDX-License-Identifier: MIT

function clampByte(v) {
  const n = Math.round(v * 255);
  return n < 0 ? 0 : n > 255 ? 255 : n;
}

export function clearRgbaBuffer(fb, width, height, viewport, r, g, b, a) {
  const cr = clampByte(r);
  const cg = clampByte(g);
  const cb = clampByte(b);
  const ca = clampByte(a);
  const vx = viewport ? Math.max(0, viewport.x | 0) : 0;
  const vy = viewport ? Math.max(0, viewport.y | 0) : 0;
  const vw = viewport ? Math.min(width - vx, viewport.width >>> 0) : width;
  const vh = viewport ? Math.min(height - vy, viewport.height >>> 0) : height;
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
  const vx = viewport ? Math.max(0, viewport.x | 0) : 0;
  const vy = viewport ? Math.max(0, viewport.y | 0) : 0;
  const vw = viewport ? Math.min(width - vx, viewport.width >>> 0) : width;
  const vh = viewport ? Math.min(height - vy, viewport.height >>> 0) : height;
  if (vw <= 0 || vh <= 0 || count < 3) return;

  const view = vertexBytes
    ? new DataView(vertexBytes.buffer, vertexBytes.byteOffset, vertexBytes.byteLength)
    : null;
  const effectiveStride = stride > 0 ? stride : 8;

  const readNdcVertex = (index) => {
    if (view) {
      const byteOff = offset + index * effectiveStride;
      if (byteOff + 8 <= view.byteLength) {
        return [view.getFloat32(byteOff, true), view.getFloat32(byteOff + 4, true)];
      }
    }
    const mod = index % 3;
    if (mod === 0) return [0.0, 0.5];
    if (mod === 1) return [-0.5, -0.5];
    return [0.5, -0.5];
  };

  const toScreen = ([nx, ny]) => [
    vx + (nx * 0.5 + 0.5) * vw,
    vy + (0.5 - ny * 0.5) * vh,
  ];

  const defaultColors = [
    [255, 64, 64, 255],
    [64, 255, 64, 255],
    [64, 64, 255, 255],
  ];

  for (let i = 0; i + 2 < count; i += 3) {
    const p0 = toScreen(readNdcVertex(first + i));
    const p1 = toScreen(readNdcVertex(first + i + 1));
    const p2 = toScreen(readNdcVertex(first + i + 2));

    const area = edgeFn(p0[0], p0[1], p1[0], p1[1], p2[0], p2[1]);
    if (area === 0) continue;
    const sign = area > 0 ? 1 : -1;

    const minX = Math.max(vx, Math.floor(Math.min(p0[0], p1[0], p2[0])));
    const maxX = Math.min(vx + vw - 1, Math.ceil(Math.max(p0[0], p1[0], p2[0])));
    const minY = Math.max(vy, Math.floor(Math.min(p0[1], p1[1], p2[1])));
    const maxY = Math.min(vy + vh - 1, Math.ceil(Math.max(p0[1], p1[1], p2[1])));

    for (let y = minY; y <= maxY; y++) {
      for (let x = minX; x <= maxX; x++) {
        const px = x + 0.5;
        const py = y + 0.5;
        const w0 = edgeFn(p1[0], p1[1], p2[0], p2[1], px, py) * sign;
        const w1 = edgeFn(p2[0], p2[1], p0[0], p0[1], px, py) * sign;
        const w2 = edgeFn(p0[0], p0[1], p1[0], p1[1], px, py) * sign;
        if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
          const inv = 1 / Math.abs(area);
          const b0 = w0 * inv;
          const b1 = w1 * inv;
          const b2 = w2 * inv;
          const off = (y * width + x) * 4;
          fb[off] = Math.round(
            b0 * defaultColors[0][0] + b1 * defaultColors[1][0] + b2 * defaultColors[2][0],
          );
          fb[off + 1] = Math.round(
            b0 * defaultColors[0][1] + b1 * defaultColors[1][1] + b2 * defaultColors[2][1],
          );
          fb[off + 2] = Math.round(
            b0 * defaultColors[0][2] + b1 * defaultColors[1][2] + b2 * defaultColors[2][2],
          );
          fb[off + 3] = 255;
        }
      }
    }
  }
}
