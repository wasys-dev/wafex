# wafex

WebAssembly64 JIT backend and Linux-on-Wasm runtime layer for [FEX](https://github.com/wasys-dev/FEX).

## Repository Layout

- `External/FEX`: `wasys-dev/FEX` (`wasm` branch) submodule containing the FEX frontend, IR, and Linux emulation integration.
- `include/wafex`: Sole public `wafex` ABI and runtime bridge headers.
- `Source/Tools/LinuxEmulation`: Linux-on-Wasm HLE runtime imports, memory/FD/signal/device bridges.
- `Source/Tools/WasmIRProbe` & `Source/Tools/GuestELFProbe`: Standalone native IR and multi-arch Guest ELF probes (outputting to `Bin/`).
- `Source/Interface`: Context runtime, code manager, code cache, and Wasm module transport.
- `CodeEmitter`: WebAssembly bytecode emitter (`WafexCodeEmitter`).
- `package.json`: Consumes `@wasys-dev/{code-arena,host-abi-spec,web-devices}` from `wasys-dev/distro` (currently via local `link:` during workspace development; will switch to published npm version ranges upon release).
- `runtime/code-arena`: Thin staging glue (`node-kernel.mjs`, `worker-import-provider.mjs`) binding staged runtime outputs to `@wasys-dev/code-arena`.
- `scripts`: Build, rootfs, and acceptance/benchmark helpers.
- `unittests`, `test`: Standalone host C++ tests (`unittests/Shims` for standalone FEXCore stubs) and JS/Python test suites.
- `docs/ARCHITECTURE_CONVENTIONS.md`: Dual-repo boundary, directory layering, and canonical naming conventions.

## Host Unit Tests

```bash
cmake -S . -B build-host
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure
```

## Wasm64 Build

Initialize the `External/FEX` submodule and configure from the top-level `wafex` tree with the `wasm64` toolchain and SDK:

```bash
git submodule update --init External/FEX
cmake -S . -B build-wasm64 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=External/FEX/Data/CMake/toolchain_wasm64.cmake \
  -DCMAKE_PROJECT_FEX_INCLUDE="$PWD/cmake/wasm64-sjlj-nolto.cmake" \
  -DWAFEX_SDK_ROOT=/path/to/linux-wasm-dynamic-sdk-wasm64 \
  -DWAFEX_MAX_MEMORY_PAGES=262144 \
  -DWAFEX_SOFTWARE_MAPPINGS=ON \
  -DWAFEX_CODE_ARENA=ON \
  -DBUILD_TESTING=OFF \
  -DBUILD_FEXCONFIG=OFF \
  -DBUILD_THUNKS=OFF
cmake --build build-wasm64 --target FEX FEXServer -j
```

Outputs are placed in `build-wasm64/Bin/wafex` and `build-wasm64/Bin/wafex-server`.

## License

MIT — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
