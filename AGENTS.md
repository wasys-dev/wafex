# wafex (`fex-wasm-jit`) Architecture & Engineering Guidelines

`wafex` (`wasys-dev/wafex`) is the WebAssembly JIT backend, Wasm-specific IR/Pass optimizer, and Linux-Wasm runtime paired with `External/FEX` (`wasys-dev/FEX`, `wasm` branch).

## 1. Dual-Repo Responsibility Boundary
- **`wafex` (`fex-wasm-jit`) owns**:
  - Wasm code emission (`CodeEmitter/`) and Wasm64 JIT lowering (`Source/Interface/Core/JIT/*Ops.cpp`, `IRCompiler.cpp`, `Source/Interface/Core/Dispatcher/`).
  - Wasm-specific IR definitions (`Source/Interface/IR/WasmIR.json`, injected into `FEXCore` via `FEX_EXTRA_IR_JSON`) and Wasm-specific IR optimization passes (`Source/Interface/IR/Passes/*Pass.cpp`).
  - Wasm runtime & Linux-Wasm host bridges: `CodeManager` / `@wasys-dev/code-arena`, user memory/poll/signal handling, Display/GPU/Audio/Wayland/X11/SDL2/Vulkan bridges, and Node/Browser bindings.
- **`External/FEX` (`FEX-wasm`) owns**:
  - Minimal Wasm host / musl compatibility and multi-architecture Guest frontends (`x86`/`x86_64`, `Arm64`, `Arm32`, `RiscV64`, `RiscV32` → standard `FEXCore::IR`).
  - Do NOT add new Guest ISA decoders or raw `CPUState` field hacks (like abusing `mm[]`/`Dr[]`) inside `wafex`; place Guest frontends in `FEX-wasm/FEXCore/Source/Interface/Core/Frontends/`.

## 2. FEX-Native Directory & Naming Conventions
- **Mirror FEX layering**:
  - `CodeEmitter/` ↔ `FEX/CodeEmitter/`
  - `Source/Common/` ↔ `FEX/Source/Common/`
  - `Source/Interface/{Context,Core,IR,Thunk,Utils}/` ↔ `FEX/FEXCore/Source/Interface/...` (pure JIT/IR/runtime layer)
  - `Source/Tools/{LinuxEmulation,WasmIRProbe,HostApp,RuntimeChain}/` ↔ `FEX/Source/Tools/...` (new HLE/bridge modules belong under `Source/Tools/LinuxEmulation/`)
  - `include/wafex/` for public `wafex` headers (use `<wafex/...>` rather than introducing new top-level header prefixes; `include/FEXCore/` is strictly for `WAFEX_STANDALONE=ON` unit-test shims).
- **Naming**:
  - C++ directories/files: `PascalCase` (`*Ops.cpp` for JIT lowering, `*Pass.{h,cpp}` for IR passes, `Test*.cpp` for C++ unit tests in `unittests/`).
  - Namespaces: `FEXCore::IR`, `FEXCore::CPU::Wasm64`, `FEXCore::Frontend`, `FEX::HLE`, `Wafex` (host glue/public API only).
  - Wasm-only IR ops: `OP_WASM*` defined in `Source/Interface/IR/WasmIR.json`.
  - JS/TS scripts & tests: `kebab-case` (`.mjs`/`.ts`); Python tests: `snake_case`.

## 3. Performance Invariants
- Preserve Tier 0/1 compilation efficiency, `DirectFlatGuestMemory`, `SelfLoop` / `DeferredSelfLoopTail`, `return_call` block chaining, inline indirect branch caching, and per-arch pass pruning (never force x86-only `ValidateCodeBytes`/x87/PF/AF overhead onto ARM64 or RISC-V).
- Every structural refactor must keep `build-host` `ctest`, Python `unittest`, and V8 `FEXCore::IR` tests 100% passing with zero performance regression.
