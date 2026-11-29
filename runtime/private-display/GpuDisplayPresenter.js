// SPDX-License-Identifier: MIT

const FULLSCREEN_VS = `#version 300 es
precision highp float;
out vec2 vUv;
void main() {
  vec2 pos = vec2((gl_VertexID == 1 || gl_VertexID == 3) ? 1.0 : -1.0,
                  (gl_VertexID >= 2) ? -1.0 : 1.0);
  vUv = vec2((gl_VertexID == 1 || gl_VertexID == 3) ? 1.0 : 0.0,
             (gl_VertexID >= 2) ? 1.0 : 0.0);
  gl_Position = vec4(pos, 0.0, 1.0);
}
`;

const FULLSCREEN_FS = `#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uTex;
out vec4 fragColor;
void main() {
  fragColor = texture(uTex, vUv);
}
`;

function compileShader(gl, type, source) {
  const shader = gl.createShader(type);
  if (!shader) return null;
  gl.shaderSource(shader, source);
  gl.compileShader(shader);
  if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
    const info = gl.getShaderInfoLog(shader);
    gl.deleteShader(shader);
    throw new Error(`WebGL2 shader compile failed: ${info || "unknown"}`);
  }
  return shader;
}

function createFullscreenProgram(gl) {
  const vs = compileShader(gl, gl.VERTEX_SHADER, FULLSCREEN_VS);
  const fs = compileShader(gl, gl.FRAGMENT_SHADER, FULLSCREEN_FS);
  const prog = gl.createProgram();
  gl.attachShader(prog, vs);
  gl.attachShader(prog, fs);
  gl.linkProgram(prog);
  gl.deleteShader(vs);
  gl.deleteShader(fs);
  if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
    const info = gl.getProgramInfoLog(prog);
    gl.deleteProgram(prog);
    throw new Error(`WebGL2 program link failed: ${info || "unknown"}`);
  }
  return prog;
}

function makeImageData(ctx, pixels, width, height) {
  const clamped =
    pixels instanceof Uint8ClampedArray
      ? pixels
      : new Uint8ClampedArray(pixels.buffer, pixels.byteOffset, pixels.byteLength);
  if (typeof ImageData !== "undefined") {
    return new ImageData(new Uint8ClampedArray(clamped), width, height);
  }
  const img = ctx.createImageData(width, height);
  img.data.set(clamped);
  return img;
}

export function createGpuDisplayPresenter(options = {}) {
  const { canvas, preferWebGL2 = true, onError } = options;
  if (!canvas || typeof canvas.getContext !== "function") {
    throw new TypeError("createGpuDisplayPresenter requires a canvas with getContext()");
  }

  let gl = null;
  let program = null;
  let uTexLoc = null;
  let ctx2d = null;
  let backend = "none";

  if (preferWebGL2) {
    try {
      const candidate = canvas.getContext("webgl2", {
        alpha: false,
        antialias: false,
        preserveDrawingBuffer: true,
      });
      if (candidate) {
        program = createFullscreenProgram(candidate);
        uTexLoc = candidate.getUniformLocation(program, "uTex");
        gl = candidate;
        backend = "webgl2";
      }
    } catch (err) {
      if (typeof onError === "function") {
        onError(err);
      }
      gl = null;
      program = null;
      uTexLoc = null;
    }
  }

  if (!gl) {
    ctx2d =
      canvas.getContext("2d", { willReadFrequently: true }) || canvas.getContext("2d");
    if (ctx2d) {
      backend = "canvas2d";
    }
  }

  const surfaces = new Map();
  let presentCount = 0;
  let lastRect = null;

  function ensureCanvasSize(width, height) {
    if (width > 0 && height > 0 && (canvas.width !== width || canvas.height !== height)) {
      canvas.width = width;
      canvas.height = height;
    }
  }

  function disp_surface_create(handle, width, height) {
    if (!Number.isInteger(handle) || handle <= 0 || width <= 0 || height <= 0) {
      return false;
    }
    if (surfaces.has(handle)) {
      disp_surface_destroy(handle);
    }
    ensureCanvasSize(width, height);
    if (backend === "webgl2" && gl) {
      const texture = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, texture);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texImage2D(
        gl.TEXTURE_2D,
        0,
        gl.RGBA,
        width,
        height,
        0,
        gl.RGBA,
        gl.UNSIGNED_BYTE,
        null,
      );
      surfaces.set(handle, { handle, width, height, texture });
      return true;
    }
    if (backend === "canvas2d" && ctx2d) {
      surfaces.set(handle, { handle, width, height, texture: null });
      return true;
    }
    return false;
  }

  function disp_surface_present(handle, x, y, width, height, pixels) {
    const surf = surfaces.get(handle);
    if (!surf || !pixels || width <= 0 || height <= 0) {
      return false;
    }
    ensureCanvasSize(surf.width, surf.height);
    if (backend === "webgl2" && gl && surf.texture) {
      gl.bindTexture(gl.TEXTURE_2D, surf.texture);
      if (typeof gl.pixelStorei === "function") {
        gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      }
      gl.texSubImage2D(
        gl.TEXTURE_2D,
        0,
        x,
        y,
        width,
        height,
        gl.RGBA,
        gl.UNSIGNED_BYTE,
        pixels,
      );
      gl.viewport(0, 0, canvas.width, canvas.height);
      gl.useProgram(program);
      if (typeof gl.activeTexture === "function") {
        gl.activeTexture(gl.TEXTURE0);
      }
      gl.bindTexture(gl.TEXTURE_2D, surf.texture);
      if (uTexLoc !== null && typeof gl.uniform1i === "function") {
        gl.uniform1i(uTexLoc, 0);
      }
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
      presentCount += 1;
      lastRect = { x, y, width, height };
      return true;
    }
    if (backend === "canvas2d" && ctx2d) {
      const img = makeImageData(ctx2d, pixels, width, height);
      ctx2d.putImageData(img, x, y);
      presentCount += 1;
      lastRect = { x, y, width, height };
      return true;
    }
    return false;
  }

  function disp_surface_destroy(handle) {
    const surf = surfaces.get(handle);
    if (!surf) {
      return false;
    }
    if (backend === "webgl2" && gl && surf.texture) {
      gl.deleteTexture(surf.texture);
    }
    surfaces.delete(handle);
    return true;
  }

  function destroy() {
    for (const handle of Array.from(surfaces.keys())) {
      disp_surface_destroy(handle);
    }
    if (backend === "webgl2" && gl && program) {
      gl.deleteProgram(program);
      program = null;
    }
  }

  return {
    backend,
    disp_surface_create,
    disp_surface_present,
    disp_surface_destroy,
    onSurfaceCreate(ev) {
      return disp_surface_create(ev.handle, ev.width, ev.height);
    },
    onPresent(ev) {
      return disp_surface_present(ev.handle, ev.x, ev.y, ev.width, ev.height, ev.pixels);
    },
    onSurfaceDestroy(ev) {
      return disp_surface_destroy(ev.handle);
    },
    getStats() {
      return {
        backend,
        surfaceCount: surfaces.size,
        presentCount,
        lastRect,
      };
    },
    destroy,
  };
}
