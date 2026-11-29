// SPDX-License-Identifier: MIT
import { createGpuDisplayPresenter } from "./GpuDisplayPresenter.js";

function createElementSafe(tag) {
  if (typeof document !== "undefined" && typeof document.createElement === "function") {
    return document.createElement(tag);
  }
  const children = [];
  return {
    tagName: tag.toUpperCase(),
    width: 0,
    height: 0,
    textContent: "",
    className: "",
    style: {},
    dataset: {},
    children,
    listeners: {},
    appendChild(child) {
      children.push(child);
      return child;
    },
    remove() {
      // no-op for headless mock
    },
    addEventListener(type, fn) {
      this.listeners[type] = fn;
    },
    getContext() {
      return null;
    },
  };
}

export function createMultiWindowCompositor(options = {}) {
  const { container, createPresenter, onFocus, onClose } = options;
  const presenterFactory =
    typeof createPresenter === "function"
      ? createPresenter
      : ({ canvas }) => createGpuDisplayPresenter({ canvas });

  const windows = new Map();
  let activeHandle = null;
  let nextZIndex = 1;

  function focusWindow(handle) {
    const win = windows.get(handle);
    if (!win) {
      return false;
    }
    win.zIndex = nextZIndex;
    nextZIndex += 1;
    if (win.wrapper && win.wrapper.style) {
      win.wrapper.style.zIndex = String(win.zIndex);
    }
    activeHandle = handle;
    if (typeof onFocus === "function") {
      onFocus({ handle });
    }
    return true;
  }

  function onSurfaceCreate(ev) {
    const { handle, width, height, title } = ev || {};
    if (!Number.isInteger(handle) || handle <= 0 || width <= 0 || height <= 0) {
      return false;
    }
    if (windows.has(handle)) {
      onSurfaceDestroy({ handle });
    }

    const wrapper = createElementSafe("div");
    wrapper.className = "fex-window";
    wrapper.dataset.handle = String(handle);
    if (wrapper.style) {
      wrapper.style.position = "relative";
      wrapper.style.display = "inline-block";
    }

    const titleBar = createElementSafe("div");
    titleBar.className = "fex-window-titlebar";
    const titleEl = createElementSafe("span");
    titleEl.className = "fex-window-title";
    titleEl.textContent = title ? String(title) : `Window #${handle}`;
    const closeBtn = createElementSafe("button");
    closeBtn.className = "fex-window-close";
    closeBtn.textContent = "×";
    closeBtn.addEventListener("click", (e) => {
      if (e && typeof e.stopPropagation === "function") {
        e.stopPropagation();
      }
      if (typeof onClose === "function") {
        onClose({ handle });
      }
      onSurfaceDestroy({ handle });
    });
    titleBar.appendChild(titleEl);
    titleBar.appendChild(closeBtn);

    const canvas = createElementSafe("canvas");
    canvas.width = width;
    canvas.height = height;

    wrapper.appendChild(titleBar);
    wrapper.appendChild(canvas);
    wrapper.addEventListener("mousedown", () => {
      focusWindow(handle);
    });

    if (container && typeof container.appendChild === "function") {
      container.appendChild(wrapper);
    }

    const presenter = presenterFactory({ canvas, handle });
    if (presenter && typeof presenter.disp_surface_create === "function") {
      presenter.disp_surface_create(handle, width, height);
    }

    const entry = {
      handle,
      wrapper,
      titleBar,
      titleEl,
      canvas,
      presenter,
      width,
      height,
      presents: 0,
      zIndex: nextZIndex,
      title: titleEl.textContent,
      pixels: new Uint8Array(width * height * 4),
    };
    windows.set(handle, entry);
    focusWindow(handle);
    return true;
  }

  function onSurfacePresent(ev) {
    const { handle, x = 0, y = 0, width, height, pixels } = ev || {};
    const win = windows.get(handle);
    if (!win || !pixels || width <= 0 || height <= 0) {
      return false;
    }
    win.presents += 1;
    for (let row = 0; row < height; row += 1) {
      const dstY = y + row;
      if (dstY < 0 || dstY >= win.height) continue;
      const copyW = Math.min(width, Math.max(0, win.width - x));
      if (copyW <= 0 || x < 0) continue;
      const srcOff = row * width * 4;
      const dstOff = (dstY * win.width + x) * 4;
      win.pixels.set(pixels.subarray(srcOff, srcOff + copyW * 4), dstOff);
    }
    if (win.presenter && typeof win.presenter.disp_surface_present === "function") {
      win.presenter.disp_surface_present(handle, x, y, width, height, pixels);
    }
    return true;
  }

  function onSurfaceTitle(handle, title) {
    const win = windows.get(handle);
    if (!win) {
      return false;
    }
    win.title = String(title ?? "");
    if (win.titleEl) {
      win.titleEl.textContent = win.title;
    }
    return true;
  }

  function onSurfaceDestroy(ev) {
    const { handle } = ev || {};
    const win = windows.get(handle);
    if (!win) {
      return false;
    }
    if (win.presenter) {
      if (typeof win.presenter.disp_surface_destroy === "function") {
        win.presenter.disp_surface_destroy(handle);
      }
      if (typeof win.presenter.destroy === "function") {
        win.presenter.destroy();
      }
    }
    if (win.wrapper && typeof win.wrapper.remove === "function") {
      win.wrapper.remove();
    }
    windows.delete(handle);

    if (activeHandle === handle) {
      let best = null;
      for (const candidate of windows.values()) {
        if (!best || candidate.zIndex > best.zIndex) {
          best = candidate;
        }
      }
      activeHandle = best ? best.handle : null;
    }
    return true;
  }

  function getActiveHandle() {
    return activeHandle;
  }

  function getWindowCount() {
    return windows.size;
  }

  function getWindowIds() {
    return Array.from(windows.keys());
  }

  function readPixels(handle = activeHandle) {
    const win = handle != null ? windows.get(handle) : null;
    if (!win) {
      return null;
    }
    return new Uint8Array(win.pixels);
  }

  function destroy() {
    for (const handle of Array.from(windows.keys())) {
      onSurfaceDestroy({ handle });
    }
  }

  return {
    onSurfaceCreate,
    onSurfacePresent,
    onSurfaceTitle,
    onSurfaceDestroy,
    focusWindow,
    getActiveHandle,
    getWindowCount,
    getWindowIds,
    readPixels,
    getWindow(handle) {
      return windows.get(handle);
    },
    destroy,
  };
}
