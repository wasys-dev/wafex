# Private High-Performance GUI & GPU Roadmap (`fex-wasm-jit`)

> **Strictly Private Policy**: All GUI (`libSDL2`, `Wayland`, `X11`) and GPU (`OpenGL`/`EGL`, `Vulkan`, WebGPU/SwiftShader) design docs, host import contracts, Thunk libraries, and browser runtime overlays live strictly inside private `fex-wasm-jit` (and `.swarm-tmp/` for scratch builds). **Nothing from this track is pushed to public open-source repos** (`HighCWu/distro`, `HighCWu/linux`, `HighCWu/linux-wasm-builder`, or upstream FEX).

## 1. Design Principles for High Performance on Wasm64 + Browser

1. **Zero per-draw / per-pixel JS<->Wasm synchronous bounce**:
   - Traditional RPC per GL/X11/SDL call kills frame rates across the Wasm worker boundary and main-thread PostMessage hop.
   - Instead, allocate lock-free shared-memory **ring buffers & staging arenas inside linear `WebAssembly.Memory`**:
     - `fex_disp_v1`: pixel scanout surface(s) + dirty-rect metadata + input event ring (`SharedArrayBuffer` / `Atomics.waitAsync` / vsync fence).
     - `fex_gpu_v1`: batched binary GPU command stream flushed on `SwapBuffers` / `vkQueueSubmit` / explicit readback fences, with zero-copy `TypedArray` subviews for vertex/index/uniform/texture uploads.
2. **Map directly to Browser Hardware GPU (`WebGPU` / `WebGL2`) rather than CPU Software Rasterization**:
   - **Direct Vulkan -> WebGPU** (`libvulkan` thin Thunk + `naga`/`tint` SPIR-V -> WGSL cache + 1:1 `VkCommandBuffer` -> `GPUCommandEncoder`) executes on the user's real GPU (Vulkan/Metal/D3D12 via Chrome Dawn) at near-native throughput.
   - Modifying SwiftShader's backend to WebGPU is **not** our primary high-performance path because SwiftShader is architected around CPU tile/lane software rasterization; SwiftShader (or `llvmpipe`) is reserved strictly as an **optional headless/compatibility fallback** (e.g. Node without WebGPU or unsupported Vulkan extensions).
3. **Reuse Existing FEX Thunk + Private Overlay Substrate**:
   - Keep `FEX-wasm` changes minimal (`#if ARCHITECTURE_wasm64` gating / standard FEX `ThunkLibs` interface headers).
   - Inject `fex_disp_v1` and `fex_gpu_v1` host imports only inside `fex-wasm-jit/scripts/build-private-code-arena-runtime.py` (the exact pattern already proven by `fex_jit_v1`).

---

## 2. Layered Architecture

```
Unmodified x86-64 App (SDL2 / Wayland / X11 / OpenGL / Vulkan)
   │
   ├─► GUI Thunks (`fex-wasm-jit/ThunkLibs/`)
   │     ├── G1: libSDL2 (direct window/surface/renderer/event/audio -> fex_disp_v1 + fex_gpu_v1)
   │     ├── G2: libwayland-client (wl_compositor/wl_shm/xdg_wm_base/wl_seat + GPU buffer handle)
   │     └── G3: X11 (private rootless Xwayland over G2, or thin libX11/GLX bridge)
   │
   ├─► GPU Thunks (`fex-wasm-jit/ThunkLibs/`)
   │     ├── GPU-1: libEGL + libGLESv2 / libGL (batched GL command stream -> WebGL2 / WebGPU via Zink)
   │     └── GPU-2: libvulkan ICD/Thunk (batched VkCommandBuffer + cached SPIR-V->WGSL -> WebGPU)
   │
   └─► Private Runtime Overlay (`fex-wasm-jit/runtime/` + `build-private-code-arena-runtime.py`)
         ├── `fex_disp_v1`: shared pixel surface, vsync present ring, DOM keyboard/mouse/wheel -> ring + virtio-input, WebAudio ring
         └── `fex_gpu_v1`: shared GPU command ring, persistent staging heap, WebGPU GPUDevice / WebGL2 executor in Worker/OffscreenCanvas
```

