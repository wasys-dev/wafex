# Version convergence recovery — 2026-11-14

The long-running development goal remains paused. This checkpoint preserves existing implementation and candidates. Canonical private sources include unintegrated leaf-tested changes and have not all passed a full target build.

## Published source

See converged-repositories.json for exact commits. Public source and root pins were committed separately. The root LLVM worktree points to a newer already-published candidate while the SDK and root release pin retain their existing LLVM baseline. Historical uncommitted public candidates remain unstaged and are preserved in workspace-evidence.tar.zst.

Private FEX, prototype and jemalloc use codex/convergence-20261114 in private HighCWu repositories. Private source and evidence must remain private. New private repositories were created for fex-wasm-jit and fex-wasm-jemalloc. Upstream FEX and jemalloc push destinations are disabled locally.

## Recovery archives

- temporary-inputs.tar.zst stores content-addressed objects, mapped by temporary-index.json. temporary-verification.json records full decompression and per-object SHA-256 verification. This includes the exact /tmp/fex-wasm-local-source mirror actually used by prior builds. mirror-coverage-audit.json confirms all selected source files are covered.
- workspace-evidence.tar.zst stores protected dirty/untracked worktree candidates and private handoffs/evidence. workspace-index.json and workspace-verification.json record content verification.
- supplemental-temporary-source.tar.gz preserves root-level temporary FEX/platform source candidates whose names lacked the usual prefixes. Its SHA-256 file map is supplemental-source-index.json.
- Initial binary worktree diffs and status inventories are also preserved.

Restore the tested source mirror into a new empty directory using `python3 restore_temporary.py /path/to/recovery`. The script verifies object hashes and refuses existing destination files. It never overwrites original absolute paths. Select other files with --prefix /tmp/<chosen-prefix>. Symlink targets are recorded separately in the index and may require manual reconstruction.

Rebuildable compiler intermediates, dependency caches and SDK/Nix closures were deliberately excluded. The prior SDK is /nix/store/vbx25l1g1zgdwfbxi007q20qf4pwbr19-linux-wasm-dynamic-sdk-wasm64 and assets are /nix/store/a8c526a6fbpw9kacp3cj4s6dgp06r9hc-linux-wasm-runtime-assets-wasm64. Bootstrap scripts and source pins are preserved. Temporary working copies were retained, and no sole important selected source/evidence copy is left under /tmp.

## Acceptance limits

Public dynamic process-copy candidate is distro 43f709b plus Linux 16e342a1a. Host/type checks passed, but target Node checks 43541200253 and 43541206402 were dispatched asynchronously and remain pending at checkpoint. Full C-stack fork, nonempty DSO TLS replay and multithread private fork are outside current accepted support.

Private integrated build mirror has actual prior Node/browser evidence preserved in the archive. Canonical checkpoint includes later candidates and does not inherit every acceptance result automatically. No new feature or performance claim is made by this checkpoint.
