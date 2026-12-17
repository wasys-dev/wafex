# Third-Party Notices

This repository (`wafex`) includes adaptations of ideas and utilities from the following open-source projects under the MIT License:

---

## 1. pithings/unkernel (`js/core/*` SDK)

- **Source**: `https://github.com/pithings/unkernel` (`js/core/jit.ts`, `js/core/opfs-disk.ts`, `js/core/sound-ring.ts`, `js/core/vk-formats.ts`, `js/core/snapshot.ts`, `js/core/kwsparse.ts`, `js/core/block.ts` — MIT-licensed `js/core/*` SDK)
- **License**: MIT License
- **Copyright**: `Copyright (C) 2026 Pooya Parsa <pooya@pi0.io>`
- **Adapted Patterns**:
  - `js/core/jit.ts`: V8 GC pressure nudging via `FinalizationRegistry` + `ArrayBuffer.transfer(0)` (`persistent-code-cache.js`, `generated-code-arena.js`).
  - `js/core/opfs-disk.ts`, `js/core/block.ts`: OPFS sparse-extent / capacity-truncate hygiene, `dirtySinceFlush` clean-handle flush skipping, and monotonic disk `writeGeneration` sealing (`opfs-block-device.js`, `opfs-block-worker.js`).
  - `js/core/snapshot.ts`, `js/core/kwsparse.ts`: Sparse page-granularity memory snapshot encoding/decoding skipping all-zero pages (`snapshot-codec.mjs`).
  - `js/core/sound-ring.ts`: SPSC audio queued-frame delay tracking, underrun accounting, and clean stop-drain reset (`web-audio-player.js`).
  - `js/core/vk-formats.ts`: Extended `VkFormat` to WebGPU texture format & texel byte-size mappings (`vulkan-webgpu-executor.js`).
- **Scope Note**: Only MIT-licensed `js/core/*` SDK patterns listed above are adapted. GPL-2.0-or-later portions of `pithings/unkernel` are **NOT** included or copied in this repository.

```text
MIT License

Copyright (C) 2026 Pooya Parsa <pooya@pi0.io>

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## 2. tidemarksh/tidemark (`packages/engine/*`, `crates/io/gpu/vulkan`)

- **Source**: `https://github.com/tidemarksh/tidemark` (`packages/engine/src/index.ts`, `crates/io/gpu/vulkan`)
- **License**: Dual-licensed `MIT OR Apache-2.0` (used in this repository under the **MIT License**)
- **Copyright**: `Copyright (c) Tidemark contributors`
- **Scope Note**: Adapted patterns include `FinalizationRegistry`-based GC tracking / pressure nudging, idle module eviction, growable `SharedArrayBuffer` / cross-worker `WebAssembly.Module` sharing, and Vulkan-to-WebGPU format/upload patterns (`vulkan-webgpu-executor.js`).

```text
MIT License

Copyright (c) Tidemark contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