---

## 3. Component & Performance Decisions

### 3.1 Display & Windowing (`libSDL2`, `Wayland`, `X11`)
- **Layer 0 — Private Display & Input (`fex_disp_v1`)**:
  - Uses existing `fbdev_wasm` / `virtio-input` in the kernel for baseline VT/input compatibility, plus private `fex_disp_v1` host imports (`surface_create`, `surface_destroy`, `surface_present`, `poll_events`) operating directly on `WebAssembly.Memory` guest/host shared pages and transferred `OffscreenCanvas` (avoiding per-pixel `wasm_kernel_run_on_main` hops).
  - Supports dirty-rect texture/canvas uploads (`putImageData` / WebGL2 `texSubImage2D` / WebGPU `queue.writeTexture`) and raw DOM keyboard/mouse/wheel/pointer-lock forwarding at 60+ fps.
- **G1 — `libSDL2` Thin Thunk (Priority 1)**:
  - Lowest overhead and fastest time-to-interactive for real 2D & 3D x86-64 apps/games.
  - Exposes software `SDL_Surface`, hardware `SDL_Renderer`, `SDL_GL_*` (wiring to GPU-1), and `SDL_Vulkan_*` (wiring to GPU-2), bypassing X11/Wayland IPC entirely.
- **G2 — `Wayland` Thin Thunk + In-Host Compositor (Priority 2)**:
  - Uses `libwayland-client` Thunk + private in-host Wayland compositor speaking `wl_compositor`, `wl_subcompositor`, `wl_shm`, `xdg_wm_base`, `wl_seat`, and a private `zwp_linux_dmabuf`/GPU-handle extension so GTK/Qt/SDL2-Wayland clients get zero-copy `wl_shm` or GPU surface presentation.
- **G3 — `X11` Display (Priority 3)**:
  - Primary compatibility target: run a private rootless Xwayland instance on top of G2's Wayland compositor so arbitrary unmodified Ubuntu X11 binaries (`xterm`, Xlib/Xt/Motif/GTK2/3, Wine/legacy games) work without reimplementing every X11 extension by hand.
  - Optional targeted `libX11` / `libGLX` Thunk fast-path later if profiling shows X11 socket marshaling overhead in high-FPS GLX apps.

### 3.2 GPU (`OpenGL`/`EGL` & `Vulkan` Thin Thunk Shells)
- **GPU-1 — Thin OpenGL / EGL (`libEGL` + `libGLESv2` / `libGL`)**:
  - **Phase 1a (Fast Bringup)**: Batch GL state + draw calls + vertex/texture uploads into `fex_gpu_v1` command buffers routed to browser **WebGL2** on `OffscreenCanvas` (near-1:1 GLES 3.0 semantics with native GPU execution in Chrome, avoiding heavy shader emulation for GLES apps), plus a lightweight Desktop GL 3.3+ -> GLSL ES 3.00 / WGSL converter for common `libGL` apps.
  - **Phase 1b (Desktop GL Completeness)**: Route full Desktop OpenGL 4.x / compute shaders / SSBOs through either **Mesa Zink -> GPU-2 (`libvulkan`)** or unified WebGPU translation so desktop GL reuses the high-performance WebGPU core.
