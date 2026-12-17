# `FEX-wasm` & `wafex` Dual-Repo Architecture, Directory & Naming Conventions

> **Core Principle: Upstream-Friendly Additive Isolation**  
> Upstream `FEX-Emu/FEX` implicitly assumes **Guest = x86/x86_64, Host = Arm64**. High-churn upstream paths (`Core/Frontend.{h,cpp}`, `Core/OpcodeDispatcher*`, `Core/X86Tables/`, `LinuxSyscalls/Arm64/`, `LinuxSyscalls/x64/`, `LinuxSyscalls/x32/`) MUST remain untouched in place so `git merge upstream/main` stays free of rename conflicts.

## 1. Dual-Repo Responsibility Boundary
- **`FEX-wasm` (`wasys-dev/FEX`, `wasm` branch)**:
  - Minimal Wasm host / musl compatibility (`toolchain_wasm64.cmake`, `#ifdef ARCHITECTURE_wasm64` / musl gating, `Wasm64Backend.h` / `Wasm64Dispatcher.h`, `FEX_EXTRA_IR_JSON`).
  - Multi-architecture Guest frontends under `FEXCore/Source/Interface/Core/Frontends/{X86,Arm64,Arm32,RiscV}/`.
  - Public guest state headers under `FEXCore/include/FEXCore/Core/{GuestArch.h,GuestState.h}`.
  - Guest Linux syscall tables under `Source/Tools/LinuxEmulation/LinuxSyscalls/Guest/{Arm64,Arm32,RiscV64,RiscV32}/`.
- **`wafex` (`fex-wasm-jit`, `main` branch)**:
  - Wasm JIT backend (`CodeEmitter/`, `Source/Interface/Core/JIT/`), Wasm-specific IR (`Source/Interface/IR/WasmIR.json`), and Wasm IR passes (`Source/Interface/IR/Passes/`).
  - Linux-Wasm runtime, `@wasys-dev/code-arena` transport, device bridges/thunks, and Node/Browser bindings.
  - Sole public header root `include/wafex/` (standalone unit-test shims live in `unittests/Shims/FEXCore/`).
  - Independent probe tools under `Source/Tools/WasmIRProbe/` and `Source/Tools/GuestELFProbe/` (both outputting to `${CMAKE_BINARY_DIR}/Bin/`).

## 2. Frontend & Syscall Layering Rules
- **Frontends (`FEXCore/Source/Interface/Core/Frontends/`)**: Organized by **ISA family** (`X86`, `Arm64`, `Arm32`, `RiscV`). `X86/` is a thin adapter bridge to upstream `Core/Frontend.{h,cpp}` + `Core/OpcodeDispatcher.{h,cpp}`. Per-arch decode tables stay self-contained inside `Frontends/<Arch>/` (never add top-level `Core/*Tables/`).
- **Linux Syscalls (`Source/Tools/LinuxEmulation/LinuxSyscalls/`)**: Organized by **Guest Linux ABI** under `LinuxSyscalls/Guest/{Arm64,Arm32,RiscV64,RiscV32}/` (`namespace FEX::HLE::Guest::*`), leaving upstream `Arm64/` (Host), `x64/`, and `x32/` untouched.

## 3. Canonical Architecture Lexicon
- **C++ dirs / files / enums / namespaces**: `Arm64`, `Arm32`, `RiscV64`, `RiscV32`, `X86_64`, `X86_32` (ISA families: `X86`, `Arm64`, `Arm32`, `RiscV`). Never use `aarch64` or `AArch64` in C++ identifiers/paths.
- **Internal JSON / CLI / JS `arch` strings**: lowercase `arm64`, `arm32`, `riscv64`, `riscv32`, `x86_64`, `x86_32`.
- **`aarch64`**: restricted strictly to external Linux/ELF/GNU boundaries (`EM_AARCH64`, `aarch64-linux-gnu-gcc`, `uname -m`).

## 4. `Wasm64`/`Wasm` vs `Wafex`/`wafex`/`WAFEX`
- **`Wasm64` / `Wasm`**: Host target ISA (`ARCHITECTURE_wasm64`, `Wasm64Backend.h`, `WasmIR.json`, `CompileWasm64IR`, `WasmIRProbe`).
- **`WAFEX` / `Wafex` / `wafex`**: Product/ABI/targets/headers (`WAFEX_*`, `WafexGuestELFProbe`, `WafexResolveTailTarget`, `#include <wafex/...>`).
