# Private Rootless Xwayland & Thin `libX11` Bridge Plan (`fex-wasm-jit`)

> **Strictly Private Policy**: Lives exclusively in `fex-wasm-jit` (`docs/` and `ThunkLibs/libX11/`). Never push to public repos.

## 1. Two-Tier X11 Strategy Over `fex_wl_v1`

### Tier A: Rootless `Xwayland` Over `fex_wl_v1` (Full Compatibility)
For unmodified Ubuntu X11 / GTK2 / GTK3 / Qt / Motif / Wine binaries:
1. **Wayland Host Socket & Launch Wiring**:
   - Export `WAYLAND_DISPLAY=wayland-0` and `XDG_RUNTIME_DIR=/run/user/0` inside the guest initramfs.
   - Launch `Xwayland :0 -rootless -noreset -listenfd <fd>` (or bind `/tmp/.X11-unix/X0` + `DISPLAY=:0`) backed by `ThunkLibs/libwayland-client` (`WaylandBridgeRuntime` -> `fex_wl_v1` -> `WaylandCompositor.js`).
   - Each X11 top-level window becomes an `xdg_toplevel` (`fex_wl_create_surface` + `fex_xdg_surface_get_toplevel`), so Chrome `<canvas>` / `OffscreenCanvas` presents rootless windows without a nested desktop window.
2. **GLX / DRI3 GPU Handoff (`fex_gpu_v1`)**:
   - X11 `XShmPutImage` / `MIT-SHM` writes directly into guest `wl_shm` pools (`fex_wl_create_shm_pool` -> zero-copy `WebAssembly.Memory`).
   - GLX / DRI3 clients (`glxgears`, Mesa Zink) route `libGL` / `libEGL` (`ThunkLibs/libGL`, `ThunkLibs/libEGL`) directly to `fex_gpu_v1` (`GpuImports.js` WebGPU/WebGL2), avoiding software `llvmpipe` readback over X11 sockets.

### Tier B: Thin `libX11` Direct Bridge (Zero-Socket Fast Path)
For lightweight Xlib / `XPutImage` / `XNextEvent` applications without starting `Xwayland`:
- `ThunkLibs/libX11/X11BridgeRuntime.{h,cpp}` implements `fex_XOpenDisplay`, `fex_XCloseDisplay`, `fex_XCreateSimpleWindow`, `fex_XMapWindow`, `fex_XCreateGC`, `fex_XPutImage`, `fex_XFlush`, `fex_XNextEvent`, and `fex_XPending`.
- Each `Window` owns a `wl_surface` + `xdg_toplevel` + `wl_shm_pool` (`ARGB8888`) via `WaylandBridgeRuntime`.
- `XPutImage` copies into the shared `wl_shm` pixel buffer and records damage; `XFlush` commits to `fex_wl_v1`; `XNextEvent` / `XPending` drains `WaylandBridgeRuntime` keyboard, pointer, and configure/close callbacks into `XEvent`.