- **GPU-2 — Thin Vulkan (`libvulkan` -> Direct WebGPU Executor)**:
  - **Thin Thunk Shell**: Exports Vulkan 1.1/1.2 ICD / loader entrypoints from `fex-wasm-jit/ThunkLibs/libvulkan/`.
  - **Resource & Descriptor Mapping**:
    - `VkDeviceMemory` host-visible allocations map directly onto pinned staging spans in `WebAssembly.Memory` flushed in dirty ranges at `vkFlushMappedMemoryRanges` / `vkQueueSubmit`.
    - `VkBuffer` -> `GPUBuffer`, `VkImage`/`VkImageView` -> `GPUTexture`/`GPUTextureView`, `VkDescriptorSet` -> `GPUBindGroup`, `VkRenderPass` + `VkPipeline` -> cached `GPURenderPipeline` / `GPUComputePipeline`.
    - `VkShaderModule`: compile SPIR-V -> WGSL once with `naga` (or `tint`) keyed by SHA-256 hash; persist compiled WGSL across frames/pipelines.
  - **SwiftShader Note**: If legacy Vulkan features absent from WebGPU (e.g., geometry/tessellation shaders or unsupported MSAA resolve semantics) are needed before software emulation shims arrive, an optional software SwiftShader/llvmpipe fallback can run in Node/CPU worker threads while **WebGPU remains the sole primary hardware-accelerated path**.

---

## 4. Phased Schedule & Verification Gates

| Phase | Target Window | Deliverables (`fex-wasm-jit` private only) | Acceptance Gate (Node + Chrome 153) |
| :--- | :--- | :--- | :--- |
| **Phase 0** | Immediate (Week 1) | `fex_disp_v1` private overlay (`runtime/private-display/`), `build-private-code-arena-runtime.py --enable-display`, `serve-fex-browser.py` `<canvas>` + DOM input bridge, native `thunkgen` & x86/wasm64 Thunk build verification on `.swarm-tmp/` | Unit tests for ring buffer/surface ABI pass; Chrome 153 renders test framebuffer frames via `<canvas>` + receives keyboard/mouse events cleanly |
| **Phase 1** | Week 1–2 | `ThunkLibs/libSDL2/` thin Thunk (`Init`, `Window`, `Surface`, `Renderer`, `Texture`, `PollEvent`, `Ticks`), x86-64 guest `.so` + wasm64 host Thunk | Unmodified x86-64 SDL2 2D bouncing-box / interactive input demo runs inside FEX -> Chrome 153 at interactive FPS (`>= 30-60 fps`), verified pixel hash + synthetic click/key test |
| **Phase 2** | Week 2–3 | `fex_gpu_v1` batched binary command ring + `ThunkLibs/libEGL/` + `ThunkLibs/libGL/` -> OffscreenCanvas WebGL2 / WebGPU bridge + `SDL_GL_*` hookup | Real x86-64 OpenGL demo (`glxgears` / SDL2+GL3 textured cube + shader uniform updates) renders cleanly in Chrome 153 with hardware GPU acceleration |
| **Phase 3** | Week 3–5 | `ThunkLibs/libvulkan/` thin Thunk + cached `naga` SPIR-V->WGSL + WebGPU `GPUDevice` / `GPUCommandEncoder` / `GPUCanvasContext` executor (`VkSwapchainKHR`, compute, graphics) + `SDL_Vulkan_*` | Real x86-64 Vulkan compute test + hardware-rendered triangle/`vkcube` passes in Chrome 153 WebGPU (plus headless Node structural command-ring validation) |
| **Phase 4** | Week 5–6+ | `ThunkLibs/libwayland-client/` + private in-host Wayland compositor (`wl_shm` + GPU surface), rootless Xwayland (or thin X11/GLX fast-path), Desktop GL via Zink->WebGPU, staging ring & multi-thread command optimization | Unmodified Ubuntu Wayland + X11 GUI apps (GTK/Qt/SDL2-Wayland/X11) open, resize, accept input, and sustain smooth 60fps presentation in Chrome 153 |
| **Phase 5** | Week 7–9+ | **Windows / Wine Ecosystem Readiness**: (1) Private `fex-wasm-jit` Soft-MMU lazy `PROT_NONE` zero-backing reservation + `mprotect` split/commit + demand-zero (`Source/Interface/HLE/AnonymousMapping.cpp`, `Source/FEXWasm/GuestAddressSpace.h`), multi-threaded safe `WasmMemoryPageCache` TLB fast-path (`Source/FEXWasm/GuestMemoryCache.h`), x86_64 `fs`/`gs` TEB segment base + precise `SIGSEGV`/`ucontext_t` SEH + `futex`/`eventfd` readiness, and standard-ABI C-library thunks (`libasound`/`libpulse`/`libfreetype`/`zlib`); (2) Separate open-source deliverables outside `fex-wasm-jit`: native wasm64 `wineserver` in public `linux-wasm` distro / standalone open-source repo over Unix socket IPC, plus replaceable x86_64 Wine (New WoW64) + zlib DXVK guest rootfs | Soft-MMU lazy `PROT_NONE` (multi-GiB reserve with zero backing + partial `mprotect` commit) & multi-threaded TLB unit tests pass; unmodified x86_64 Wine (New WoW64) + native wasm64 `wineserver` boots a Windows GUI/D3D test app through existing `libwayland-client`/`libvulkan`/`libGL`/`fex_audio_v1` thunks in Chrome 153 |

