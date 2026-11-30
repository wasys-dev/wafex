// SPDX-License-Identifier: MIT

export const WL_SHM_FORMAT_ARGB8888 = 0;
export const WL_SHM_FORMAT_XRGB8888 = 1;
export const WL_SHM_FORMAT_RGBA8888 = 0x34324152;
export const WL_SHM_FORMAT_ABGR8888 = 0x34324241;

// Matches DisplayBridgeABI.h FexDispPixelFormat (ARGB8888=1, RGBA8888=2, ABGR8888=3)
const DISP_FORMAT_ARGB8888 = 1;
const DISP_FORMAT_RGBA8888 = 2;
const DISP_FORMAT_ABGR8888 = 3;

function toDisplayPixelFormat(wlFormat) {
  switch (wlFormat) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
      return DISP_FORMAT_ARGB8888;
    case WL_SHM_FORMAT_RGBA8888:
      return DISP_FORMAT_RGBA8888;
    case WL_SHM_FORMAT_ABGR8888:
      return DISP_FORMAT_ABGR8888;
    default:
      return DISP_FORMAT_ARGB8888;
  }
}

function mergeRects(rects, maxW, maxH) {
  if (!rects.length) return { x: 0, y: 0, width: maxW, height: maxH };
  let minX = maxW;
  let minY = maxH;
  let maxX = 0;
  let maxY = 0;
  for (const r of rects) {
    const rx = Math.max(0, r.x | 0);
    const ry = Math.max(0, r.y | 0);
    const rw = Math.max(0, r.width | 0);
    const rh = Math.max(0, r.height | 0);
    if (rw === 0 || rh === 0) continue;
    minX = Math.min(minX, rx);
    minY = Math.min(minY, ry);
    maxX = Math.max(maxX, Math.min(maxW, rx + rw));
    maxY = Math.max(maxY, Math.min(maxH, ry + rh));
  }
  if (maxX <= minX || maxY <= minY) {
    return { x: 0, y: 0, width: maxW, height: maxH };
  }
  return { x: minX, y: minY, width: maxX - minX, height: maxY - minY };
}

/**
 * Private in-host Wayland compositor managing wl_compositor, wl_shm,
 * xdg_wm_base/xdg_toplevel, wl_seat (keyboard/pointer), and GPU/display
 * surface handoff into fex_disp_v1 / fex_gpu_v1.
 */
