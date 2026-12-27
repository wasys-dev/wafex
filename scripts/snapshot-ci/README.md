# Wasm64 snapshot compiler CI staging

Run `stage-and-build-snapshot.sh` after the SDK build has generated
`compile_commands.json` and the `Bin/FEXOfflineCompiler` Ninja target.

```sh
scripts/snapshot-ci/stage-and-build-snapshot.sh \
  --repo-root "$GITHUB_WORKSPACE" \
  --sdk-build-dir "$RUNNER_TEMP/fex-wasm64-build" \
  --output-dir "$RUNNER_TEMP/snapshot-compiler"
```

The script requires the `External/FEX` checkout recorded by the repository,
checks and applies the ordered patch series under `patches/`, and invokes
`scripts/build-snapshot-compiler.py` with the SDK compile database and final
Ninja link command. It uses the general profile defaults of 65,536 cache
entries and an 8,192-entry L1 cache. Both values can be overridden with the
matching command-line options.

The patch series changes five FEX translation units that the snapshot builder
recompiles directly: the Arm64 dispatcher, register allocator, vector
dispatcher, AVX dispatcher, and redundant flag elimination pass. The patch
inputs carry no author or sign-off records. Existing copyright and license
headers in the FEX source files are retained; this directory does not assign
new authorship.

The compile database is copied into a temporary build-directory view. A
leading `ccache` or `sccache` launcher is preserved through a small compiler
shim because the snapshot builder needs the compiler executable as the first
command token. The SDK build directory itself is not rewritten. The generated
link command is obtained with `ninja -t commands Bin/FEXOfflineCompiler`; no
SDK target is built by this script.