---

## 5. Disk & Workspace Discipline
- All GUI/GPU experimental builds, shader-translator build caches, and staged `initramfs.cpio` test bundles MUST reside under `/symlink-mnt/s/VirtualHuman2026/repos/web86/FEX-exp/.swarm-tmp/` (NEVER `/tmp`), and heavy build artifacts / verified `initramfs.cpio` files are pruned immediately after verification.

---

## 6. Hardware-First WebGPU/WebGL2 Execution & IR Architecture Decision (2026-11-28)

1. **No Custom Shader IR — Reuse Existing Web-Native Standards Directly**:
   - **Vulkan / `fex_gpu_v1` (`0x100..0x11F`)**: Reuse standard **SPIR-V -> `Naga`/`Tint` WASM -> WGSL** (already hooked via `compileSpirvToWgsl` in `VulkanWebGPUExecutor.js`), keyed by SHA-256 / 64-bit hash in memory and IndexedDB so shaders compile once and hit hardware WebGPU (`GPUDevice.createShaderModule`) cleanly.
   - **OpenGL / ES (`0x001..0x0FF`)**: Use direct **GLSL -> GLSL ES 3.00** passthrough to hardware **WebGL2** (`WebGL2RenderingContext`), and route full Desktop GL 4.x / compute apps through Mesa **Zink -> `libvulkan` -> WebGPU**. Do **not** build or maintain a custom intermediate shader IR or software JIT shader interpreter.
2. **Keep Binary Command Ring Instead of Heavy Middle-IR**:
   - C++ Wasm64 host thunks (`libGL`, `libEGL`, `libvulkan`, `libSDL2`) perform stateful deduplication (redundant binds, viewport/scissor no-ops, dirty uniform ranges) in C++ and emit 8-byte aligned packed binary commands (`GpuBridgeABI.h` + `VulkanBridgeABI.h`) into shared `WebAssembly.Memory`, flushing in **1 `fex_gpu_submit` per `SwapBuffers` / `vkQueueSubmit`**.
3. **Eliminate Silent Software Degradation & Zero-Readback Presentation**:
   - **Current Gap Closed in Next Code Slice**: `build-private-code-arena-runtime.py` currently instantiates `createGpuImports({ memory, display })` without passing `gpuDevice` / `canvasContext` / `gl` because `worker.ts` lacked an asynchronously pre-warmed `GPUDevice` and transferred `OffscreenCanvas` (causing `createGpuImports` to select `createSoftwareRasterBackend` by default in Chrome!).
   - **Target Execution Order**:
     1. **Primary Hardware Path**: **WebGPU** (`navigator.gpu.requestAdapter()` + `requestDevice()` pre-warmed async at VM boot + `OffscreenCanvas` configured with `webgpu` `GPUCanvasContext`), so all Vulkan/Zink draw/compute/present never reads back pixels to CPU.
     2. **Immediate Secondary Hardware Path**: **WebGL2** (`OffscreenCanvas.getContext("webgl2")`, synchronous inside Worker, zero async race), giving `libGL`/`libEGL`/`SDL_GL` apps immediate native GPU execution even if WebGPU is disabled or initializing.
     3. **Display Scanout Acceleration**: Upgrade `fex_disp_v1` 2D surfaces (`SDL_Surface`, `SDL_Renderer`, `wl_shm`) from CPU `putImageData` to WebGL2 `texSubImage2D` / WebGPU `queue.writeTexture` + fullscreen textured quad when `OffscreenCanvas` GPU context is active.
     4. **Staging Slab Zero-Alloc**: Replace `stagingView.slice(...)` in `GpuImports.js` / `VulkanWebGPUExecutor.js` with one reusable non-shared `Uint8Array` transfer buffer sized cleanly for `SharedArrayBuffer` -> WebGPU `writeBuffer`/`writeTexture` and WebGL2 `bufferData`.
     5. **Software Fallback Scope & Explicit Telemetry**: Reserve `SoftwareRasterizer.js` strictly for headless Node / no-GPU environments (`backend=software`), and always surface active `backend=webgpu|webgl2|software` + GPU adapter/renderer info in `#display-status` so hardware acceleration cannot silently degrade unnoticed.