export function createWaylandCompositor({
  memory,
  display,
  gpu,
  onGpuPresent,
  onTitleChange,
  onXdgConfigure,
  onXdgClose,
  onPopupConfigure,
  onPopupDone,
  onKeyboardEvent,
  onPointerEvent,
  onClipboardChange,
} = {}) {
  let nextPoolId = 1;
  let nextBufferId = 1;
  let nextSurfaceId = 1;
  let nextXdgSurfaceId = 1;
  let nextToplevelId = 1;
  let nextPositionerId = 1;
  let nextPopupId = 1;
  let nextSubsurfaceId = 1;
  let nextDataSourceId = 1;
  let nextDataOfferId = 1;
  let nextSerial = 1;

  const shmPools = new Map();
  const shmBuffers = new Map();
  const surfaces = new Map();
  const xdgSurfaces = new Map();
  const toplevels = new Map();
  const positioners = new Map();
  const popups = new Map();
  const subsurfaces = new Map();
  const dataSources = new Map();
  const dataOffers = new Map();

  const clipboard = {
    sourceId: 0,
    serial: 0,
    mimeTypes: [],
    dataByMime: new Map(),
  };

  const seat = {
    keyboardFocus: 0,
    pointerFocus: 0,
    pointerX: 0,
    pointerY: 0,
    modifiers: 0,
    pressedKeys: new Set(),
  };

  function createShmPool(guestPtr, sizeBytes) {
    const ptr = typeof guestPtr === "bigint" ? guestPtr : BigInt(guestPtr);
    const size = sizeBytes >>> 0;
    if (ptr < 0n || size === 0) throw new RangeError("invalid wl_shm_pool");
    if (memory && Number(ptr) + size > memory.buffer.byteLength) {
      throw new RangeError("wl_shm_pool exceeds WebAssembly.Memory");
    }
    const id = nextPoolId++;
    shmPools.set(id, { id, guestPtr: ptr, sizeBytes: size });
    return id;
  }

  function resizeShmPool(poolId, newSize) {
    const pool = shmPools.get(poolId);
    if (!pool) throw new Error(`unknown wl_shm_pool ${poolId}`);
    const size = newSize >>> 0;
    if (size < pool.sizeBytes) throw new RangeError("wl_shm_pool cannot shrink");
    if (memory && Number(pool.guestPtr) + size > memory.buffer.byteLength) {
      throw new RangeError("wl_shm_pool resize exceeds WebAssembly.Memory");
    }
    pool.sizeBytes = size;
  }

  function destroyShmPool(poolId) {
    shmPools.delete(poolId);
  }

  function createShmBuffer(poolId, offset, width, height, stride, format = WL_SHM_FORMAT_ARGB8888) {
    const pool = shmPools.get(poolId);
    if (!pool) throw new Error(`unknown wl_shm_pool ${poolId}`);
    const off = offset >>> 0;
    const w = width >>> 0;
    const h = height >>> 0;
    const s = stride >>> 0;
    if (w === 0 || h === 0 || s < w * 4 || off + s * h > pool.sizeBytes) {
      throw new RangeError("invalid wl_shm_pool buffer geometry");
    }
    const id = nextBufferId++;
    shmBuffers.set(id, {
      id,
      poolId,
      guestPtr: pool.guestPtr + BigInt(off),
      width: w,
      height: h,
      stride: s,
      format: format >>> 0,
    });
    return id;
  }

  function destroyBuffer(bufferId) {
    shmBuffers.delete(bufferId);
  }

  function createSurface() {
    const id = nextSurfaceId++;
    surfaces.set(id, {
      id,
      pending: {
        bufferId: 0,
        hasAttach: false,
        dx: 0,
        dy: 0,
        damage: [],
        gpuSurface: null,
        callbacks: [],
      },
      committed: {
        bufferId: 0,
        dispHandle: 0,
        width: 0,
        height: 0,
        stride: 0,
        format: 0,
        guestPtr: 0n,
        gpuSurface: null,
      },
    });
    return id;
  }

  function isToplevelSurface(surfaceId) {
    for (const tl of toplevels.values()) {
      if (tl.surfaceId === surfaceId) return true;
    }
    return false;
  }

  function attach(surfaceId, bufferId, dx = 0, dy = 0) {
    const surf = surfaces.get(surfaceId);
    if (!surf) throw new Error(`unknown wl_surface ${surfaceId}`);
    surf.pending.bufferId = bufferId | 0;
    surf.pending.hasAttach = true;
    surf.pending.dx = dx | 0;
    surf.pending.dy = dy | 0;
  }

  function attachGpuSurface(surfaceId, { gpuCtxHandle, dispHandle = 0, width, height, format = WL_SHM_FORMAT_ARGB8888 }) {
    const surf = surfaces.get(surfaceId);
    if (!surf) throw new Error(`unknown wl_surface ${surfaceId}`);
    surf.pending.gpuSurface = {
      gpuCtxHandle: gpuCtxHandle | 0,
      dispHandle: dispHandle | 0,
      width: width >>> 0,
      height: height >>> 0,
      format: format >>> 0,
    };
  }

  function damage(surfaceId, x, y, width, height) {
    const surf = surfaces.get(surfaceId);
    if (!surf) throw new Error(`unknown wl_surface ${surfaceId}`);
    surf.pending.damage.push({ x: x | 0, y: y | 0, width: width | 0, height: height | 0 });
  }

  function frame(surfaceId, callback) {
    const surf = surfaces.get(surfaceId);
    if (!surf) throw new Error(`unknown wl_surface ${surfaceId}`);
    if (typeof callback === "function") surf.pending.callbacks.push(callback);
  }

  function commit(surfaceId) {
    const surf = surfaces.get(surfaceId);
    if (!surf) throw new Error(`unknown wl_surface ${surfaceId}`);
    const p = surf.pending;
    const c = surf.committed;

    if (p.gpuSurface) {
      c.gpuSurface = p.gpuSurface;
      c.width = p.gpuSurface.width;
      c.height = p.gpuSurface.height;
      const rect = mergeRects(p.damage, c.width, c.height);
      onGpuPresent?.({
        surfaceId,
        gpuCtxHandle: c.gpuSurface.gpuCtxHandle,
        dispHandle: c.gpuSurface.dispHandle,
        damage: rect,
        gpu,
      });
    } else if (p.bufferId !== 0) {
      const buf = shmBuffers.get(p.bufferId);
      if (!buf) throw new Error(`unknown wl_buffer ${p.bufferId}`);
      const needsCreate =
        c.dispHandle === 0 ||
        c.width !== buf.width ||
        c.height !== buf.height ||
        c.stride !== buf.stride ||
        c.format !== buf.format ||
        c.guestPtr !== buf.guestPtr;
      if (display) {
        if (needsCreate) {
          if (c.dispHandle > 0) display.surface_destroy(c.dispHandle);
          const handle = display.surface_create(
            buf.width,
            buf.height,
            toDisplayPixelFormat(buf.format),
            buf.guestPtr,
            buf.stride,
          );
          if (handle <= 0) throw new Error(`fex_disp_v1.surface_create failed: ${handle}`);
          c.dispHandle = handle;
        }
        const rect = needsCreate
          ? { x: 0, y: 0, width: buf.width, height: buf.height }
          : mergeRects(p.damage, buf.width, buf.height);
        display.surface_present(c.dispHandle, rect.x, rect.y, rect.width, rect.height, 1);
      }
      c.bufferId = buf.id;
      c.width = buf.width;
      c.height = buf.height;
      c.stride = buf.stride;
      c.format = buf.format;
      c.guestPtr = buf.guestPtr;
    } else if (p.hasAttach && p.bufferId === 0) {
      if (display && c.dispHandle > 0) {
        display.surface_destroy(c.dispHandle);
      }
      c.dispHandle = 0;
      c.bufferId = 0;
      c.width = 0;
      c.height = 0;
      c.stride = 0;
      c.format = 0;
      c.guestPtr = 0n;
    }

    if ((p.gpuSurface || p.bufferId !== 0) && seat.keyboardFocus === 0 && isToplevelSurface(surfaceId)) {
      seat.keyboardFocus = surfaceId;
      onKeyboardEvent?.({
        kind: "enter",
        surfaceId,
        serial: nextSerial++,
        keys: [...seat.pressedKeys],
      });
    }

    const callbacks = p.callbacks.splice(0);
    p.damage.length = 0;
    p.hasAttach = false;
    p.gpuSurface = null;

    const nowMs = Date.now() >>> 0;
    for (const cb of callbacks) cb(nowMs);
    return { surfaceId, dispHandle: c.dispHandle, width: c.width, height: c.height };
  }

  function destroySurface(surfaceId) {
    const surf = surfaces.get(surfaceId);
    if (!surf) return;
    if (display && surf.committed.dispHandle > 0) {
      display.surface_destroy(surf.committed.dispHandle);
    }
    surfaces.delete(surfaceId);
    if (seat.keyboardFocus === surfaceId) seat.keyboardFocus = 0;
    if (seat.pointerFocus === surfaceId) seat.pointerFocus = 0;
  }

  function getXdgSurface(surfaceId) {
    if (!surfaces.has(surfaceId)) throw new Error(`unknown wl_surface ${surfaceId}`);
    const id = nextXdgSurfaceId++;
    xdgSurfaces.set(id, { id, surfaceId, lastAckSerial: 0, pendingSerial: 0 });
    return id;
  }

  function getToplevel(xdgSurfaceId) {
    const xs = xdgSurfaces.get(xdgSurfaceId);
    if (!xs) throw new Error(`unknown xdg_surface ${xdgSurfaceId}`);
    const id = nextToplevelId++;
    toplevels.set(id, { id, xdgSurfaceId, surfaceId: xs.surfaceId, title: "", width: 0, height: 0, states: [] });
    return id;
  }

  function setTitle(toplevelId, title) {
    const tl = toplevels.get(toplevelId);
    if (!tl) throw new Error(`unknown xdg_toplevel ${toplevelId}`);
    tl.title = String(title ?? "");
    onTitleChange?.({ toplevelId, surfaceId: tl.surfaceId, title: tl.title });
  }

  function configureToplevel(toplevelId, width, height, states = []) {
    const tl = toplevels.get(toplevelId);
    if (!tl) throw new Error(`unknown xdg_toplevel ${toplevelId}`);
    const xs = xdgSurfaces.get(tl.xdgSurfaceId);
    const serial = nextSerial++;
    tl.width = width >>> 0;
    tl.height = height >>> 0;
    tl.states = [...states];
    if (xs) xs.pendingSerial = serial;
    const ev = {
      toplevelId,
      xdgSurfaceId: tl.xdgSurfaceId,
      surfaceId: tl.surfaceId,
      serial,
      width: tl.width,
      height: tl.height,
      states: tl.states,
    };
    onXdgConfigure?.(ev);
    return ev;
  }

  function ackConfigure(xdgSurfaceId, serial) {
    const xs = xdgSurfaces.get(xdgSurfaceId);
    if (!xs) throw new Error(`unknown xdg_surface ${xdgSurfaceId}`);
    xs.lastAckSerial = serial >>> 0;
  }

  function closeToplevel(toplevelId) {
    const tl = toplevels.get(toplevelId);
    if (!tl) return;
    onXdgClose?.({ toplevelId, surfaceId: tl.surfaceId });
  }

  function createPositioner() {
    const id = nextPositionerId++;
    positioners.set(id, {
      id,
      width: 0,
      height: 0,
      anchorX: 0,
      anchorY: 0,
      anchorW: 0,
      anchorH: 0,
      anchor: 0,
      gravity: 0,
      offsetX: 0,
      offsetY: 0,
    });
    return id;
  }

  function positionerSetSize(positionerId, width, height) {
    const pos = positioners.get(positionerId);
    if (!pos) return;
    pos.width = width | 0;
    pos.height = height | 0;
  }

  function positionerSetAnchorRect(positionerId, x, y, width, height) {
    const pos = positioners.get(positionerId);
    if (!pos) return;
    pos.anchorX = x | 0;
    pos.anchorY = y | 0;
    pos.anchorW = width | 0;
    pos.anchorH = height | 0;
  }

  function positionerSetAnchor(positionerId, anchor) {
    const pos = positioners.get(positionerId);
    if (pos) pos.anchor = anchor >>> 0;
  }

  function positionerSetGravity(positionerId, gravity) {
    const pos = positioners.get(positionerId);
    if (pos) pos.gravity = gravity >>> 0;
  }

  function positionerSetOffset(positionerId, x, y) {
    const pos = positioners.get(positionerId);
    if (!pos) return;
    pos.offsetX = x | 0;
    pos.offsetY = y | 0;
  }

  function destroyPositioner(positionerId) {
    positioners.delete(positionerId);
  }

  function getPopup(xdgSurfaceId, parentXdgSurfaceId, positionerId) {
    const xs = xdgSurfaces.get(xdgSurfaceId);
    if (!xs) throw new Error(`unknown xdg_surface ${xdgSurfaceId}`);
    const pos = positioners.get(positionerId);
    const id = nextPopupId++;
    popups.set(id, {
      id,
      xdgSurfaceId,
      surfaceId: xs.surfaceId,
      parentXdgSurfaceId: parentXdgSurfaceId || 0,
      positionerId: positionerId || 0,
      x: (pos?.anchorX ?? 0) + (pos?.offsetX ?? 0),
      y: (pos?.anchorY ?? 0) + (pos?.offsetY ?? 0),
      width: pos?.width ?? 1,
      height: pos?.height ?? 1,
    });
    return id;
  }

  function configurePopup(popupId, x, y, width, height) {
    const popup = popups.get(popupId);
    if (!popup) throw new Error(`unknown xdg_popup ${popupId}`);
    const xs = xdgSurfaces.get(popup.xdgSurfaceId);
    const serial = nextSerial++;
    popup.x = x | 0;
    popup.y = y | 0;
    popup.width = width >>> 0;
    popup.height = height >>> 0;
    if (xs) xs.pendingSerial = serial;
    const ev = {
      popupId,
      xdgSurfaceId: popup.xdgSurfaceId,
      surfaceId: popup.surfaceId,
      serial,
      x: popup.x,
      y: popup.y,
      width: popup.width,
      height: popup.height,
    };
    onPopupConfigure?.(ev);
    return ev;
  }

  function dismissPopup(popupId) {
    const popup = popups.get(popupId);
    if (!popup) return;
    onPopupDone?.({
      popupId,
      xdgSurfaceId: popup.xdgSurfaceId,
      surfaceId: popup.surfaceId,
    });
    popups.delete(popupId);
  }

  function destroyPopup(popupId) {
    popups.delete(popupId);
  }

  function setKeyboardFocus(surfaceId) {
    seat.keyboardFocus = surfaceId | 0;
  }

  function setPointerFocus(surfaceId) {
    seat.pointerFocus = surfaceId | 0;
  }

  function dispatchInputEvent(ev) {
    if (!ev || typeof ev !== "object") return;
    const type = ev.type >>> 0;
    const serial = nextSerial++;
    const time = (ev.timestampMs ?? ev.timestamp_ms ?? 0) >>> 0;
    const keyOrBtn = (ev.keyOrButton ?? ev.key_or_button ?? ev.code ?? 0) | 0;
    const mods = (ev.modifiers ?? 0) >>> 0;
    seat.modifiers = mods;

    // Support FexDispEventType (KEY_DOWN=2, KEY_UP=3, MOUSE_MOTION=4, BTN_DOWN=5, BTN_UP=6, WHEEL=7, RESIZE=8, QUIT=1)
    switch (type) {
      case 1: // QUIT
        for (const tl of toplevels.values()) closeToplevel(tl.id);
        break;
      case 2: // KEY_DOWN
        seat.pressedKeys.add(keyOrBtn);
        onKeyboardEvent?.({
          kind: "key",
          surfaceId: seat.keyboardFocus,
          serial,
          time,
          key: keyOrBtn,
          state: 1,
          modifiers: mods,
        });
        break;
      case 3: // KEY_UP
        seat.pressedKeys.delete(keyOrBtn);
        onKeyboardEvent?.({
          kind: "key",
          surfaceId: seat.keyboardFocus,
          serial,
          time,
          key: keyOrBtn,
          state: 0,
          modifiers: mods,
        });
        break;
      case 4: // MOUSE_MOTION
        seat.pointerX = ev.x | 0;
        seat.pointerY = ev.y | 0;
        onPointerEvent?.({
          kind: "motion",
          surfaceId: seat.pointerFocus,
          time,
          x: seat.pointerX,
          y: seat.pointerY,
        });
        break;
      case 5: // MOUSE_BUTTON_DOWN
      case 6: // MOUSE_BUTTON_UP
        seat.pointerX = ev.x | 0;
        seat.pointerY = ev.y | 0;
        onPointerEvent?.({
          kind: "button",
          surfaceId: seat.pointerFocus,
          serial,
          time,
          button: keyOrBtn,
          state: type === 5 ? 1 : 0,
          x: seat.pointerX,
          y: seat.pointerY,
        });
        break;
      case 7: // MOUSE_WHEEL
        onPointerEvent?.({
          kind: "axis",
          surfaceId: seat.pointerFocus,
          time,
          dx: ev.dx | 0,
          dy: ev.dy | 0,
        });
        break;
      case 8: // WINDOW_RESIZE
        for (const tl of toplevels.values()) {
          if (seat.keyboardFocus === 0 || tl.surfaceId === seat.keyboardFocus) {
            configureToplevel(tl.id, ev.x >>> 0, ev.y >>> 0, ["resizing"]);
          }
        }
        break;
      default:
        break;
    }
  }

  function getSubsurface(surfaceId, parentId) {
    const child = surfaces.get(surfaceId);
    const parent = surfaces.get(parentId);
    if (!child || !parent) throw new Error(`invalid subsurface pair (${surfaceId}, ${parentId})`);
    const id = nextSubsurfaceId++;
    if (!Array.isArray(parent.subsurfaces)) parent.subsurfaces = [];
    parent.subsurfaces.push(id);
    const sub = {
      id,
      surfaceId,
      parentId,
      x: 0,
      y: 0,
      sync: true,
    };
    subsurfaces.set(id, sub);
    return id;
  }

  function subsurfaceSetPosition(subsurfaceId, x, y) {
    const sub = subsurfaces.get(subsurfaceId);
    if (!sub) throw new Error(`unknown wl_subsurface ${subsurfaceId}`);
    sub.x = x | 0;
    sub.y = y | 0;
  }

  function reorderSubsurface(subsurfaceId, siblingSurfaceId, above) {
    const sub = subsurfaces.get(subsurfaceId);
    if (!sub) throw new Error(`unknown wl_subsurface ${subsurfaceId}`);
    const parent = surfaces.get(sub.parentId);
    if (!parent || !Array.isArray(parent.subsurfaces)) return;
    const list = parent.subsurfaces.filter((id) => id !== subsurfaceId);
    if (siblingSurfaceId === sub.parentId) {
      if (above) list.push(subsurfaceId);
      else list.unshift(subsurfaceId);
    } else {
      let targetIdx = list.findIndex((id) => subsurfaces.get(id)?.surfaceId === siblingSurfaceId);
      if (targetIdx === -1) {
        if (above) list.push(subsurfaceId);
        else list.unshift(subsurfaceId);
      } else {
        list.splice(above ? targetIdx + 1 : targetIdx, 0, subsurfaceId);
      }
    }
    parent.subsurfaces = list;
  }

  function subsurfacePlaceAbove(subsurfaceId, siblingSurfaceId) {
    reorderSubsurface(subsurfaceId, siblingSurfaceId, true);
  }

  function subsurfacePlaceBelow(subsurfaceId, siblingSurfaceId) {
    reorderSubsurface(subsurfaceId, siblingSurfaceId, false);
  }

  function subsurfaceSetSync(subsurfaceId) {
    const sub = subsurfaces.get(subsurfaceId);
    if (!sub) throw new Error(`unknown wl_subsurface ${subsurfaceId}`);
    sub.sync = true;
  }

  function subsurfaceSetDesync(subsurfaceId) {
    const sub = subsurfaces.get(subsurfaceId);
    if (!sub) throw new Error(`unknown wl_subsurface ${subsurfaceId}`);
    sub.sync = false;
  }

  function destroySubsurface(subsurfaceId) {
    const sub = subsurfaces.get(subsurfaceId);
    if (!sub) return;
    const parent = surfaces.get(sub.parentId);
    if (parent && Array.isArray(parent.subsurfaces)) {
      parent.subsurfaces = parent.subsurfaces.filter((id) => id !== subsurfaceId);
    }
    subsurfaces.delete(subsurfaceId);
  }

  function createDataSource() {
    const id = nextDataSourceId++;
    dataSources.set(id, { id, mimeTypes: [], dataByMime: new Map() });
    return id;
  }

  function dataSourceOffer(sourceId, mimeType) {
    const src = dataSources.get(sourceId);
    if (!src) throw new Error(`unknown wl_data_source ${sourceId}`);
    const mime = String(mimeType ?? "");
    if (mime && !src.mimeTypes.includes(mime)) src.mimeTypes.push(mime);
  }

  function dataSourceSetContent(sourceId, mimeType, data) {
    const src = dataSources.get(sourceId);
    if (!src) throw new Error(`unknown wl_data_source ${sourceId}`);
    const mime = String(mimeType ?? "text/plain;charset=utf-8");
    if (!src.mimeTypes.includes(mime)) src.mimeTypes.push(mime);
    const bytes =
      data instanceof Uint8Array
        ? new Uint8Array(data)
        : new TextEncoder().encode(String(data ?? ""));
    src.dataByMime.set(mime, bytes);
  }

  function destroyDataSource(sourceId) {
    dataSources.delete(sourceId);
  }

  function setSelection(sourceId, serial = nextSerial++) {
    const src = dataSources.get(sourceId);
    clipboard.sourceId = sourceId;
    clipboard.serial = serial >>> 0;
    clipboard.mimeTypes = src ? [...src.mimeTypes] : [];
    clipboard.dataByMime = new Map();
    if (src) {
      for (const [k, v] of src.dataByMime.entries()) {
        clipboard.dataByMime.set(k, new Uint8Array(v));
      }
    }
    const offerId = nextDataOfferId++;
    dataOffers.set(offerId, {
      id: offerId,
      mimeTypes: [...clipboard.mimeTypes],
      dataByMime: new Map(clipboard.dataByMime),
    });
    const textBytes =
      clipboard.dataByMime.get("text/plain;charset=utf-8") ??
      clipboard.dataByMime.get("text/plain") ??
      null;
    onClipboardChange?.({
      sourceId: clipboard.sourceId,
      serial: clipboard.serial,
      offerId,
      mimeTypes: [...clipboard.mimeTypes],
      text: textBytes ? new TextDecoder().decode(textBytes) : null,
    });
    return offerId;
  }

  function readClipboard(mimeType = "text/plain;charset=utf-8") {
    const bytes =
      clipboard.dataByMime.get(mimeType) ??
      clipboard.dataByMime.get("text/plain") ??
      null;
    return bytes ? new TextDecoder().decode(bytes) : null;
  }

  function destroyDataOffer(offerId) {
    dataOffers.delete(offerId);
  }

  return {
    seat,
    surfaces,
    xdgSurfaces,
    toplevels,
    positioners,
    popups,
    subsurfaces,
    clipboard,
    createShmPool,
    resizeShmPool,
    destroyShmPool,
    createShmBuffer,
    destroyBuffer,
    createSurface,
    attach,
    attachGpuSurface,
    damage,
    frame,
    commit,
    destroySurface,
    getXdgSurface,
    getToplevel,
    setTitle,
    configureToplevel,
    ackConfigure,
    closeToplevel,
    createPositioner,
    positionerSetSize,
    positionerSetAnchorRect,
    positionerSetAnchor,
    positionerSetGravity,
    positionerSetOffset,
    destroyPositioner,
    getPopup,
    configurePopup,
    dismissPopup,
    destroyPopup,
    getSubsurface,
    subsurfaceSetPosition,
    subsurfacePlaceAbove,
    subsurfacePlaceBelow,
    subsurfaceSetSync,
    subsurfaceSetDesync,
    destroySubsurface,
    createDataSource,
    dataSourceOffer,
    dataSourceSetContent,
    destroyDataSource,
    setSelection,
    readClipboard,
    destroyDataOffer,
    setKeyboardFocus,
    setPointerFocus,
    dispatchInputEvent,
  };
}
