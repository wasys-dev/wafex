# Running one build on GitHub Actions

Push reviewed changes to a branch containing the lane-aware workflow. Select
the narrowest lane that exercises the change. Each run checks out the remote
revision, so uncommitted edits and changes in sibling worktrees are excluded.

```bash
repo=wasys-dev/wafex
ref=codex/ci-offload-wafex-20261227
gh workflow run ci.yml -R "$repo" --ref "$ref" -f lane=spans
gh run list -R "$repo" -b "$ref" --json databaseId,headSha,status,conclusion
```

| Lane | What runs on Ubuntu | Downloadable outputs |
| --- | --- | --- |
| `spans` | GCC and Clang, dual-stream memory operations, register and span fixtures, read coalescing on and off | Sanitized executables, logs, revision and checksums |
| `scalar` | GCC and Clang, scalar lowering models | Same |
| `cir` | GCC and Clang, isolated cold IR execution and dispatcher fixtures | Same |
| `units` | All three sanitizer suites | Six separate bundles |
| `memory` | Native x86-64 Linux SSE copy, scan and guard-page controls | ELF files, IFUNC fingerprints, logs and checksums |
| `host` | Host CTest, multi-architecture FEX IR and V8 probes | CTest report, build diagnostics and available probes |
| `wasm64` | Wasm64 SDK build | wafex, server and build metadata |
| `snapshot` | Wasm64 build plus ExternalMM compiler and 32/64-bit profile checks | Wasm64 binaries, verified snapshot bundle and separate check results |
| `gui` | Wasm64 GUI bridge build | GUI package |
| `all` | All of the above | Per-job artifacts |

The sanitizer suite uses isolated experimental fixtures in
`test/remote-units`. Its cold IR sources, page cache mock and candidate headers
are scoped to these tests. The dual-stream suite includes the normal JIT
headers. When a candidate changes, update the corresponding fixture or test
the integrated compiler using `snapshot`. A model result does not measure
the speed of an x86 process. Native Linux controls and emitted-module checks
also do not replace booting the target Linux image.

## Reusing results

Check the run's full revision and job results before using any output.
Failed jobs can upload diagnostic artifacts. Choose a fresh output directory.

```bash
run=REPLACE_WITH_RUN_ID
gh run view "$run" -R "$repo" --json headSha,conclusion,jobs
rev=$(gh run view "$run" -R "$repo" --json headSha --jq .headSha)
gh run download "$run" -R "$repo" -n "spans-clang-$rev" -D "out/$run"
(cd "out/$run" && sha256sum -c SHA256SUMS)
```

The sanitizer bundles are kept for three days, native, host and snapshot
bundles for five days, and the standard Wasm64 and GUI builds for fourteen
days. The SDK archive is cached by its SHA-256 and checked before import.
Compiler caches are separated by lane and platform. Treat all caches as
disposable. Do not upload a home directory, a local SDK or a working tree.

The sibling [kwfex adapter workflow](https://github.com/wasys-dev/kwfex/actions/workflows/adapter.yml)
runs native GCC and Clang MM checks and a simulated slot table stress test.
Its artifacts identify the kwfex revision independently.