---

## 7. Windows / Wine Readiness & Strict LGPL-2.1 Boundary (2026-11-29)

To support unmodified Windows/Wine workloads cleanly without triggering LGPL-2.1 copyleft contamination inside the proprietary `fex-wasm-jit` engine:

1. **Four-Layer Licensing & Process Isolation Boundary**:
   - **L1 (`fex-wasm-jit`, Proprietary Engine)**: Generic x86/x86_64-to-Wasm JIT, Soft-MMU, and standard public-ABI thunks (`libvulkan`, `libGL`, `libEGL`, `libwayland-client`, `libSDL2`, `libX11`, and future `libasound`/`libpulse`/`libfreetype`/`zlib`). **Zero** Wine source code, **zero** LGPL Wine headers (`wine/unixlib.h`, `server_protocol.h`), **zero** static/dynamic linking against Wine binaries or `__wine_unix_call` internals.
   - **L2 (`linux-wasm` / Public OS & Distro Layer, Open Source)**: Houses any native wasm64 `wineserver` build behind standard Linux `execve` / POSIX Unix-domain-socket IPC, completely decoupled from L1 proprietary host imports (`fex_*`).
   - **L3 (Replaceable Guest Rootfs Layer)**: Unmodified x86_64 Wine (New WoW64 mode, LGPL-2.1) + zlib-licensed DXVK + VKD3D/user libraries, replaceable independently by the user.
   - **L4 (Optional Open-Source Wine Fork)**: Any future upstream Wine optimizations (e.g., `winewayland.drv` or wasm64 `wineserver` build fixes) remain in a separate LGPL-2.1 repository, communicating with L1 strictly via standard Wayland / Vulkan / OpenGL / Audio protocols.
2. **Soft-MMU Address-Space & Performance Prerequisites in L1 (`fex-wasm-jit`)**:
   - **Lazy `PROT_NONE` Reservation**: Skip eager `WasmGuestBacking::Allocate` when `Protection == 0` in `PrepareWasmAnonymousMapping`; track sparse zero-backing reserved ranges in `WasmGuestAddressSpace`, splitting and committing backing lazily on `mprotect` (`MEM_COMMIT`) and demand-zero access so Windows 48-bit fixed high addresses (`0x7ffe0000`, `0x140000000`, `0x7ff...`) compress into compact low Wasm linear memory without OOM.
   - **Multi-Threaded Soft-TLB**: Remove the `ActiveThreads > 1` fast-path bypass in `WasmMemoryPageCache::Lookup` (paired with epoch invalidation) so multi-threaded Wine processes retain hardware-comparable TLB speeds.
   - **OS/ABI Primitives & Standard C-Lib Thunks**: Verify x86_64 `fs`/`gs` TEB segment bases, precise `SIGSEGV`/`ucontext_t` delivery for Windows SEH, and `futex`/`eventfd` synchronization, while accelerating D3D -> DXVK -> `libvulkan` / `libGL` / `libwayland-client` / `fex_audio_v1` through standard L1 thunks.
