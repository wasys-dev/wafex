#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the private code arena runtime from an exact distro revision.

The output kernel package borrows the caller's matching vmlinux.wasm and
@lowland/bytes package. Keep these inputs available for its lifetime. The
kernel index path is suitable for --kernel-js in run-linux-fex.sh.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile


PROJECT = Path(__file__).resolve().parents[1]
NAMESPACE = "fex_jit_v1"
PUBLIC_NAMESPACE = "wasm_code_arena_v1"
ARENA_NAMESPACES = (NAMESPACE, PUBLIC_NAMESPACE)
IMPORTS = ("create", "destroy", "publish", "release", "invoke")
ARENA_SOURCES = ("PersistentCodeCache", "GeneratedCodeImports", "GeneratedCodeArena", "GeneratedCodeModule")
OPTIONAL_ARENA_SOURCES = ("SnapshotCodec", "SnapshotStore", "SnapshotManager")
PUBLIC_ARENA_EXPORTS = (
    "GeneratedCodeArena",
    "createGeneratedCodeImports",
    "createPersistentCodeCache",
    "inspectGeneratedCode",
)
PUBLIC_WORKER_IMPORT_EXPORTS = ("createWorkerImportProvider", "workerImportFunctions")


def active_arena_sources(assets=None):
    if assets is None:
        assets = PROJECT / "Source" / "Interface" / "Utils"
    return list(ARENA_SOURCES) + [
        name for name in OPTIONAL_ARENA_SOURCES if os.path.exists(assets / f"{name}.mjs")
    ]
DISP_NAMESPACE = "fex_disp_v1"
DISP_IMPORTS = ("surface_create", "surface_destroy", "surface_present", "poll_events", "clipboard_set", "clipboard_get")
DISP_SOURCES = ("DisplayImports", "GpuDisplayPresenter", "MultiWindowCompositor", "BrowserEnvCheck", "OpfsBlockDevice", "OpfsBlockWorker", "HttpCowBlockDevice")
AUDIO_NAMESPACE = "fex_audio_v1"
AUDIO_IMPORTS = ("stream_open", "stream_write_notify", "stream_pause", "stream_close")
AUDIO_SOURCES = ("AudioImports", "WebAudioPlayer")
GPU_NAMESPACE = "fex_gpu_v1"
GPU_IMPORTS = ("context_create", "context_destroy", "submit", "buffer_readback")
GPU_SOURCES = ("GpuImports", "GpuServiceWorker", "NagaSpirvBridge", "SoftwareRasterizer", "SpirvToWgsl", "VulkanWebGPUExecutor")


def _atomic_write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.tmp.", dir=str(path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
        os.replace(tmp_path, path)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def replace_once(source, needle, replacement):
    text = source.read_text(encoding="utf-8")
    if text.count(needle) != 1:
        raise ValueError(f"{source.name}: expected a single {needle.strip()!r}")
    source.write_text(text.replace(needle, replacement), encoding="utf-8")


def export_kernel(distro, revision, stage):
    paths = (
        "packages/kernel/src",
        "packages/kernel/tsconfig.json",
        "packages/kernel/package.json",
    )
    with subprocess.Popen(
        ["git", "-C", str(distro), "archive", "--format=tar", revision, "--", *paths],
        stdout=subprocess.PIPE,
    ) as process:
        with tarfile.open(fileobj=process.stdout, mode="r|") as archive:
            archive.extractall(stage, filter="data")
        if process.wait() != 0:
            raise ValueError(f"could not export tracked kernel sources from {revision}")
    return stage / "packages" / "kernel"


def export_code_arena(distro, revision, stage):
    """Export the public code-arena package at the same pinned distro revision."""
    package_dir = "packages/code-arena"
    directory = subprocess.run(
        ["git", "-C", str(distro), "ls-tree", "-d", "--name-only", revision, "--", package_dir],
        capture_output=True,
        text=True,
    )
    if directory.returncode != 0:
        raise ValueError(
            f"could not inspect distro revision {revision} for @lowland/code-arena: "
            f"{directory.stderr.strip()}"
        )
    if not directory.stdout.strip():
        return None

    tracked = subprocess.run(
        ["git", "-C", str(distro), "ls-tree", "-r", "--name-only", revision, "--", package_dir],
        capture_output=True,
        text=True,
    )
    if tracked.returncode != 0:
        raise ValueError(
            f"could not list @lowland/code-arena files at {revision}: "
            f"{tracked.stderr.strip()}"
        )
    tracked_paths = set(tracked.stdout.splitlines())
    manifest_path = f"{package_dir}/package.json"
    if manifest_path not in tracked_paths:
        raise ValueError(
            f"distro revision {revision} has packages/code-arena but no package.json"
        )

    paths = [manifest_path, f"{package_dir}/src"]
    notice_path = f"{package_dir}/THIRD_PARTY_NOTICES.md"
    if notice_path in tracked_paths:
        paths.append(notice_path)
    with subprocess.Popen(
        ["git", "-C", str(distro), "archive", "--format=tar", revision, "--", *paths],
        stdout=subprocess.PIPE,
    ) as process:
        with tarfile.open(fileobj=process.stdout, mode="r|") as archive:
            archive.extractall(stage, filter="data")
        if process.wait() != 0:
            raise ValueError(f"could not export @lowland/code-arena sources from {revision}")

    package = stage / package_dir
    if not (package / "package.json").is_file():
        raise ValueError(
            f"distro revision {revision} has an incomplete @lowland/code-arena package"
        )
    return package


def validate_public_arena_package(package):
    """Validate package exports and required runtime symbols before staging."""
    package = package.resolve(strict=True)
    manifest_path = package / "package.json"
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ValueError(f"cannot read @lowland/code-arena package manifest: {error}") from error

    if manifest.get("name") != "@lowland/code-arena" or manifest.get("type") != "module":
        raise ValueError("distro code-arena package must be @lowland/code-arena with type=module")
    root_exports = (manifest.get("exports") or {}).get(".")
    if not isinstance(root_exports, dict):
        raise ValueError("@lowland/code-arena must export its root entry with types/default fields")

    entries = {}
    package_root = package.resolve(strict=True)
    for field in ("types", "default"):
        relative = root_exports.get(field)
        if not isinstance(relative, str) or not relative.startswith("./"):
            raise ValueError(f"@lowland/code-arena root export is missing a relative {field} entry")
        target = (package_root / relative[2:]).resolve(strict=True)
        if not target.is_relative_to(package_root) or not target.is_file():
            raise ValueError(f"@lowland/code-arena {field} export escapes the package or is missing")
        entries[field] = target

    source = entries["default"].parent
    declarations = entries["types"].read_text(encoding="utf-8")
    for name in ARENA_SOURCES:
        for suffix in (".mjs", ".d.ts"):
            declaration_path = source / f"{name}.d.ts"
            if not (source / f"{name}{suffix}").is_file():
                raise ValueError(f"@lowland/code-arena is missing src/{name}{suffix}")
            if suffix == ".d.ts":
                declarations += "\n" + declaration_path.read_text(encoding="utf-8")
    worker_imports_module = source / "WorkerImports.mjs"
    worker_imports_types = source / "WorkerImports.d.ts"
    if worker_imports_module.is_file() != worker_imports_types.is_file():
        raise ValueError("@lowland/code-arena has an incomplete WorkerImports module")
    has_worker_imports = worker_imports_module.is_file()
    if has_worker_imports:
        declarations += "\n" + worker_imports_types.read_text(encoding="utf-8")
    missing_types = [
        name
        for name in (*PUBLIC_ARENA_EXPORTS, *(PUBLIC_WORKER_IMPORT_EXPORTS if has_worker_imports else ()))
        if re.search(rf"\b{re.escape(name)}\b", declarations) is None
    ]
    if missing_types:
        raise ValueError(
            "@lowland/code-arena declarations are missing public exports: "
            + ", ".join(missing_types)
        )

    node = shutil.which("node")
    if not node:
        raise ValueError("node is required to validate @lowland/code-arena public exports")
    validation_script = """import { pathToFileURL } from 'node:url';
const api = await import(pathToFileURL(process.argv[1]).href);
const required = JSON.parse(process.argv[2]);
const missing = required.filter((name) => !(name in api));
if (missing.length) throw new Error(`missing public exports: ${missing.join(', ')}`);
"""
    checked = subprocess.run(
        [
            node,
            "--input-type=module",
            "-e",
            validation_script,
            str(entries["default"]),
            json.dumps((*PUBLIC_ARENA_EXPORTS, *(PUBLIC_WORKER_IMPORT_EXPORTS if has_worker_imports else ()))),
        ],
        capture_output=True,
        text=True,
    )
    if checked.returncode != 0:
        detail = checked.stderr.strip() or checked.stdout.strip()
        raise ValueError(f"@lowland/code-arena public export validation failed: {detail}")

    return {
        "source": source,
        "version": str(manifest.get("version", "")),
        "workerImports": has_worker_imports,
    }


def supports_generic_worker_imports(kernel_source, public_info):
    if not public_info or not public_info.get("workerImports"):
        return False
    index = (kernel_source / "index.ts").read_text(encoding="utf-8")
    worker = (kernel_source / "worker.ts").read_text(encoding="utf-8")
    dylink = (kernel_source / "dylink_process.ts").read_text(encoding="utf-8")
    return (
        (kernel_source / "worker-imports.ts").is_file()
        and "workerImportProviders?: readonly WorkerImportProviderDescriptor[]" in index
        and "loadWorkerImportProviders" in worker
        and 'type: "worker_extension"' in worker
        and "workerImportHostFunctions?" in dylink
    )


def patch_kernel(source, helpers):
    wasm = source / "wasm.ts"
    anchor = r'  "env\0memory\0memory",'
    allowed = "\n".join(
        rf'  "{namespace}\0{name}\0function",'
        for namespace in ARENA_NAMESPACES
        for name in IMPORTS
    )
    replace_once(wasm, anchor, f"{anchor}\n{allowed}")

    typed = source / "user-functions.ts"
    anchor = "  const code = signatures.flatMap"
    signatures = "\n".join(
        f'      ["{namespace}", "{name}", {params}, {result}],'
        for namespace in ARENA_NAMESPACES
        for name, params, result in (
            ("create", "[]", "i"),
            ("destroy", "[i]", "i"),
            ("publish", "[i, i, w, w, i]", "w"),
            ("release", "[i, i]", "i"),
            ("invoke", "[i, i, i, w]", "w"),
        )
    )
    replace_once(
        typed,
        anchor,
        f'''  if (address === "i64") {{
    signatures.push(
{signatures}
    );
  }}
{anchor}''',
    )
    anchor = "  if (!functions.length) return true;"
    replace_once(
        typed,
        anchor,
        f'''{anchor}
  if (address !== "i64" && functions.some(
    (entry) => entry.module === "{NAMESPACE}" || entry.module === "{PUBLIC_NAMESPACE}",
  ))
    return false;''',
    )

    worker = source / "worker.ts"
    anchor = 'import { user_function_imports_supported } from "./user-functions.ts";'
    replace_once(
        worker,
        anchor,
        anchor
        + '\nimport { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";'
        + '\nimport { createPersistentCodeCache } from "./private-code-arena/PersistentCodeCache.js";',
    )
    replace_once(
        worker,
        '  | { type: "worker_exit" };',
        '  | { type: "code_cache_stats"; stats: unknown }\n'
        '  | { type: "worker_exit" };',
    )
    index = source / "index.ts"
    anchor = "            default:\n              unreachable(message);"
    replace_once(
        index,
        anchor,
        """            case "code_cache_stats": {
              const sinks = globalThis as {
                __fexCodeCacheSink?: (msg: unknown) => void;
                __fexDisplaySink?: (msg: unknown) => void;
              };
              (sinks.__fexCodeCacheSink ?? sinks.__fexDisplaySink)?.(message);
              break;
            }
""" + anchor,
    )
    unknown_reason = "unknown machine termination reason: ${message.reason}"
    if unknown_reason in index.read_text(encoding="utf-8"):
        replace_once(index, unknown_reason, "unknown machine termination reason")
    anchor = "const stop_worker = () => {\n  try {"
    replace_once(
        worker,
        anchor,
        """const active_generated_code_retires = new Set<() => void>();
let shared_code_cache: ReturnType<typeof createPersistentCodeCache> | undefined;
const get_shared_code_cache = () => {
  if (!shared_code_cache) {
    try {
      shared_code_cache = createPersistentCodeCache({
        dbName: "fex-wasm-code-cache",
        maxEntries: 65536,
        maxTotalBytes: 512 * 1024 * 1024,
      });
    } catch {
      return null;
    }
  }
  return shared_code_cache;
};
// Eagerly start IndexedDB hydration while the kernel boots so Round 1/2 lookups hit immediately.
void get_shared_code_cache();
let code_cache_publish_count = 0;
const emit_code_cache_stats = (cache: ReturnType<typeof createPersistentCodeCache> | undefined) => {
  if (!cache) return;
  try {
    if (typeof postMessage === "function") {
      postMessage({ type: "code_cache_stats", stats: cache.getStats() });
    }
  } catch {}
};
const retire_active_generated_code = () => {
  for (const retire of active_generated_code_retires) {
    try {
      retire();
    } catch {}
  }
  active_generated_code_retires.clear();
  if (shared_code_cache) {
    const cache = shared_code_cache;
    shared_code_cache = undefined;
    cache.flushSync?.();
    emit_code_cache_stats(cache);
    void cache.close().catch(() => {});
  }
};

const stop_worker = () => {
  try {
    retire_active_generated_code();""",
    )
    anchor = "      worker_exit() {\n"
    replace_once(
        worker,
        anchor,
        """      worker_exit() {
        retire_active_generated_code();
""",
    )
    anchor = "  const poll_threads = new WeakMap<WebAssembly.Instance, ReturnType<typeof user_poll_thread>>();"
    replace_once(
        worker,
        anchor,
        anchor
        + "\n  const generated_code_retirements = new WeakMap<WebAssembly.Instance, () => void>();",
    )
    anchor = "    created = new WebAssembly.Instance(context.module, {\n"
    replace_once(
        worker,
        anchor,
        f'''    let generatedCode: ReturnType<typeof createGeneratedCodeImports> | undefined;
    const generatedImports = () => {{
      if (!created) throw new Error("generated code is unavailable during instance construction");
      if (!generatedCode) {{
        const helpers: Record<string, Function> = Object.create(null);
        for (const name of {json.dumps(helpers)}) {{
          const helper = created.exports[name];
          if (typeof helper !== "function") throw new Error(`missing generated code helper: ${{name}}`);
          // Direct typed Wasm exports preserve v128 without JS marshaling.
          helpers[name] = helper;
        }}
        generatedCode = createGeneratedCodeImports({{
          memory: context.memory,
          helpers,
          maxSlots: 32768,
          maxBytes: 192 * 1024 * 1024,
          maxArenas: 4,
          codeCache: get_shared_code_cache(),
        }});
      }}
      return generatedCode.imports.{PUBLIC_NAMESPACE} ?? generatedCode.imports.{NAMESPACE};
    }};
    const generatedCodeHostImports = {{
      create: () => generatedImports().create(),
      destroy: (id: number) => generatedImports().destroy(id),
      publish: (id: number, generation: number, bytes: bigint, size: bigint, count: number) => {{
        const res = generatedImports().publish(id, generation, bytes, size, count);
        if ((++code_cache_publish_count & 63) === 0 && shared_code_cache) {{
          emit_code_cache_stats(shared_code_cache);
        }}
        return res;
      }},
      release: (id: number, generation: number) => generatedImports().release(id, generation),
      invoke: (id: number, generation: number, ordinal: number, frame: bigint) =>
        generatedImports().invoke(id, generation, ordinal, frame),
    }};
    const requestsGeneratedCode = WebAssembly.Module.imports(context.module).some(
      (entry) => entry.module === "{NAMESPACE}" || entry.module === "{PUBLIC_NAMESPACE}",
    );
    if (requestsGeneratedCode && context.address !== "i64")
      throw new Error("generated code requires a wasm64 process");
{anchor}      ...(requestsGeneratedCode ? {{
        {NAMESPACE}: generatedCodeHostImports,
        {PUBLIC_NAMESPACE}: generatedCodeHostImports,
      }} : {{}}),
''',
    )
    anchor = "    maintenanceReady = true;\n    return created;"
    replace_once(
        worker,
        anchor,
        """    maintenanceReady = true;
    if (requestsGeneratedCode) {
      const retire_generated = () => generatedCode?.retire();
      active_generated_code_retires.add(retire_generated);
      generated_code_retirements.set(created, () => {
        active_generated_code_retires.delete(retire_generated);
        retire_generated();
      });
    }
    return created;""",
    )
    anchor = "    instance = create_instance(context);"
    replace_once(
        worker,
        anchor,
        """    const previous_generated_instance = fresh_memory ? instance : null;
    instance = create_instance(context);
    if (previous_generated_instance) {
      const retire = generated_code_retirements.get(previous_generated_instance);
      generated_code_retirements.delete(previous_generated_instance);
      retire?.();
    }""",
    )


def patch_termination_reason_compatibility(source):
    """Avoid an exhaustive-switch `never` error on supported kernel revisions."""
    index = source / "index.ts"
    unknown_reason = "unknown machine termination reason: ${message.reason}"
    if unknown_reason in index.read_text(encoding="utf-8"):
        replace_once(index, unknown_reason, "unknown machine termination reason")


def stage_arena(
    source,
    output,
    public_package=None,
    *,
    helper_names=(),
    generic_worker_imports=False,
):
    declarations = source / "private-code-arena"
    declarations.mkdir()
    compatibility_assets = PROJECT / "Source" / "Interface" / "Utils"
    public_info = validate_public_arena_package(public_package) if public_package else None
    assets = public_info["source"] if public_info else compatibility_assets

    if public_info:
        for name in ARENA_SOURCES:
            if name != "GeneratedCodeImports":
                shutil.copyfile(assets / f"{name}.d.ts", declarations / f"{name}.d.ts")
        if generic_worker_imports:
            if not public_info.get("workerImports"):
                raise ValueError("generic Worker imports require the public WorkerImports module")
            shutil.copyfile(assets / "WorkerImports.d.ts", declarations / "WorkerImports.d.ts")
    else:
        (declarations / "PersistentCodeCache.d.ts").write_text(
            """export function createPersistentCodeCache(options?: {
  dbName?: string;
  abiKey?: string;
  maxEntries?: number;
  maxTotalBytes?: number;
  onPersist?: ((batch: { dbName: string; clear: boolean; ops: Array<Record<string, unknown>> }) => void) | null;
  hydrateFromHost?: (() => Promise<Array<unknown> | null>) | null;
  compileModule?: (bytes: Uint8Array) => WebAssembly.Module;
}): {
  backend: string;
  ready: Promise<void>;
  getOrCompile(bytes: Uint8Array, options?: { takeOwnership?: boolean; beforeCompile?: ((bytes: Uint8Array) => void) | null }): WebAssembly.Module;
  get(hash: string): WebAssembly.Module | undefined;
  set(hash: string, module: WebAssembly.Module, bytes?: Uint8Array | null): void;
  clear(): void;
  flush(): Promise<void>;
  flushSync(): void;
  close(): Promise<void>;
  getStats(): Record<string, unknown>;
};
""",
            encoding="utf-8",
        )

    (declarations / "GeneratedCodeImports.d.ts").write_text(
        f"""export function createGeneratedCodeImports(options: {{
  memory: WebAssembly.Memory;
  helpers: Record<string, Function>;
  maxSlots: number;
  maxBytes: number;
  maxArenas?: number;
  codeCache?: unknown;
  onPublishError?: ((err: unknown, info: {{ id: number; generation: number; size: bigint; count: number }}) => void) | null;
}}): {{
  imports: {{
    {NAMESPACE}: {{
      create(): number;
      destroy(id: number): number;
      publish(id: number, generation: number, bytes: bigint, size: bigint, count: number): bigint;
      release(id: number, generation: number): number;
      invoke(id: number, generation: number, ordinal: number, frame: bigint): bigint;
    }};
    {PUBLIC_NAMESPACE}: {{
      create(): number;
      destroy(id: number): number;
      publish(id: number, generation: number, bytes: bigint, size: bigint, count: number): bigint;
      release(id: number, generation: number): number;
      invoke(id: number, generation: number, ordinal: number, frame: bigint): bigint;
    }};
  }};
  close(): void;
  retire(): void;
}};
""",
        encoding="utf-8",
    )

    module_sources = {name: assets for name in ARENA_SOURCES}
    if generic_worker_imports:
        module_sources["WorkerImports"] = assets
    module_sources.update(
        {
            name: compatibility_assets
            for name in OPTIONAL_ARENA_SOURCES
            if (compatibility_assets / f"{name}.mjs").is_file()
        }
    )
    output.mkdir(parents=True)
    for name, module_assets in module_sources.items():
        script = (module_assets / f"{name}.mjs").read_text(encoding="utf-8")
        for dependency in (*ARENA_SOURCES, *OPTIONAL_ARENA_SOURCES):
            script = script.replace(f'"./{dependency}.mjs"', f'"./{dependency}.js"')
            script = script.replace(f"'./{dependency}.mjs'", f"'./{dependency}.js'")
        (output / f"{name}.js").write_text(script, encoding="utf-8")
    if generic_worker_imports:
        provider_options = {
            "namespaces": [PUBLIC_NAMESPACE, NAMESPACE],
            "helperNames": sorted(set(helper_names)),
            "maxSlots": 32768,
            "maxBytes": 192 * 1024 * 1024,
            "maxArenas": 4,
            "codeCache": {
                "dbName": "fex-wasm-code-cache",
                "maxEntries": 65536,
                "maxTotalBytes": 512 * 1024 * 1024,
            },
        }
        (output / "WorkerImportProvider.js").write_text(
            "import { createWorkerImportProvider as create, workerImportFunctions as publicFunctions } from \"./WorkerImports.js\";\n"
            f"export const workerImportFunctions = [...publicFunctions, ...publicFunctions.map((signature) => ({{ ...signature, module: {json.dumps(NAMESPACE)} }}))];\n"
            "export function createWorkerImportProvider(_options, emit) {\n"
            f"  return create({json.dumps(provider_options)}, emit);\n"
            "}\n",
            encoding="utf-8",
        )
        (output / "CodeCacheHost.js").write_text(
            code_cache_host_module_source(),
            encoding="utf-8",
        )
    notice_source = public_package / "THIRD_PARTY_NOTICES.md" if public_info else None
    notice_included = bool(notice_source and notice_source.is_file())
    if notice_included:
        shutil.copyfile(notice_source, output / "THIRD_PARTY_NOTICES.md")
    return {
        "codeArenaSource": "distro-package" if public_info else "private-compat-fallback",
        "codeArenaVersion": public_info["version"] if public_info else None,
        "codeArenaExports": list(PUBLIC_ARENA_EXPORTS),
        "genericWorkerImportProviders": bool(generic_worker_imports),
        "codeArenaThirdPartyNotices": notice_included,
    }


def ensure_dylink_extra_host_functions(source):
    dylink = source / "dylink_process.ts"
    dylink_text = dylink.read_text(encoding="utf-8")
    if "workerImportHostFunctions?" in dylink_text:
        worker = source / "worker.ts"
        worker_text = worker.read_text(encoding="utf-8")
        if "const extraHostFunctions = new Map" not in worker_text:
            replace_once(
                worker,
                "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {",
                "    const extraHostFunctions = new Map<string, ReadonlyMap<string, CallableFunction>>();\n"
                "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {",
            )
        worker_text = worker.read_text(encoding="utf-8")
        if "...(extraHostFunctions.size > 0 ? { extraHostFunctions } : {})," not in worker_text:
            replace_once(
                worker,
                "        userPoll:\n          poll2 && poll_thread ? { checkpoint, threadPointer: poll_thread.global } : undefined,",
                "        userPoll:\n          poll2 && poll_thread ? { checkpoint, threadPointer: poll_thread.global } : undefined,\n"
                "        ...(extraHostFunctions.size > 0 ? { extraHostFunctions } : {}),",
            )
        worker_text = worker.read_text(encoding="utf-8")
        if "let getDisplayForGpu:" not in worker_text:
            replace_once(
                worker,
                "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {",
                "    let getDisplayForGpu: (() => unknown) | undefined;\n"
                "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {",
            )
        return
    if "extraHostFunctions?" in dylink_text:
        return
    dylink.write_text(dylink_text, encoding="utf-8")
    replace_once(
        dylink,
        "type Options = {",
        """function mergeHostFunctions(
  userPoll: { checkpoint: () => number; threadPointer: WebAssembly.Global } | undefined,
  extraHostFunctions: ReadonlyMap<string, ReadonlyMap<string, CallableFunction>> | undefined,
): ReadonlyMap<string, ReadonlyMap<string, CallableFunction>> | undefined {
  if (!userPoll && (!extraHostFunctions || extraHostFunctions.size === 0)) return undefined;
  const merged = new Map<string, ReadonlyMap<string, CallableFunction>>();
  if (userPoll) {
    merged.set("linux_user_poll_v1", new Map([["checkpoint", userPoll.checkpoint]]));
    merged.set("linux_user_poll_v2", new Map([["checkpoint", userPoll.checkpoint]]));
  }
  if (extraHostFunctions) {
    for (const [mod, fns] of extraHostFunctions) {
      merged.set(mod, fns);
    }
  }
  return merged;
}

type Options = {""",
    )
    replace_once(
        dylink,
        "  userPoll?: { checkpoint: () => number; threadPointer: WebAssembly.Global };",
        """  userPoll?: { checkpoint: () => number; threadPointer: WebAssembly.Global };
  extraHostFunctions?: ReadonlyMap<string, ReadonlyMap<string, CallableFunction>>;""",
    )
    updated_dylink, count = re.subn(
        r"const hostFunctions = this\.#options\.userPoll\s*\?\s*"
        r"new Map<string,\s*ReadonlyMap<string,\s*CallableFunction>>\(\[\s*"
        r'\["linux_user_poll_v1",\s*new Map\(\[\["checkpoint",\s*this\.#options\.userPoll\.checkpoint\]\]\)\],\s*'
        r'\["linux_user_poll_v2",\s*new Map\(\[\["checkpoint",\s*this\.#options\.userPoll\.checkpoint\]\]\)\],\s*'
        r"\]\)\s*:\s*undefined;",
        "const hostFunctions = mergeHostFunctions(this.#options.userPoll, this.#options.extraHostFunctions);",
        dylink.read_text(encoding="utf-8"),
    )
    if count != 3:
        raise ValueError(f"dylink_process.ts: expected 3 hostFunctions blocks, found {count}")
    dylink.write_text(updated_dylink, encoding="utf-8")

    worker = source / "worker.ts"
    replace_once(
        worker,
        "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {",
        """    const extraHostFunctions = new Map<string, ReadonlyMap<string, CallableFunction>>();
    let getDisplayForGpu: (() => unknown) | undefined;
    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {""",
    )
    replace_once(
        worker,
        """        userPoll:
          poll2 && poll_thread ? { checkpoint, threadPointer: poll_thread.global } : undefined,""",
        """        userPoll:
          poll2 && poll_thread ? { checkpoint, threadPointer: poll_thread.global } : undefined,
        ...(extraHostFunctions.size > 0 ? { extraHostFunctions } : {}),""",
    )


def patch_display_kernel(source):
    ensure_dylink_extra_host_functions(source)
    wasm = source / "wasm.ts"
    anchor = '  "env\\0memory\\0memory",'
    allowed = "\n".join(rf'  "{DISP_NAMESPACE}\0{name}\0function",' for name in DISP_IMPORTS)
    replace_once(wasm, anchor, f"{anchor}\n{allowed}")

    typed = source / "user-functions.ts"
    anchor = "  const code = signatures.flatMap"
    replace_once(
        typed,
        anchor,
        f'''  if (address === "i64") {{
    signatures.push(
      ["{DISP_NAMESPACE}", "surface_create", [i, i, i, w, i], i],
      ["{DISP_NAMESPACE}", "surface_destroy", [i], i],
      ["{DISP_NAMESPACE}", "surface_present", [i, i, i, i, i, i], i],
      ["{DISP_NAMESPACE}", "poll_events", [i, w, i], i],
      ["{DISP_NAMESPACE}", "clipboard_set", [w, i], i],
      ["{DISP_NAMESPACE}", "clipboard_get", [w, i], i],
    );
  }}
{anchor}''',
    )
    anchor = "  if (!functions.length) return true;"
    replace_once(
        typed,
        anchor,
        f'''{anchor}
  if (address !== "i64" && functions.some((entry) => entry.module === "{DISP_NAMESPACE}"))
    return false;''',
    )

    worker = source / "worker.ts"
    anchor = 'import { user_function_imports_supported } from "./user-functions.ts";'
    replace_once(
        worker,
        anchor,
        anchor + '\nimport { createDisplayImports } from "./private-display/DisplayImports.js";',
    )
    anchor = '  | { type: "worker_exit" };'
    replace_once(
        worker,
        anchor,
        '''  | {
      type: "disp_surface_create";
      handle: number;
      width: number;
      height: number;
      format: number;
      strideBytes: number;
      sharedInputRing: SharedArrayBuffer | ArrayBuffer;
    }
  | { type: "disp_surface_destroy"; handle: number }
  | {
      type: "disp_surface_present";
      handle: number;
      x: number;
      y: number;
      width: number;
      height: number;
      flags: number;
      pixels: ArrayBuffer;
    }
  | {
      type: "display_init";
      sharedClipboardBuffer: SharedArrayBuffer | ArrayBuffer;
      sharedInputRing?: SharedArrayBuffer | ArrayBuffer;
    }
  | {
      type: "clipboard_set";
      text: string;
    }
  | { type: "worker_exit" };''',
    )
    anchor = (
        "const active_generated_code_retires = new Set<() => void>();"
        if "const active_generated_code_retires = new Set<() => void>();" in worker.read_text(encoding="utf-8")
        else "const active_worker_import_retirements = new Set<() => void>();"
    )
    replace_once(
        worker,
        anchor,
        """const active_display_retires = new Set<() => void>();
const retire_active_displays = () => {
  for (const retire of active_display_retires) {
    try {
      retire();
    } catch {}
  }
  active_display_retires.clear();
};
"""
        + anchor,
    )
    anchor = (
        "const stop_worker = () => {\n  try {\n    retire_active_generated_code();"
        if "retire_active_generated_code();" in worker.read_text(encoding="utf-8")
        else "const stop_worker = () => {\n  try {\n    retire_active_dynamic_worker();"
    )
    replace_once(worker, anchor, anchor + "\n    retire_active_displays();")
    anchor = (
        "      worker_exit() {\n        retire_active_generated_code();"
        if "retire_active_generated_code();" in worker.read_text(encoding="utf-8")
        else "      worker_exit() {\n        retire_active_dynamic_worker();"
    )
    replace_once(worker, anchor, anchor + "\n        retire_active_displays();")
    anchor = "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {"
    replace_once(
        worker,
        anchor,
        f'''    let displayBridge: ReturnType<typeof createDisplayImports> | undefined;
    const ensureDisplayBridge = () => {{
      if (!displayBridge) {{
        displayBridge = createDisplayImports({{
          memory: context.memory,
          onSurfaceCreate(ev) {{
            postMessage({{
              type: "disp_surface_create",
              handle: ev.handle,
              width: ev.width,
              height: ev.height,
              format: ev.format,
              strideBytes: ev.strideBytes,
              sharedInputRing: ev.sharedInputRing,
            }});
          }},
          onSurfaceDestroy(ev) {{
            postMessage({{ type: "disp_surface_destroy", handle: ev.handle }});
          }},
          onPresent(ev) {{
            const pixelBuffer = ev.pixels.buffer;
            let buffer: ArrayBuffer;
            if (
              pixelBuffer instanceof ArrayBuffer &&
              ev.pixels.byteOffset === 0 &&
              ev.pixels.byteLength === pixelBuffer.byteLength &&
              ev.pixels.byteLength > 0
            ) {{
              buffer = pixelBuffer;
            }} else {{
              const owned = new Uint8Array(ev.pixels.byteLength);
              owned.set(ev.pixels);
              buffer = owned.buffer;
            }}
            postMessage(
              {{
                type: "disp_surface_present",
                handle: ev.handle,
                x: ev.x,
                y: ev.y,
                width: ev.width,
                height: ev.height,
                flags: ev.flags,
                pixels: buffer,
              }},
              [buffer],
            );
          }},
          onClipboardSet(text) {{
            postMessage({{ type: "clipboard_set", text }});
          }},
        }});
        postMessage({{
          type: "display_init",
          sharedClipboardBuffer: displayBridge.sharedClipboardBuffer,
          sharedInputRing: displayBridge.sharedInputRing,
        }});
        active_display_retires.add(() => displayBridge?.retire());
      }}
      return displayBridge;
    }};
    getDisplayForGpu = () => ensureDisplayBridge();
    const displayImports = () => ensureDisplayBridge().imports.{DISP_NAMESPACE};
    extraHostFunctions.set(
      "{DISP_NAMESPACE}",
      new Map<string, CallableFunction>([
        [
          "surface_create",
          (w: number, h: number, fmt: number, ptr: bigint, stride: number) =>
            displayImports().surface_create(w, h, fmt, ptr, stride),
        ],
        ["surface_destroy", (handle: number) => displayImports().surface_destroy(handle)],
        [
          "surface_present",
          (handle: number, x: number, y: number, w: number, h: number, flags: number) =>
            displayImports().surface_present(handle, x, y, w, h, flags),
        ],
        [
          "poll_events",
          (handle: number, ringPtr: bigint, maxEvents: number) =>
            displayImports().poll_events(handle, ringPtr, maxEvents),
        ],
        [
          "clipboard_set",
          (utf8Ptr: bigint, utf8Len: number) =>
            displayImports().clipboard_set(utf8Ptr, utf8Len),
        ],
        [
          "clipboard_get",
          (outPtr: bigint, outCap: number) =>
            displayImports().clipboard_get(outPtr, outCap),
        ],
      ]),
    );
    ensureDisplayBridge();
{anchor}''',
    )
    anchor = "    created = new WebAssembly.Instance(context.module, {\n"
    replace_once(
        worker,
        anchor,
        f'''    const requestsDisplay = WebAssembly.Module.imports(context.module).some(
      (entry) => entry.module === "{DISP_NAMESPACE}",
    );
    if (requestsDisplay && context.address !== "i64")
      throw new Error("display bridge requires a wasm64 process");
{anchor}      ...(requestsDisplay ? {{
        {DISP_NAMESPACE}: {{
          surface_create: (w: number, h: number, fmt: number, ptr: bigint, stride: number) =>
            displayImports().surface_create(w, h, fmt, ptr, stride),
          surface_destroy: (handle: number) => displayImports().surface_destroy(handle),
          surface_present: (handle: number, x: number, y: number, w: number, h: number, flags: number) =>
            displayImports().surface_present(handle, x, y, w, h, flags),
          poll_events: (handle: number, ringPtr: bigint, maxEvents: number) =>
            displayImports().poll_events(handle, ringPtr, maxEvents),
          clipboard_set: (utf8Ptr: bigint, utf8Len: number) =>
            displayImports().clipboard_set(utf8Ptr, utf8Len),
          clipboard_get: (outPtr: bigint, outCap: number) =>
            displayImports().clipboard_get(outPtr, outCap),
        }},
      }} : {{}}),
''',
    )

    index = source / "index.ts"
    anchor = '            case "worker_exit": {'
    replace_once(
        index,
        anchor,
        '''            case "display_init":
            case "clipboard_set":
            case "disp_surface_create":
            case "disp_surface_destroy":
            case "disp_surface_present": {
              const sink = (globalThis as { __fexDisplaySink?: (msg: unknown) => void }).__fexDisplaySink;
              sink?.(message);
              break;
            }
'''
        + anchor,
    )


def stage_display(source, output):
    declarations = source / "private-display"
    declarations.mkdir()
    assets = PROJECT / "runtime" / "private-display"
    for name in DISP_SOURCES:
        decl = assets / f"{name}.d.ts"
        if decl.is_file():
            (declarations / f"{name}.d.ts").write_text(
                decl.read_text(encoding="utf-8"),
                encoding="utf-8",
            )
    output.mkdir(parents=True)
    for name in DISP_SOURCES:
        (output / f"{name}.js").write_text(
            (assets / f"{name}.js").read_text(encoding="utf-8"),
            encoding="utf-8",
        )


def patch_audio_kernel(source):
    ensure_dylink_extra_host_functions(source)
    wasm = source / "wasm.ts"
    anchor = '  "env\\0memory\\0memory",'
    allowed = "\n".join(rf'  "{AUDIO_NAMESPACE}\0{name}\0function",' for name in AUDIO_IMPORTS)
    replace_once(wasm, anchor, f"{anchor}\n{allowed}")

    typed = source / "user-functions.ts"
    anchor = "  const code = signatures.flatMap"
    replace_once(
        typed,
        anchor,
        f'''  if (address === "i64") {{
    signatures.push(
      ["{AUDIO_NAMESPACE}", "stream_open", [i, i, i, w, i], i],
      ["{AUDIO_NAMESPACE}", "stream_write_notify", [i, i], i],
      ["{AUDIO_NAMESPACE}", "stream_pause", [i, i], i],
      ["{AUDIO_NAMESPACE}", "stream_close", [i], i],
    );
  }}
{anchor}''',
    )
    anchor = "  if (!functions.length) return true;"
    replace_once(
        typed,
        anchor,
        f'''{anchor}
  if (address !== "i64" && functions.some((entry) => entry.module === "{AUDIO_NAMESPACE}"))
    return false;''',
    )

    worker = source / "worker.ts"
    anchor = 'import { user_function_imports_supported } from "./user-functions.ts";'
    replace_once(
        worker,
        anchor,
        anchor + '\nimport { createAudioImports } from "./private-audio/AudioImports.js";\nlet shared_audio_registry_sab: SharedArrayBuffer | null = null;',
    )
    anchor = '  | { type: "worker_exit" };'
    replace_once(
        worker,
        anchor,
        '''  | {
      type: "audio_pcm";
      handle: number;
      sampleRate: number;
      channels: number;
      samples: ArrayBuffer;
    }
  | { type: "audio_open"; handle: number; sampleRate: number; channels: number; format: number; stats?: unknown }
  | { type: "audio_pause"; handle: number; paused: boolean }
  | { type: "audio_close"; handle: number }
  | { type: "audio_error"; op: string; errno: number; reason: string }
  | { type: "audio_stats"; stats: unknown }
  | {
      type: "display_init";
      sharedClipboardBuffer: SharedArrayBuffer | ArrayBuffer;
      sharedInputRing?: SharedArrayBuffer | ArrayBuffer;
    }
  | {
      type: "clipboard_set";
      text: string;
    }
  | { type: "worker_exit" };''',
    )
    anchor = (
        "const active_generated_code_retires = new Set<() => void>();"
        if "const active_generated_code_retires = new Set<() => void>();" in worker.read_text(encoding="utf-8")
        else "const active_worker_import_retirements = new Set<() => void>();"
    )
    replace_once(
        worker,
        anchor,
        """const active_audio_retires = new Set<() => void>();
const retire_active_audios = () => {
  for (const retire of active_audio_retires) {
    try {
      retire();
    } catch {}
  }
  active_audio_retires.clear();
};
"""
        + anchor,
    )
    anchor = (
        "const stop_worker = () => {\n  try {\n    retire_active_generated_code();"
        if "retire_active_generated_code();" in worker.read_text(encoding="utf-8")
        else "const stop_worker = () => {\n  try {\n    retire_active_dynamic_worker();"
    )
    replace_once(worker, anchor, anchor + "\n    retire_active_audios();")
    anchor = (
        "      worker_exit() {\n        retire_active_generated_code();"
        if "retire_active_generated_code();" in worker.read_text(encoding="utf-8")
        else "      worker_exit() {\n        retire_active_dynamic_worker();"
    )
    replace_once(worker, anchor, anchor + "\n        retire_active_audios();")
    anchor = "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {"
    replace_once(
        worker,
        anchor,
        f'''    let audioBridge: ReturnType<typeof createAudioImports> | undefined;
    const ensureAudioBridge = () => {{
      if (!audioBridge) {{
        audioBridge = createAudioImports({{
          memory: context.memory,
          sharedRegistrySab: shared_audio_registry_sab,
          onPcmChunk(chunk) {{
            const owned = chunk.samples.slice();
            const buf = owned.buffer as ArrayBuffer;
            postMessage(
              {{
                type: "audio_pcm",
                handle: chunk.handle,
                sampleRate: chunk.sampleRate,
                channels: chunk.channels,
                samples: buf,
              }},
              [buf],
            );
          }},
          onStreamOpen(ev) {{
            postMessage({{
              type: "audio_open",
              handle: ev.handle,
              sampleRate: ev.sampleRate,
              channels: ev.channels,
              format: ev.format,
              stats: audioBridge?.getStats?.(),
            }});
          }},
          onStreamPause(ev) {{
            postMessage({{ type: "audio_pause", handle: ev.handle, paused: ev.paused }});
          }},
          onStreamClose(ev) {{
            postMessage({{ type: "audio_close", handle: ev.handle }});
          }},
          onError(ev) {{
            postMessage({{ type: "audio_error", op: ev.op, errno: ev.errno, reason: ev.reason }});
          }},
        }});
        active_audio_retires.add(() => {{
          if (audioBridge) {{
            try {{
              postMessage({{ type: "audio_stats", stats: audioBridge.getStats() }});
            }} catch {{}}
            audioBridge.retire();
          }}
        }});
      }}
      return audioBridge;
    }};
    const audioImports = () => ensureAudioBridge().imports.{AUDIO_NAMESPACE};
    extraHostFunctions.set(
      "{AUDIO_NAMESPACE}",
      new Map<string, CallableFunction>([
        [
          "stream_open",
          (rate: number, ch: number, fmt: number, ringPtr: bigint, capBytes: number) =>
            audioImports().stream_open(rate, ch, fmt, ringPtr, capBytes),
        ],
        [
          "stream_write_notify",
          (handle: number, bytesWritten: number) =>
            audioImports().stream_write_notify(handle, bytesWritten),
        ],
        [
          "stream_pause",
          (handle: number, paused: number) => audioImports().stream_pause(handle, paused),
        ],
        ["stream_close", (handle: number) => audioImports().stream_close(handle)],
      ]),
    );
{anchor}''',
    )
    anchor = "    created = new WebAssembly.Instance(context.module, {\n"
    replace_once(
        worker,
        anchor,
        f'''    const requestsAudio = WebAssembly.Module.imports(context.module).some(
      (entry) => entry.module === "{AUDIO_NAMESPACE}",
    );
    if (requestsAudio && context.address !== "i64")
      throw new Error("audio bridge requires a wasm64 process");
{anchor}      ...(requestsAudio ? {{
        {AUDIO_NAMESPACE}: {{
          stream_open: (rate: number, ch: number, fmt: number, ringPtr: bigint, capBytes: number) =>
            audioImports().stream_open(rate, ch, fmt, ringPtr, capBytes),
          stream_write_notify: (handle: number, bytesWritten: number) =>
            audioImports().stream_write_notify(handle, bytesWritten),
          stream_pause: (handle: number, paused: number) =>
            audioImports().stream_pause(handle, paused),
          stream_close: (handle: number) => audioImports().stream_close(handle),
        }},
      }} : {{}}),
''',
    )

    index = source / "index.ts"
    anchor = '            case "worker_exit": {'
    replace_once(
        index,
        anchor,
        '''            case "audio_open":
            case "audio_pcm":
            case "audio_pause":
            case "audio_close":
            case "audio_error":
            case "audio_stats": {
              const sink = (globalThis as { __fexAudioSink?: (msg: unknown) => void }).__fexAudioSink;
              sink?.(message);
              break;
            }
'''
        + anchor,
    )


def stage_audio(source, output):
    declarations = source / "private-audio"
    declarations.mkdir()
    assets = PROJECT / "runtime" / "private-audio"
    for name in AUDIO_SOURCES:
        decl = assets / f"{name}.d.ts"
        if decl.is_file():
            (declarations / f"{name}.d.ts").write_text(
                decl.read_text(encoding="utf-8"),
                encoding="utf-8",
            )
    output.mkdir(parents=True)
    for name in AUDIO_SOURCES:
        (output / f"{name}.js").write_text(
            (assets / f"{name}.js").read_text(encoding="utf-8"),
            encoding="utf-8",
        )


def patch_gpu_kernel(source):
    ensure_dylink_extra_host_functions(source)
    wasm = source / "wasm.ts"
    anchor = '  "env\\0memory\\0memory",'
    allowed = "\n".join(rf'  "{GPU_NAMESPACE}\0{name}\0function",' for name in GPU_IMPORTS)
    replace_once(wasm, anchor, f"{anchor}\n{allowed}")

    typed = source / "user-functions.ts"
    anchor = "  const code = signatures.flatMap"
    replace_once(
        typed,
        anchor,
        f'''  if (address === "i64") {{
    signatures.push(
      ["{GPU_NAMESPACE}", "context_create", [i, w, i, w, i], i],
      ["{GPU_NAMESPACE}", "context_destroy", [i], i],
      ["{GPU_NAMESPACE}", "submit", [i, i, i], i],
      ["{GPU_NAMESPACE}", "buffer_readback", [i, i, w, w, i], i],
    );
  }}
{anchor}''',
    )
    anchor = "  if (!functions.length) return true;"
    replace_once(
        typed,
        anchor,
        f'''{anchor}
  if (address !== "i64" && functions.some((entry) => entry.module === "{GPU_NAMESPACE}"))
    return false;''',
    )

    worker = source / "worker.ts"
    anchor = 'import { user_function_imports_supported } from "./user-functions.ts";'
    replace_once(
        worker,
        anchor,
        anchor
        + '''
import { createGpuImports } from "./private-gpu/GpuImports.js";''',
    )
    anchor = '  | { type: "worker_exit" };'
    replace_once(
        worker,
        anchor,
        '''  | { type: "gpu_rpc_attach"; port: MessagePort }
  | { type: "gpu_backend_info"; backend: string; detail: string; shaderCompiler?: string; wgslCache?: string; wgslCacheEntries?: number; sharedInputRing?: SharedArrayBuffer | ArrayBuffer }
  | { type: "gpu_error"; count: number; message: string }
  | { type: "gpu_trace"; line: string }
  | { type: "wgsl_cache_put"; hash: string; wgsl: string }
  | {
      type: "gpu_frame_bitmap";
      bitmap: ImageBitmap;
      backend: string;
      detail: string;
      width: number;
      height: number;
    }
  | {
      type: "display_init";
      sharedClipboardBuffer: SharedArrayBuffer | ArrayBuffer;
      sharedInputRing?: SharedArrayBuffer | ArrayBuffer;
    }
  | {
      type: "clipboard_set";
      text: string;
    }
  | { type: "worker_exit" };''',
    )
    anchor = (
        "const active_generated_code_retires = new Set<() => void>();"
        if "const active_generated_code_retires = new Set<() => void>();" in worker.read_text(encoding="utf-8")
        else "const active_worker_import_retirements = new Set<() => void>();"
    )
    replace_once(
        worker,
        anchor,
        """const active_gpu_retires = new Set<() => void>();
const retire_active_gpus = () => {
  for (const retire of active_gpu_retires) {
    try {
      retire();
    } catch {}
  }
  active_gpu_retires.clear();
};
"""
        + anchor,
    )
    anchor = (
        "const stop_worker = () => {\n  try {\n    retire_active_generated_code();"
        if "retire_active_generated_code();" in worker.read_text(encoding="utf-8")
        else "const stop_worker = () => {\n  try {\n    retire_active_dynamic_worker();"
    )
    replace_once(worker, anchor, anchor + "\n    retire_active_gpus();")
    anchor = (
        "      worker_exit() {\n        retire_active_generated_code();"
        if "retire_active_generated_code();" in worker.read_text(encoding="utf-8")
        else "      worker_exit() {\n        retire_active_dynamic_worker();"
    )
    replace_once(worker, anchor, anchor + "\n        retire_active_gpus();")
    anchor = "    const create_dynamic_process = (replay?: DylinkWorkerSnapshot) => {"
    replace_once(
        worker,
        anchor,
        f'''    let gpuRpcImports: ReturnType<typeof createGpuImports>["imports"]["{GPU_NAMESPACE}"] | undefined;
    const gpuImports = () => {{
      if (!gpuRpcImports) {{
        const canUseRpc =
          typeof MessageChannel === "function" &&
          typeof SharedArrayBuffer === "function" &&
          typeof Atomics?.wait === "function" &&
          typeof (globalThis as {{ process?: {{ getBuiltinModule?: unknown }} }}).process?.getBuiltinModule !== "function";
        if (canUseRpc) {{
          const ch = new MessageChannel();
          const ctrlSab = new SharedArrayBuffer(16);
          const ctrlI32 = new Int32Array(ctrlSab);
          const GPU_CTRL_INFLIGHT_IDX = 2;
          const GPU_MAX_INFLIGHT_ASYNC_SUBMITS = 4;
          const localCtxMap = new Map<number, number>();
          let capturedAsyncCommands: Array<Record<string, unknown>> | null = null;
          const takeCapturedAsyncCommands = () => capturedAsyncCommands;
          const captureBridge = createGpuImports({{
            memory: context.memory,
            backend: {{
              kind: "capture",
              detail: "async-submit-capture",
              createContext() {{}},
              destroyContext() {{}},
              executeBatch(_ctx: unknown, commands: Array<Record<string, unknown>>) {{
                capturedAsyncCommands = commands;
              }},
            }},
          }});
          postMessage({{ type: "gpu_rpc_attach", port: ch.port2 }}, [ch.port2]);
          const callGpuRpc = (req: Record<string, unknown>): number => {{
            Atomics.store(ctrlI32, 0, 0);
            ch.port1.postMessage({{ ...req, ctrl: ctrlSab }});
            for (let attempt = 0; attempt < 2; attempt++) {{
              if (Atomics.load(ctrlI32, 0) !== 0) break;
              Atomics.wait(ctrlI32, 0, 0, 30000);
            }}
            if (Atomics.load(ctrlI32, 0) === 0) return -110;
            return Atomics.load(ctrlI32, 1);
          }};
          active_gpu_retires.add(() => {{
            localCtxMap.clear();
            captureBridge.retire();
            try {{
              ch.port1.close();
            }} catch {{}}
          }});
          gpuRpcImports = {{
            context_create: (
              dispHandle: number,
              cmdRingPtr: bigint,
              cmdRingBytes: number,
              stagingPtr: bigint,
              stagingBytes: number,
            ) => {{
              const rc = callGpuRpc({{
                op: "context_create",
                memory: context.memory,
                dispHandle,
                cmdRingPtr,
                cmdRingBytes,
                stagingPtr,
                stagingBytes,
              }});
              if (rc > 0) {{
                const localHandle = captureBridge.imports.{GPU_NAMESPACE}.context_create(
                  dispHandle,
                  cmdRingPtr,
                  cmdRingBytes,
                  stagingPtr,
                  stagingBytes,
                );
                if (localHandle > 0) {{
                  localCtxMap.set(rc, localHandle);
                }}
              }}
              return rc;
            }},
            context_destroy: (ctxHandle: number) => {{
              const localHandle = localCtxMap.get(ctxHandle);
              if (localHandle !== undefined) {{
                localCtxMap.delete(ctxHandle);
                captureBridge.imports.{GPU_NAMESPACE}.context_destroy(localHandle);
              }}
              return callGpuRpc({{ op: "context_destroy", ctxHandle }});
            }},
            submit: (ctxHandle: number, writeOffset: number, flags: number) => {{
              if ((flags >>> 0) === 0) {{
                const localHandle = localCtxMap.get(ctxHandle);
                if (localHandle !== undefined) {{
                  capturedAsyncCommands = null;
                  const localRc = captureBridge.imports.{GPU_NAMESPACE}.submit(localHandle, writeOffset, 0);
                  if (localRc !== 0) return localRc;
                  const commands = takeCapturedAsyncCommands();
                  capturedAsyncCommands = null;
                  if (!commands || commands.length === 0) return 0;
                  let inflight = Atomics.load(ctrlI32, GPU_CTRL_INFLIGHT_IDX);
                  while (inflight >= GPU_MAX_INFLIGHT_ASYNC_SUBMITS) {{
                    Atomics.wait(ctrlI32, GPU_CTRL_INFLIGHT_IDX, inflight, 30000);
                    inflight = Atomics.load(ctrlI32, GPU_CTRL_INFLIGHT_IDX);
                  }}
                  Atomics.add(ctrlI32, GPU_CTRL_INFLIGHT_IDX, 1);
                  ch.port1.postMessage({{
                    op: "submit",
                    asyncSubmit: true,
                    ctxHandle,
                    writeOffset,
                    flags: 0,
                    commands,
                    ctrl: ctrlSab,
                  }});
                  return 0;
                }}
              }}
              return callGpuRpc({{ op: "submit", ctxHandle, writeOffset, flags }});
            }},
            buffer_readback: (
              ctxHandle: number,
              bufferId: number,
              offset: bigint,
              dstPtr: bigint,
              sizeBytes: number,
            ) =>
              callGpuRpc({{
                op: "buffer_readback",
                ctxHandle,
                bufferId,
                offset,
                dstPtr,
                size: sizeBytes,
                memory: context.memory,
              }}),
          }};
        }} else {{
          const gpuBridge = createGpuImports({{
            memory: context.memory,
            display: getDisplayForGpu?.(),
            detail: "headless-software-rasterizer",
          }});
          const dispForInput = getDisplayForGpu?.() as {{ sharedInputRing?: SharedArrayBuffer | ArrayBuffer }} | undefined;
          postMessage({{
            type: "gpu_backend_info",
            backend: gpuBridge.backendInfo.kind,
            detail: gpuBridge.backendInfo.detail,
            shaderCompiler: gpuBridge.backendInfo.shaderCompiler,
            sharedInputRing: dispForInput?.sharedInputRing,
          }});
          active_gpu_retires.add(() => gpuBridge?.retire());
          gpuRpcImports = gpuBridge.imports.{GPU_NAMESPACE};
        }}
      }}
      return gpuRpcImports;
    }};
    extraHostFunctions.set(
      "{GPU_NAMESPACE}",
      new Map<string, CallableFunction>([
        [
          "context_create",
          (
            dispHandle: number,
            cmdRingPtr: bigint,
            cmdRingBytes: number,
            stagingPtr: bigint,
            stagingBytes: number,
          ) => gpuImports().context_create(dispHandle, cmdRingPtr, cmdRingBytes, stagingPtr, stagingBytes),
        ],
        ["context_destroy", (ctxHandle: number) => gpuImports().context_destroy(ctxHandle)],
        [
          "submit",
          (ctxHandle: number, writeOffset: number, flags: number) =>
            gpuImports().submit(ctxHandle, writeOffset, flags),
        ],
        [
          "buffer_readback",
          (
            ctxHandle: number,
            bufferId: number,
            offset: bigint,
            dstPtr: bigint,
            sizeBytes: number,
          ) => gpuImports().buffer_readback(ctxHandle, bufferId, offset, dstPtr, sizeBytes),
        ],
      ]),
    );
{anchor}''',
    )
    anchor = "    created = new WebAssembly.Instance(context.module, {\n"
    replace_once(
        worker,
        anchor,
        f'''    const requestsGpu = WebAssembly.Module.imports(context.module).some(
      (entry) => entry.module === "{GPU_NAMESPACE}",
    );
    if (requestsGpu && context.address !== "i64")
      throw new Error("gpu bridge requires a wasm64 process");
{anchor}      ...(requestsGpu ? {{
        {GPU_NAMESPACE}: {{
          context_create: (
            dispHandle: number,
            cmdRingPtr: bigint,
            cmdRingBytes: number,
            stagingPtr: bigint,
            stagingBytes: number,
          ) => gpuImports().context_create(dispHandle, cmdRingPtr, cmdRingBytes, stagingPtr, stagingBytes),
          context_destroy: (ctxHandle: number) => gpuImports().context_destroy(ctxHandle),
          submit: (ctxHandle: number, writeOffset: number, flags: number) =>
            gpuImports().submit(ctxHandle, writeOffset, flags),
          buffer_readback: (
            ctxHandle: number,
            bufferId: number,
            offset: bigint,
            dstPtr: bigint,
            sizeBytes: number,
          ) => gpuImports().buffer_readback(ctxHandle, bufferId, offset, dstPtr, sizeBytes),
        }},
      }} : {{}}),
''',
    )
    index = source / "index.ts"
    idx_import_anchor = 'import { type DeviceTreeNode, generate_devicetree, section_properties } from "./devicetree.ts";'
    replace_once(
        index,
        idx_import_anchor,
        idx_import_anchor
        + '''
import { createIndexedDbWgslCache } from "./private-gpu/NagaSpirvBridge.js";

const mainWgslCache = createIndexedDbWgslCache("fex-wgsl-cache-v1");''',
    )
    replace_once(
        index,
        "  const workers = new Set<WorkerHandle>();",
        '''  const workers = new Set<WorkerHandle>();
  let gpuServiceWorker: Worker | null = null;
  if (
    typeof Worker === "function" &&
    typeof MessageChannel === "function" &&
    typeof SharedArrayBuffer === "function" &&
    typeof (globalThis as { process?: { getBuiltinModule?: unknown } }).process?.getBuiltinModule !== "function"
  ) {
    const gpuTraceEnabled = Boolean((globalThis as { __fexGpuTrace?: unknown }).__fexGpuTrace);
    const gpuWorkerUrl = new URL("./private-gpu/GpuServiceWorker.js", import.meta.url);
    if (gpuTraceEnabled) {
      gpuWorkerUrl.searchParams.set("gpuTrace", "1");
    }
    gpuServiceWorker = new Worker(gpuWorkerUrl, {
      type: "module",
      name: "fex-gpu-service",
    });
    try {
      gpuServiceWorker.postMessage({ type: "init", gpuTrace: gpuTraceEnabled });
    } catch {}
    gpuServiceWorker.onmessage = ({ data: message }) => {
      if (!message || typeof message !== "object") return;
      if (message.type === "wgsl_cache_put") {
        void mainWgslCache.set(message.hash, message.wgsl);
      } else if (
        message.type === "gpu_backend_info" ||
        message.type === "gpu_frame_bitmap" ||
        message.type === "gpu_error" ||
        message.type === "gpu_trace"
      ) {
        const sink = (globalThis as { __fexDisplaySink?: (msg: unknown) => void }).__fexDisplaySink;
        sink?.(message);
      }
    };
  }''',
    )
    replace_once(
        index,
        "      try {\n        await terminate_workers(workers);\n        remote_memory?.close();",
        '''      try {
        await terminate_workers(workers);
        if (gpuServiceWorker) {
          gpuServiceWorker.onmessage = null;
          try {
            gpuServiceWorker.postMessage({ type: "shutdown" });
          } catch {}
          try {
            gpuServiceWorker.terminate();
          } catch {}
          gpuServiceWorker = null;
        }
        void mainWgslCache.close().catch(() => {});
        remote_memory?.close();''',
    )
    anchor = '            case "worker_exit": {'
    replace_once(
        index,
        anchor,
        '''            case "gpu_rpc_attach": {
              if (!closed && gpuServiceWorker && message.port) {
                gpuServiceWorker.postMessage({ type: "attach_client", port: message.port }, [message.port]);
              } else {
                try {
                  message.port?.close?.();
                } catch {}
              }
              break;
            }
            case "wgsl_cache_put": {
              void mainWgslCache.set(message.hash, message.wgsl);
              break;
            }
            case "gpu_backend_info":
            case "gpu_frame_bitmap":
            case "gpu_error":
            case "gpu_trace": {
              const sink = (globalThis as { __fexDisplaySink?: (msg: unknown) => void }).__fexDisplaySink;
              sink?.(message);
              break;
            }
'''
        + anchor,
    )


def stage_gpu(source, output):
    declarations = source / "private-gpu"
    declarations.mkdir()
    assets = PROJECT / "runtime" / "private-gpu"
    for name in GPU_SOURCES:
        decl = assets / f"{name}.d.ts"
        if decl.is_file():
            (declarations / f"{name}.d.ts").write_text(decl.read_text(encoding="utf-8"), encoding="utf-8")
    output.mkdir(parents=True)
    for name in GPU_SOURCES:
        (output / f"{name}.js").write_text((assets / f"{name}.js").read_text(encoding="utf-8"), encoding="utf-8")


def render_arena_module(name):
    assets = PROJECT / "Source" / "Interface" / "Utils"
    script = (assets / f"{name}.mjs").read_text(encoding="utf-8")
    for dependency in (*ARENA_SOURCES, *OPTIONAL_ARENA_SOURCES):
        script = script.replace(f'"./{dependency}.mjs"', f'"./{dependency}.js"')
        script = script.replace(f"'./{dependency}.mjs'", f"'./{dependency}.js'")
    return script


def runtime_arena_modules(code_arena_dir, manifest):
    names = active_arena_sources()
    if manifest.get("genericWorkerImportProviders"):
        names.extend(("WorkerImports", "WorkerImportProvider"))
    if manifest.get("codeArenaSource") != "distro-package":
        modules = {name: render_arena_module(name) for name in names}
        if manifest.get("genericWorkerImportProviders"):
            modules["CodeCacheHost"] = code_cache_host_module_source()
        return modules

    modules = {}
    for name in names:
        staged = code_arena_dir / f"{name}.js"
        if staged.is_file():
            modules[name] = staged.read_text(encoding="utf-8")
        elif name in ARENA_SOURCES:
            raise ValueError(f"runtime is missing staged public code-arena module: {staged}")
        else:
            modules[name] = render_arena_module(name)
    if manifest.get("genericWorkerImportProviders"):
        modules["CodeCacheHost"] = code_cache_host_module_source()
    return modules


def patch_compiled_worker_arena_js(worker_text, arena_import_check):
    patched = worker_text
    import_anchor = 'import { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";'
    if import_anchor not in patched:
        raise ValueError("worker.js missing createGeneratedCodeImports import anchor")
    if "createPersistentCodeCache" not in patched:
        patched = patched.replace(
            import_anchor,
            import_anchor
            + '\nimport { createPersistentCodeCache } from "./private-code-arena/PersistentCodeCache.js";',
            1,
        )

    retire_anchor = "const active_generated_code_retires = new Set();"
    if retire_anchor not in patched:
        raise ValueError("worker.js missing active_generated_code_retires anchor")
    if "get_shared_code_cache" not in patched:
        patched = patched.replace(
            retire_anchor,
            """const active_generated_code_retires = new Set();
let shared_code_cache;
const shared_compiled_modules = new Set();
let shared_module_share_queue = [];
let shared_module_share_timer;
const flush_shared_compiled_modules = () => {
    if (shared_module_share_timer !== undefined) {
        clearTimeout(shared_module_share_timer);
        shared_module_share_timer = undefined;
    }
    if (shared_module_share_queue.length === 0)
        return;
    const modules = shared_module_share_queue;
    shared_module_share_queue = [];
    try {
        if (typeof postMessage === "function") {
            postMessage({ type: "code_cache_module_share", dbName: "fex-wasm-code-cache", modules });
        }
    }
    catch { }
};
const get_shared_code_cache = () => {
    if (!shared_code_cache) {
        try {
            shared_code_cache = createPersistentCodeCache({
                dbName: "fex-wasm-code-cache",
                maxEntries: 65536,
                maxTotalBytes: 512 * 1024 * 1024,
                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? (info) => new Promise((resolve) => {
                        let ch = null;
                        let timer;
                        let settled = false;
                        const finish = (rows) => {
                            if (settled)
                                return;
                            settled = true;
                            if (timer !== undefined)
                                clearTimeout(timer);
                            try {
                                if (ch) {
                                    ch.port1.onmessage = null;
                                    ch.port1.close();
                                }
                            }
                            catch { }
                            resolve(rows);
                        };
                        try {
                            ch = new MessageChannel();
                            timer = setTimeout(() => finish(null), 30000);
                            ch.port1.onmessage = (ev) => {
                                const d = ev?.data;
                                const compiledModules = d?.compiledModules ?? null;
                                if (d?.sharedBuffer) {
                                    finish({ sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows, compiledModules });
                                }
                                else if (Array.isArray(d?.rows)) {
                                    finish(compiledModules ? { rows: d.rows, compiledModules } : d.rows);
                                }
                                else {
                                    finish(compiledModules ? { compiledModules } : null);
                                }
                            };
                            postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, rehydrate: Boolean(info?.rehydrate), knownCount: Number.isFinite(info?.hydratedEntries) ? info.hydratedEntries : 0, port: ch.port2 }, [ch.port2]);
                        }
                        catch {
                            finish(null);
                        }
                    })
                    : null,
                onPersist: (batch) => {
                    try {
                        if (typeof postMessage === "function") {
                            const transfer = [];
                            const seenBuf = new Set();
                            const ops = batch?.ops;
                            if (Array.isArray(ops)) {
                                for (let i = 0; i < ops.length; i++) {
                                    const b = ops[i]?.bytes;
                                    if (b && b.buffer instanceof ArrayBuffer && !seenBuf.has(b.buffer)) {
                                        seenBuf.add(b.buffer);
                                        transfer.push(b.buffer);
                                    }
                                }
                            }
                            postMessage({ type: "code_cache_put", batch }, transfer);
                        }
                    }
                    catch { }
                },
                onModuleCompiled: (hash, module) => {
                    try {
                        if (!hash || !module || shared_compiled_modules.has(hash))
                            return;
                        if (shared_compiled_modules.size >= 6144) {
                            const oldest = shared_compiled_modules.values().next().value;
                            if (oldest !== undefined)
                                shared_compiled_modules.delete(oldest);
                        }
                        shared_compiled_modules.add(hash);
                        shared_module_share_queue.push([hash, module]);
                        if (shared_module_share_queue.length >= 64) {
                            flush_shared_compiled_modules();
                        }
                        else if (shared_module_share_timer === undefined && typeof setTimeout === "function") {
                            shared_module_share_timer = setTimeout(flush_shared_compiled_modules, 32);
                            shared_module_share_timer?.unref?.();
                        }
                    }
                    catch { }
                },
            });
        }
        catch {
            return null;
        }
    }
    return shared_code_cache;
};
// Eagerly start IndexedDB hydration while the kernel boots so Round 1/2 lookups hit immediately.
void get_shared_code_cache();""",
            1,
        )
    if "emit_code_cache_stats" not in patched:
        patched = patched.replace(
            "void get_shared_code_cache();",
            """void get_shared_code_cache();
let code_cache_publish_count = 0;
let code_cache_total_publish_ms = 0;
const emit_code_cache_stats = (cache) => {
    if (!cache)
        return;
    try {
        if (typeof postMessage === "function") {
            const st = cache.getStats();
            const stats = st && typeof st === "object"
                ? {
                    ...st,
                    totalPublishMs: st.totalPublishMs ?? code_cache_total_publish_ms,
                    totalHashMs: st.totalHashMs ?? 0,
                    totalInstantiateMs: st.totalInstantiateMs ?? 0,
                    rehydrateAttempts: st.rehydrateAttempts ?? 0,
                    rehydrateHits: st.rehydrateHits ?? 0,
                }
                : st;
            postMessage({ type: "code_cache_stats", stats });
        }
    }
    catch { }
};""",
            1,
        )
    elif "code_cache_total_publish_ms" not in patched and "let code_cache_publish_count = 0;" in patched:
        patched = patched.replace(
            "let code_cache_publish_count = 0;",
            "let code_cache_publish_count = 0;\nlet code_cache_total_publish_ms = 0;",
            1,
        )
        patched = patched.replace(
            'postMessage({ type: "code_cache_stats", stats: cache.getStats() });',
            """const st = cache.getStats();
            const stats = st && typeof st === "object"
                ? {
                    ...st,
                    totalPublishMs: st.totalPublishMs ?? code_cache_total_publish_ms,
                    totalHashMs: st.totalHashMs ?? 0,
                    totalInstantiateMs: st.totalInstantiateMs ?? 0,
                    rehydrateAttempts: st.rehydrateAttempts ?? 0,
                    rehydrateHits: st.rehydrateHits ?? 0,
                }
                : st;
            postMessage({ type: "code_cache_stats", stats });""",
            1,
        )
    elif "rehydrateAttempts" not in patched and "totalInstantiateMs: st.totalInstantiateMs ?? 0," in patched:
        patched = patched.replace(
            "totalInstantiateMs: st.totalInstantiateMs ?? 0,",
            "totalInstantiateMs: st.totalInstantiateMs ?? 0,\n                    rehydrateAttempts: st.rehydrateAttempts ?? 0,\n                    rehydrateHits: st.rehydrateHits ?? 0,",
            1,
        )
    if "maybe_rehydrate_shared_code_cache" not in patched and "void get_shared_code_cache();" in patched:
        patched = patched.replace(
            "void get_shared_code_cache();",
            """void get_shared_code_cache();
let code_cache_rehydrated_once = false;
const maybe_rehydrate_shared_code_cache = (cache) => {
    if (code_cache_rehydrated_once || !cache || typeof cache.hydrateIncremental !== "function" || typeof postMessage !== "function" || typeof MessageChannel !== "function")
        return;
    const st = cache.getStats?.();
    const hd = st?.hydrateDebug;
    if (!hd || (hd.sharedBufferBytes > 0 && hd.skipReason !== "all_early_keys" && (hd.rowCount || 0) >= 1024 && (hd.modCount || 0) >= 1024))
        return;
    code_cache_rehydrated_once = true;
    const hasPacked = hd.sharedBufferBytes > 0 && hd.skipReason !== "all_early_keys" && (hd.rowCount || 0) >= 1024;
    try {
        const ch = new MessageChannel();
        let settled = false;
        const cleanup = () => {
            if (settled)
                return;
            settled = true;
            try {
                ch.port1.onmessage = null;
                ch.port1.close();
            }
            catch { }
        };
        const timer = setTimeout(cleanup, 35000);
        ch.port1.onmessage = (ev) => {
            clearTimeout(timer);
            cleanup();
            const d = ev?.data;
            if (!d || shared_code_cache !== cache)
                return;
            try {
                cache.hydrateIncremental({
                    sharedBuffer: hasPacked ? null : (d.sharedBuffer ?? null),
                    count: hasPacked ? undefined : d.count,
                    deltaRows: Array.isArray(d.deltaRows) ? d.deltaRows : null,
                    compiledModules: d.compiledModules ?? null,
                });
            }
            catch { }
        };
        postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, rehydrate: true, knownCount: Number.isFinite(st?.hydratedEntries) ? st.hydratedEntries : 0, port: ch.port2 }, [ch.port2]);
    }
    catch { }
};""",
            1,
        )
    elif "(hd.modCount || 0) >= 1024" not in patched and 'if (!hd || (hd.sharedBufferBytes > 0 && hd.skipReason !== "all_early_keys" && (hd.rowCount || 0) >= 1024))' in patched:
        patched = patched.replace(
            'if (!hd || (hd.sharedBufferBytes > 0 && hd.skipReason !== "all_early_keys" && (hd.rowCount || 0) >= 1024))',
            'if (!hd || (hd.sharedBufferBytes > 0 && hd.skipReason !== "all_early_keys" && (hd.rowCount || 0) >= 1024 && (hd.modCount || 0) >= 1024))',
            1,
        )
    if "maybe_rehydrate_shared_code_cache" in patched:
        if "const timer = setTimeout(cleanup, 10000);" in patched:
            patched = patched.replace(
                "const timer = setTimeout(cleanup, 10000);",
                "const timer = setTimeout(cleanup, 35000);",
                1,
            )
        old_rehydrate_post = '        postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, port: ch.port2 }, [ch.port2]);'
        new_rehydrate_post = '        postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, rehydrate: true, knownCount: Number.isFinite(st?.hydratedEntries) ? st.hydratedEntries : 0, port: ch.port2 }, [ch.port2]);'
        if old_rehydrate_post in patched and "rehydrate: true, knownCount: Number.isFinite(st?.hydratedEntries)" not in patched:
            patched = patched.replace(old_rehydrate_post, new_rehydrate_post, 1)

    retire_clear_anchor = "    active_generated_code_retires.clear();\n};"
    if retire_clear_anchor in patched and "shared_code_cache = undefined;" not in patched:
        patched = patched.replace(
            retire_clear_anchor,
            """    active_generated_code_retires.clear();
    flush_shared_compiled_modules();
    shared_compiled_modules.clear();
    code_cache_rehydrated_once = false;
    code_cache_publish_count = 0;
    code_cache_total_publish_ms = 0;
    if (shared_code_cache) {
        const cache = shared_code_cache;
        shared_code_cache = undefined;
        cache.flushSync?.();
        emit_code_cache_stats(cache);
        void cache.close().catch(() => { });
    }
};""",
            1,
        )
    if "code_cache_rehydrated_once = false;" not in patched and "    shared_compiled_modules.clear();" in patched:
        patched = patched.replace(
            "    shared_compiled_modules.clear();",
            "    shared_compiled_modules.clear();\n    code_cache_rehydrated_once = false;\n    code_cache_publish_count = 0;",
            1,
        )
    retire_emit_anchor = "        shared_code_cache = undefined;\n        emit_code_cache_stats(cache);"
    if retire_emit_anchor in patched and "flushSync" not in patched:
        patched = patched.replace(
            retire_emit_anchor,
            "        shared_code_cache = undefined;\n        cache.flushSync?.();\n        emit_code_cache_stats(cache);",
            1,
        )

    create_anchor = """                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 16384,
                    maxBytes: 128 * 1024 * 1024,
                    maxArenas: 4,
                });"""
    if "codeCache: get_shared_code_cache()" not in patched:
        if create_anchor not in patched:
            raise ValueError("worker.js missing createGeneratedCodeImports({...}) anchor")
        patched = patched.replace(
            create_anchor,
            """                generatedCode = createGeneratedCodeImports({
                    memory: context.memory,
                    helpers,
                    maxSlots: 32768,
                    maxBytes: 192 * 1024 * 1024,
                    maxArenas: 4,
                    codeCache: get_shared_code_cache(),
                });""",
            1,
        )
    if "maxSlots: 16384," in patched:
        patched = patched.replace("maxSlots: 16384,", "maxSlots: 32768,", 1)
    if "maxBytes: 128 * 1024 * 1024," in patched:
        patched = patched.replace("maxBytes: 128 * 1024 * 1024,", "maxBytes: 192 * 1024 * 1024,", 1)

    if "onPublishError" not in patched:
        publish_err_anchor = """                    codeCache: get_shared_code_cache(),
                });"""
        if publish_err_anchor in patched:
            patched = patched.replace(
                publish_err_anchor,
                """                    codeCache: get_shared_code_cache(),
                    onPublishError: (() => {
                        let logged = 0;
                        return (err, info) => {
                            if (logged < 10) {
                                logged++;
                                console.error("[fex-code-arena] publish failed:", err?.name || "Error", err?.message || String(err), info);
                            }
                        };
                    })(),
                });""",
                1,
            )

    for old_entries in ("maxEntries: 2048,", "maxEntries: 16384,", "maxEntries: 24576,", "maxEntries: 32768,", "maxEntries: 40960,"):
        if old_entries in patched:
            patched = patched.replace(old_entries, "maxEntries: 65536,", 1)

    if "maxTotalBytes" not in patched:
        budget_anchor = 'dbName: "fex-wasm-code-cache",\n                maxEntries: 65536,'
        if budget_anchor in patched:
            patched = patched.replace(
                budget_anchor,
                'dbName: "fex-wasm-code-cache",\n                maxEntries: 65536,\n                maxTotalBytes: 512 * 1024 * 1024,',
                1,
            )

    for old_bytes in (
        "maxTotalBytes: 64 * 1024 * 1024,",
        "maxTotalBytes: 192 * 1024 * 1024,",
        "maxTotalBytes: 256 * 1024 * 1024,",
        "maxTotalBytes: 320 * 1024 * 1024,",
    ):
        if old_bytes in patched:
            patched = patched.replace(old_bytes, "maxTotalBytes: 512 * 1024 * 1024,", 1)

    if "onPersist" not in patched and "maxTotalBytes: 512 * 1024 * 1024," in patched:
        patched = patched.replace(
            "maxTotalBytes: 512 * 1024 * 1024,",
            """maxTotalBytes: 512 * 1024 * 1024,
                onPersist: (batch) => {
                    try {
                        if (typeof postMessage === "function") {
                            const transfer = [];
                            const seenBuf = new Set();
                            const ops = batch?.ops;
                            if (Array.isArray(ops)) {
                                for (let i = 0; i < ops.length; i++) {
                                    const b = ops[i]?.bytes;
                                    if (b && b.buffer instanceof ArrayBuffer && !seenBuf.has(b.buffer)) {
                                        seenBuf.add(b.buffer);
                                        transfer.push(b.buffer);
                                    }
                                }
                            }
                            postMessage({ type: "code_cache_put", batch }, transfer);
                        }
                    }
                    catch { }
                },""",
            1,
        )

    if 'postMessage({ type: "code_cache_put", batch });' in patched:
        patched = patched.replace(
            'postMessage({ type: "code_cache_put", batch });',
            """const transfer = [];
                            const seenBuf = new Set();
                            const ops = batch?.ops;
                            if (Array.isArray(ops)) {
                                for (let i = 0; i < ops.length; i++) {
                                    const b = ops[i]?.bytes;
                                    if (b && b.buffer instanceof ArrayBuffer && !seenBuf.has(b.buffer)) {
                                        seenBuf.add(b.buffer);
                                        transfer.push(b.buffer);
                                    }
                                }
                            }
                            postMessage({ type: "code_cache_put", batch }, transfer);""",
            1,
        )

    if "hydrateFromHost" not in patched and "                onPersist: (batch) => {" in patched:
        patched = patched.replace(
            "                onPersist: (batch) => {",
            """                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? (info) => new Promise((resolve) => {
                        let ch = null;
                        let timer;
                        let settled = false;
                        const finish = (rows) => {
                            if (settled)
                                return;
                            settled = true;
                            if (timer !== undefined)
                                clearTimeout(timer);
                            try {
                                if (ch) {
                                    ch.port1.onmessage = null;
                                    ch.port1.close();
                                }
                            }
                            catch { }
                            resolve(rows);
                        };
                        try {
                            ch = new MessageChannel();
                            timer = setTimeout(() => finish(null), 30000);
                            ch.port1.onmessage = (ev) => {
                                const d = ev?.data;
                                const compiledModules = d?.compiledModules ?? null;
                                if (d?.sharedBuffer) {
                                    finish({ sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows, compiledModules });
                                }
                                else if (Array.isArray(d?.rows)) {
                                    finish(compiledModules ? { rows: d.rows, compiledModules } : d.rows);
                                }
                                else {
                                    finish(compiledModules ? { compiledModules } : null);
                                }
                            };
                            postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, rehydrate: Boolean(info?.rehydrate), knownCount: Number.isFinite(info?.hydratedEntries) ? info.hydratedEntries : 0, port: ch.port2 }, [ch.port2]);
                        }
                        catch {
                            finish(null);
                        }
                    })
                    : null,
                onPersist: (batch) => {""",
            1,
        )

    old_unhoisted_hydrate = """                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? () => new Promise((resolve) => {
                        try {
                            const ch = new MessageChannel();
                            let settled = false;
                            const finish = (rows) => {
                                if (settled)
                                    return;
                                settled = true;
                                clearTimeout(timer);
                                try {
                                    ch.port1.onmessage = null;
                                    ch.port1.close();
                                }
                                catch { }
                                resolve(rows);
                            };
                            const timer = setTimeout(() => finish(null), 15000);
                            ch.port1.onmessage = (ev) => finish(Array.isArray(ev?.data?.rows) ? ev.data.rows : null);
                            postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", port: ch.port2 }, [ch.port2]);
                        }
                        catch {
                            resolve(null);
                        }
                    })
                    : null,"""
    new_hoisted_hydrate = """                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? (info) => new Promise((resolve) => {
                        let ch = null;
                        let timer;
                        let settled = false;
                        const finish = (rows) => {
                            if (settled)
                                return;
                            settled = true;
                            if (timer !== undefined)
                                clearTimeout(timer);
                            try {
                                if (ch) {
                                    ch.port1.onmessage = null;
                                    ch.port1.close();
                                }
                            }
                            catch { }
                            resolve(rows);
                        };
                        try {
                            ch = new MessageChannel();
                            timer = setTimeout(() => finish(null), 30000);
                            ch.port1.onmessage = (ev) => {
                                const d = ev?.data;
                                const compiledModules = d?.compiledModules ?? null;
                                if (d?.sharedBuffer) {
                                    finish({ sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows, compiledModules });
                                }
                                else if (Array.isArray(d?.rows)) {
                                    finish(compiledModules ? { rows: d.rows, compiledModules } : d.rows);
                                }
                                else {
                                    finish(compiledModules ? { compiledModules } : null);
                                }
                            };
                            postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, rehydrate: Boolean(info?.rehydrate), knownCount: Number.isFinite(info?.hydratedEntries) ? info.hydratedEntries : 0, port: ch.port2 }, [ch.port2]);
                        }
                        catch {
                            finish(null);
                        }
                    })
                    : null,"""
    if old_unhoisted_hydrate in patched:
        patched = patched.replace(old_unhoisted_hydrate, new_hoisted_hydrate, 1)
    if 'ch.port1.onmessage = (ev) => finish(Array.isArray(ev?.data?.rows) ? ev.data.rows : null);' in patched:
        patched = patched.replace(
            'ch.port1.onmessage = (ev) => finish(Array.isArray(ev?.data?.rows) ? ev.data.rows : null);',
            'ch.port1.onmessage = (ev) => {\n                                const d = ev?.data;\n                                finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows } : Array.isArray(d?.rows) ? d.rows : null);\n                            };',
            1,
        )
    if 'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", port: ch.port2 }, [ch.port2]);' in patched:
        patched = patched.replace(
            'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", port: ch.port2 }, [ch.port2]);',
            'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", port: ch.port2 }, [ch.port2]);',
            1,
        )
    if 'finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count } : Array.isArray(d?.rows) ? d.rows : null);' in patched:
        patched = patched.replace(
            'finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count } : Array.isArray(d?.rows) ? d.rows : null);',
            'finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows } : Array.isArray(d?.rows) ? d.rows : null);',
            1,
        )
    if 'finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows } : Array.isArray(d?.rows) ? d.rows : null);' in patched:
        patched = patched.replace(
            'finish(d?.sharedBuffer ? { sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows } : Array.isArray(d?.rows) ? d.rows : null);',
            """const compiledModules = d?.compiledModules ?? null;
                                if (compiledModules && typeof shared_code_cache?.hydrateCompiledModules === "function") {
                                    shared_code_cache.hydrateCompiledModules(compiledModules);
                                }
                                if (d?.sharedBuffer) {
                                    finish({ sharedBuffer: d.sharedBuffer, count: d.count, deltaRows: d.deltaRows, compiledModules });
                                }
                                else if (Array.isArray(d?.rows)) {
                                    finish(compiledModules ? { rows: d.rows, compiledModules } : d.rows);
                                }
                                else {
                                    finish(compiledModules ? { compiledModules } : null);
                                }""",
            1,
        )
    if 'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", port: ch.port2 }, [ch.port2]);' in patched:
        patched = patched.replace(
            'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", port: ch.port2 }, [ch.port2]);',
            'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, port: ch.port2 }, [ch.port2]);',
            1,
        )
    old_hydrate_sig = """                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? () => new Promise((resolve) => {"""
    new_hydrate_sig = """                hydrateFromHost: typeof postMessage === "function" && typeof MessageChannel === "function"
                    ? (info) => new Promise((resolve) => {"""
    if old_hydrate_sig in patched:
        patched = patched.replace(old_hydrate_sig, new_hydrate_sig, 1)
    old_req_with_compiled = 'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, port: ch.port2 }, [ch.port2]);'
    new_req_with_rehydrate = 'postMessage({ type: "code_cache_hydrate_req", dbName: "fex-wasm-code-cache", supportsPacked: typeof SharedArrayBuffer === "function", supportsCompiledModules: true, rehydrate: Boolean(info?.rehydrate), knownCount: Number.isFinite(info?.hydratedEntries) ? info.hydratedEntries : 0, port: ch.port2 }, [ch.port2]);'
    if old_req_with_compiled in patched and "rehydrate: Boolean(info?.rehydrate)" not in patched:
        patched = patched.replace(old_req_with_compiled, new_req_with_rehydrate, 1)
    if "shared_compiled_modules" not in patched and "let shared_code_cache;" in patched:
        patched = patched.replace(
            "let shared_code_cache;",
            """let shared_code_cache;
const shared_compiled_modules = new Set();
let shared_module_share_queue = [];
let shared_module_share_timer;
const flush_shared_compiled_modules = () => {
    if (shared_module_share_timer !== undefined) {
        clearTimeout(shared_module_share_timer);
        shared_module_share_timer = undefined;
    }
    if (shared_module_share_queue.length === 0)
        return;
    const modules = shared_module_share_queue;
    shared_module_share_queue = [];
    try {
        if (typeof postMessage === "function") {
            postMessage({ type: "code_cache_module_share", dbName: "fex-wasm-code-cache", modules });
        }
    }
    catch { }
};""",
            1,
        )
    if "onModuleCompiled" not in patched:
        persist_end_anchor = """                            postMessage({ type: "code_cache_put", batch }, transfer);
                        }
                    }
                    catch { }
                },"""
        if persist_end_anchor in patched:
            patched = patched.replace(
                persist_end_anchor,
                persist_end_anchor + """
                onModuleCompiled: (hash, module) => {
                    try {
                        if (!hash || !module || shared_compiled_modules.has(hash))
                            return;
                        if (shared_compiled_modules.size >= 6144) {
                            const oldest = shared_compiled_modules.values().next().value;
                            if (oldest !== undefined)
                                shared_compiled_modules.delete(oldest);
                        }
                        shared_compiled_modules.add(hash);
                        shared_module_share_queue.push([hash, module]);
                        if (shared_module_share_queue.length >= 64) {
                            flush_shared_compiled_modules();
                        }
                        else if (shared_module_share_timer === undefined && typeof setTimeout === "function") {
                            shared_module_share_timer = setTimeout(flush_shared_compiled_modules, 32);
                            shared_module_share_timer?.unref?.();
                        }
                    }
                    catch { }
                },""",
                1,
            )
    if "flush_shared_compiled_modules" not in patched and "const shared_compiled_modules = new Set();" in patched:
        patched = patched.replace(
            "const shared_compiled_modules = new Set();",
            """const shared_compiled_modules = new Set();
let shared_module_share_queue = [];
let shared_module_share_timer;
const flush_shared_compiled_modules = () => {
    if (shared_module_share_timer !== undefined) {
        clearTimeout(shared_module_share_timer);
        shared_module_share_timer = undefined;
    }
    if (shared_module_share_queue.length === 0)
        return;
    const modules = shared_module_share_queue;
    shared_module_share_queue = [];
    try {
        if (typeof postMessage === "function") {
            postMessage({ type: "code_cache_module_share", dbName: "fex-wasm-code-cache", modules });
        }
    }
    catch { }
};""",
            1,
        )
    if "flush_shared_compiled_modules();" not in patched and "    shared_compiled_modules.clear();" in patched:
        patched = patched.replace(
            "    shared_compiled_modules.clear();",
            "    flush_shared_compiled_modules();\n    shared_compiled_modules.clear();",
            1,
        )
    if "shared_compiled_modules.size >= 4096" in patched:
        patched = patched.replace("shared_compiled_modules.size >= 4096", "shared_compiled_modules.size >= 6144")
    if "shared_compiled_modules.size >= 16384" in patched:
        patched = patched.replace("shared_compiled_modules.size >= 16384", "shared_compiled_modules.size >= 6144")
    old_single_post = 'postMessage({ type: "code_cache_module_share", dbName: "fex-wasm-code-cache", hash, module });'
    new_batch_post = """shared_module_share_queue.push([hash, module]);
                        if (shared_module_share_queue.length >= 64) {
                            flush_shared_compiled_modules();
                        }
                        else if (shared_module_share_timer === undefined && typeof setTimeout === "function") {
                            shared_module_share_timer = setTimeout(flush_shared_compiled_modules, 32);
                            shared_module_share_timer?.unref?.();
                        }"""
    if old_single_post in patched:
        patched = patched.replace(old_single_post, new_batch_post)
    if "setTimeout(() => finish(null), 15000)" in patched:
        patched = patched.replace("setTimeout(() => finish(null), 15000)", "setTimeout(() => finish(null), 30000)", 1)

    if "await_shared_code_cache_ready" not in patched and "void get_shared_code_cache();" in patched:
        patched = patched.replace(
            "void get_shared_code_cache();",
            """// deferred until a code-arena import: void get_shared_code_cache();
const module_requests_code_cache = (mod) => Boolean(mod && typeof WebAssembly?.Module?.imports === "function" && WebAssembly.Module.imports(mod).some((e) => e.module === "fex_jit_v1" || e.module === "wasm_code_arena_v1"));
const await_shared_code_cache_ready = async (mod) => {
    if (!module_requests_code_cache(mod))
        return;
    const cache = get_shared_code_cache();
    if (!cache?.ready)
        return;
    let timer;
    try {
        await Promise.race([
            cache.ready,
            new Promise((resolve) => {
                timer = setTimeout(resolve, 25000);
            }),
        ]);
    }
    catch { }
    finally {
        if (timer !== undefined)
            clearTimeout(timer);
    }
};""",
            1,
        )
    if "\nvoid get_shared_code_cache();" in patched and "deferred until a code-arena import" not in patched:
        patched = patched.replace(
            "\nvoid get_shared_code_cache();",
            "\n// deferred until a code-arena import: void get_shared_code_cache();",
            1,
        )
    if "module_requests_code_cache" not in patched and "const await_shared_code_cache_ready = async () => {" in patched:
        patched = patched.replace(
            "const await_shared_code_cache_ready = async () => {",
            """const module_requests_code_cache = (mod) => Boolean(mod && typeof WebAssembly?.Module?.imports === "function" && WebAssembly.Module.imports(mod).some((e) => e.module === "fex_jit_v1" || e.module === "wasm_code_arena_v1"));
const await_shared_code_cache_ready = async (mod) => {
    if (!module_requests_code_cache(mod))
        return;""",
            1,
        )
    old_arena_check = f'.some((e) => e.module === "{NAMESPACE}")'
    if old_arena_check in patched:
        patched = patched.replace(old_arena_check, arena_import_check)
    if "await await_shared_code_cache_ready();" in patched:
        patched = patched.replace(
            "await await_shared_code_cache_ready();\n                start_with_shared_ack({",
            "await await_shared_code_cache_ready(init?.user?.module ?? init?.module);\n                start_with_shared_ack({",
            1,
        )
        patched = patched.replace(
            "await await_shared_code_cache_ready();\n        start_with_shared_ack(message);",
            "await await_shared_code_cache_ready(message?.user?.module ?? message?.module);\n        start_with_shared_ack(message);",
            1,
        )
    if "await await_shared_code_cache_ready(init?.module);" in patched:
        patched = patched.replace(
            "await await_shared_code_cache_ready(init?.module);",
            "await await_shared_code_cache_ready(init?.user?.module ?? init?.module);",
            1,
        )
    if "await await_shared_code_cache_ready(message?.module);" in patched:
        patched = patched.replace(
            "await await_shared_code_cache_ready(message?.module);",
            "await await_shared_code_cache_ready(message?.user?.module ?? message?.module);",
            1,
        )
    old_await_no_clear = """const await_shared_code_cache_ready = async () => {
    const cache = get_shared_code_cache();
    if (!cache?.ready)
        return;
    try {
        await Promise.race([
            cache.ready,
            new Promise((resolve) => setTimeout(resolve, 2000)),
        ]);
    }
    catch { }
};"""
    new_await_with_clear = """const await_shared_code_cache_ready = async () => {
    const cache = get_shared_code_cache();
    if (!cache?.ready)
        return;
    let timer;
    try {
        await Promise.race([
            cache.ready,
            new Promise((resolve) => {
                timer = setTimeout(resolve, 25000);
            }),
        ]);
    }
    catch { }
    finally {
        if (timer !== undefined)
            clearTimeout(timer);
    }
};"""
    if old_await_no_clear in patched:
        patched = patched.replace(old_await_no_clear, new_await_with_clear, 1)
    if "timer = setTimeout(resolve, 2000);" in patched:
        patched = patched.replace("timer = setTimeout(resolve, 2000);", "timer = setTimeout(resolve, 25000);", 1)
    if "setTimeout(resolve, 2000)" in patched:
        patched = patched.replace("setTimeout(resolve, 2000)", "setTimeout(resolve, 25000)", 1)


    return patched


def patch_compiled_worker_code_cache(patched):
    if "await await_shared_code_cache_ready(" not in patched:
        if "message.port.onmessage = ({ data }) => {" in patched:
            patched = patched.replace(
                "message.port.onmessage = ({ data }) => {",
                "message.port.onmessage = async ({ data }) => {",
                1,
            )
        if "                start_with_shared_ack({" in patched:
            patched = patched.replace(
                "                start_with_shared_ack({",
                "                await await_shared_code_cache_ready(init?.user?.module ?? init?.module);\n                start_with_shared_ack({",
                1,
            )
        if "    message(raw) {" in patched:
            patched = patched.replace(
                "    message(raw) {",
                "    async message(raw) {",
                1,
            )
        if "        start_with_shared_ack(message);" in patched:
            patched = patched.replace(
                "        start_with_shared_ack(message);",
                "        await await_shared_code_cache_ready(message?.user?.module ?? message?.module);\n        start_with_shared_ack(message);",
                1,
            )

    pub_anchor = "                    publish: (id, generation, bytes, size, count) => generatedImports().publish(id, generation, bytes, size, count),"
    if pub_anchor in patched:
        patched = patched.replace(
            pub_anchor,
            """                    publish: (id, generation, bytes, size, count) => {
                        const tPub = typeof performance?.now === "function" ? performance.now() : Date.now();
                        const res = generatedImports().publish(id, generation, bytes, size, count);
                        code_cache_total_publish_ms += Math.max(0, (typeof performance?.now === "function" ? performance.now() : Date.now()) - tPub);
                        if ((++code_cache_publish_count & 63) === 0 && shared_code_cache) {
                            if (code_cache_publish_count >= 128) {
                                maybe_rehydrate_shared_code_cache(shared_code_cache);
                            }
                            emit_code_cache_stats(shared_code_cache);
                        }
                        return res;
                    },""",
            1,
        )
    elif "maybe_rehydrate_shared_code_cache(" not in patched and "if ((++code_cache_publish_count & 63) === 0 && shared_code_cache) {" in patched:
        patched = patched.replace(
            """                        if ((++code_cache_publish_count & 63) === 0 && shared_code_cache) {
                            emit_code_cache_stats(shared_code_cache);
                        }""",
            """                        if ((++code_cache_publish_count & 63) === 0 && shared_code_cache) {
                            if (code_cache_publish_count >= 128) {
                                maybe_rehydrate_shared_code_cache(shared_code_cache);
                            }
                            emit_code_cache_stats(shared_code_cache);
                        }""",
            1,
        )
    old_start_ack_try = """    try {
        start(init);
        retire_active_dynamic_worker();
    }
    catch (error) {
        if (!init.shared_user_prepare || !init.user_copy_status) {
            retire_active_dynamic_worker();
            throw error;
        }"""
    new_start_ack_try = """    try {
        start(init);
        retire_active_generated_code();
        retire_active_dynamic_worker();
    }
    catch (error) {
        if (!init.shared_user_prepare || !init.user_copy_status) {
            retire_active_generated_code();
            retire_active_dynamic_worker();
            throw error;
        }"""
    if old_start_ack_try in patched:
        patched = patched.replace(old_start_ack_try, new_start_ack_try, 1)

    return patched


def patch_compiled_worker_js(worker_text):
    generic_worker_imports = (
        "loadWorkerImportProviders" in worker_text
        and "worker_import_providers" in worker_text
        and 'type: "worker_extension"' in worker_text
    )
    arena_import_check = (
        f'.some((e) => e.module === "{NAMESPACE}" || e.module === "{PUBLIC_NAMESPACE}")'
    )
    if (not generic_worker_imports and (
        "createPersistentCodeCache" in worker_text
        and "get_shared_code_cache" in worker_text
        and "codeCache: get_shared_code_cache()" in worker_text
    and "supportsCompiledModules" in worker_text
        and "emit_code_cache_stats" in worker_text
        and ("let code_cache_publish_count = 0;" not in worker_text or "code_cache_total_publish_ms" in worker_text)
        and ("let code_cache_publish_count = 0;" not in worker_text or "rehydrateAttempts" in worker_text)
        and "maxTotalBytes" in worker_text
        and "flushSync" in worker_text
        and "maxEntries: 65536" in worker_text
        and "maxTotalBytes: 512 * 1024 * 1024" in worker_text
        and "maxSlots: 32768" in worker_text
        and "maxBytes: 192 * 1024 * 1024" in worker_text
        and "code_cache_put" in worker_text
        and 'postMessage({ type: "code_cache_put", batch }, transfer)' in worker_text
        and "await_shared_code_cache_ready" in worker_text
        and "setTimeout(resolve, 25000)" in worker_text
        and "hydrateFromHost" in worker_text
        and "setTimeout(() => finish(null), 30000)" in worker_text
        and "let ch = null;" in worker_text
        and "module_requests_code_cache" in worker_text
        and arena_import_check in worker_text
        and "await_shared_code_cache_ready(init?.module)" not in worker_text
        and "await_shared_code_cache_ready(message?.module)" not in worker_text
        and ("user?.module ?? " in worker_text or "await await_shared_code_cache_ready(" not in worker_text)
        and "supportsPacked" in worker_text
        and "rehydrate: Boolean(info?.rehydrate)" in worker_text
        and "knownCount: Number.isFinite(info?.hydratedEntries)" in worker_text
        and "const compiledModules = d?.compiledModules ?? null;" in worker_text
        and "onModuleCompiled" in worker_text
        and "maybe_rehydrate_shared_code_cache" in worker_text
        and "(hd.modCount || 0) >= 1024" in worker_text
        and "setTimeout(cleanup, 35000)" in worker_text
        and "rehydrate: true, knownCount: Number.isFinite(st?.hydratedEntries)" in worker_text
        and "flush_shared_compiled_modules" in worker_text
        and "shared_compiled_modules.size >= 6144" in worker_text
        and "shared_compiled_modules.size >= 4096" not in worker_text
        and ("onPcmChunk(chunk)" not in worker_text or "chunk.samples.slice()" in worker_text)
        and ("onStreamClose(ev)" not in worker_text or "onError(ev)" in worker_text)
        and ("createAudioImports({" not in worker_text or "sharedRegistrySab" in worker_text)
        and ("listen_endpoint(endpoint" not in worker_text or "fex_audio_registry_sab" in worker_text)
        and ("gpuRpcImports" not in worker_text or ("buffer_readback" in worker_text and ("createGpuImports" not in worker_text or "asyncSubmit" in worker_text)))
        and ("FEXWasmMemoryCAS128" not in worker_text or "FEXWasmMemoryBulkSet" in worker_text)
        and ("function start_with_shared_ack(init)" not in worker_text or "start(init);\n        retire_active_generated_code();" in worker_text)
    )):
        return worker_text, False

    patched = worker_text
    if not generic_worker_imports:
        patched = patch_compiled_worker_arena_js(patched, arena_import_check)

    old_audio_chunk = """                    onPcmChunk(chunk) {
                        const buf = chunk.samples.buffer;"""
    new_audio_chunk = """                    onPcmChunk(chunk) {
                        const owned = chunk.samples.slice();
                        const buf = owned.buffer;"""
    if old_audio_chunk in patched:
        patched = patched.replace(old_audio_chunk, new_audio_chunk, 1)
    elif "onPcmChunk(chunk)" in patched and "chunk.samples.slice()" not in patched:
        patched = re.sub(
            r"([ \t]*)onPcmChunk\(chunk\)\s*\{\s*\n([ \t]*)const buf = chunk\.samples\.buffer;",
            r"\1onPcmChunk(chunk) {\n\2const owned = chunk.samples.slice();\n\2const buf = owned.buffer;",
            patched,
            count=1,
        )
    if "onStreamClose(ev)" in patched and "onError(ev)" not in patched:
        patched = re.sub(
            r'([ \t]*)onStreamClose\(ev\)\s*\{\s*\n([ \t]*)postMessage\(\{\s*type:\s*"audio_close",\s*handle:\s*ev\.handle\s*\}\);\s*\n\1\},',
            (
                r'\1onStreamOpen(ev) {\n\2postMessage({ type: "audio_open", handle: ev.handle, sampleRate: ev.sampleRate, channels: ev.channels, format: ev.format, stats: audioBridge?.getStats?.() });\n\1},\n'
                r'\1onStreamClose(ev) {\n\2postMessage({ type: "audio_close", handle: ev.handle });\n\1},\n'
                r'\1onError(ev) {\n\2postMessage({ type: "audio_error", op: ev.op, errno: ev.errno, reason: ev.reason });\n\1},'
            ),
            patched,
            count=1,
        )

    if not generic_worker_imports:
        patched = patch_compiled_worker_code_cache(patched)
    if "shared_audio_registry_sab" not in patched:
        endpoint_anchor = "const endpoint = platform.worker_endpoint();"
        if endpoint_anchor in patched:
            patched = patched.replace(
                endpoint_anchor,
                "let shared_audio_registry_sab = null;\n" + endpoint_anchor,
                1,
            )
    if "fex_audio_registry_sab" not in patched:
        listen_anchor = "listen_endpoint(endpoint, {\n    async message(raw) {\n        const message = raw;"
        listen_anchor_sync = "listen_endpoint(endpoint, {\n    message(raw) {\n        const message = raw;"
        cap_snippet = '\n        if (typeof SharedArrayBuffer === "function" && message?.fex_audio_registry_sab instanceof SharedArrayBuffer) {\n            shared_audio_registry_sab = message.fex_audio_registry_sab;\n        }'
        if listen_anchor in patched:
            patched = patched.replace(listen_anchor, listen_anchor + cap_snippet, 1)
        elif listen_anchor_sync in patched:
            patched = patched.replace(listen_anchor_sync, listen_anchor_sync + cap_snippet, 1)
    if "audioBridge = createAudioImports({" in patched and "sharedRegistrySab" not in patched:
        patched = re.sub(
            r"(audioBridge = createAudioImports\(\{\s*\n\s*memory: context\.memory,)",
            r"\1\n                    sharedRegistrySab: shared_audio_registry_sab,",
            patched,
            count=1,
        )
    if "gpuRpcImports" in patched and "buffer_readback" not in patched:
        patched = re.sub(
            r'(submit:\s*\([^)]*\)\s*=>\s*callGpuRpc\(\{\s*op:\s*"submit"[^}]*\}\),)',
            r'\1\n                        buffer_readback: (ctxHandle, bufferId, offset, dstPtr, sizeBytes) => callGpuRpc({ op: "buffer_readback", ctxHandle, bufferId, offset, dstPtr, size: sizeBytes, memory: context.memory }),',
            patched,
            count=1,
        )
        patched = re.sub(
            r'(\[\s*"submit",\s*\([^)]*\)\s*=>\s*gpuImports\(\)\.submit\([^)]*\),?\s*\],)',
            r'\1\n            [\n                "buffer_readback",\n                (ctxHandle, bufferId, offset, dstPtr, sizeBytes) => gpuImports().buffer_readback(ctxHandle, bufferId, offset, dstPtr, sizeBytes),\n            ],',
            patched,
            count=1,
        )
        patched = re.sub(
            r'(submit:\s*\([^)]*\)\s*=>\s*gpuImports\(\)\.submit\([^)]*\),)',
            r'\1\n                buffer_readback: (ctxHandle, bufferId, offset, dstPtr, sizeBytes) => gpuImports().buffer_readback(ctxHandle, bufferId, offset, dstPtr, sizeBytes),',
            patched,
            count=1,
        )
    if "gpuRpcImports" in patched and "createGpuImports" in patched and "asyncSubmit" not in patched:
        patched = re.sub(
            r"(const ctrlI32 = new Int32Array\(ctrlSab\);)",
            r"""\1
                    const GPU_CTRL_INFLIGHT_IDX = 2;
                    const GPU_MAX_INFLIGHT_ASYNC_SUBMITS = 4;
                    const localCtxMap = new Map();
                    let capturedAsyncCommands = null;
                    const captureBridge = createGpuImports({
                        memory: context.memory,
                        backend: {
                            kind: "capture",
                            detail: "async-submit-capture",
                            createContext() {},
                            destroyContext() {},
                            executeBatch(_ctx, commands) {
                                capturedAsyncCommands = commands;
                            },
                        },
                    });""",
            patched,
            count=1,
        )
        patched = re.sub(
            r"(active_gpu_retires\.add\(\(\) => \{\s*\n)",
            r"\1                        localCtxMap.clear();\n                        captureBridge.retire();\n",
            patched,
            count=1,
        )
        patched = re.sub(
            r"context_create:\s*\(dispHandle,\s*cmdRingPtr,\s*cmdRingBytes,\s*stagingPtr,\s*stagingBytes\)\s*=>\s*callGpuRpc\(\{([\s\S]*?)\}\),",
            r"""context_create: (dispHandle, cmdRingPtr, cmdRingBytes, stagingPtr, stagingBytes) => {
                            const rc = callGpuRpc({\1});
                            if (rc > 0) {
                                const localHandle = captureBridge.imports.fex_gpu_v1.context_create(dispHandle, cmdRingPtr, cmdRingBytes, stagingPtr, stagingBytes);
                                if (localHandle > 0) {
                                    localCtxMap.set(rc, localHandle);
                                }
                            }
                            return rc;
                        },""",
            patched,
            count=1,
        )
        patched = re.sub(
            r'context_destroy:\s*\(ctxHandle\)\s*=>\s*callGpuRpc\(\{\s*op:\s*"context_destroy",\s*ctxHandle\s*\}\),',
            r"""context_destroy: (ctxHandle) => {
                            const localHandle = localCtxMap.get(ctxHandle);
                            if (localHandle !== undefined) {
                                localCtxMap.delete(ctxHandle);
                                captureBridge.imports.fex_gpu_v1.context_destroy(localHandle);
                            }
                            return callGpuRpc({ op: "context_destroy", ctxHandle });
                        },""",
            patched,
            count=1,
        )
        patched = re.sub(
            r'submit:\s*\(ctxHandle,\s*writeOffset,\s*flags\)\s*=>\s*callGpuRpc\(\{\s*op:\s*"submit",\s*ctxHandle,\s*writeOffset,\s*flags\s*\}\),',
            r"""submit: (ctxHandle, writeOffset, flags) => {
                            if ((flags >>> 0) === 0) {
                                const localHandle = localCtxMap.get(ctxHandle);
                                if (localHandle !== undefined) {
                                    capturedAsyncCommands = null;
                                    const localRc = captureBridge.imports.fex_gpu_v1.submit(localHandle, writeOffset, 0);
                                    if (localRc !== 0) return localRc;
                                    const commands = capturedAsyncCommands;
                                    capturedAsyncCommands = null;
                                    if (!commands || commands.length === 0) return 0;
                                    let inflight = Atomics.load(ctrlI32, GPU_CTRL_INFLIGHT_IDX);
                                    while (inflight >= GPU_MAX_INFLIGHT_ASYNC_SUBMITS) {
                                        Atomics.wait(ctrlI32, GPU_CTRL_INFLIGHT_IDX, inflight, 30000);
                                        inflight = Atomics.load(ctrlI32, GPU_CTRL_INFLIGHT_IDX);
                                    }
                                    Atomics.add(ctrlI32, GPU_CTRL_INFLIGHT_IDX, 1);
                                    ch.port1.postMessage({
                                        op: "submit",
                                        asyncSubmit: true,
                                        ctxHandle,
                                        writeOffset,
                                        flags: 0,
                                        commands,
                                        ctrl: ctrlSab,
                                    });
                                    return 0;
                                }
                            }
                            return callGpuRpc({ op: "submit", ctxHandle, writeOffset, flags });
                        },""",
            patched,
            count=1,
        )
    if "FEXWasmMemoryCAS128" in patched and "FEXWasmMemoryBulkSet" not in patched:
        patched = patched.replace(
            '"FEXWasmMemoryCAS128",',
            '"FEXWasmMemoryBulkCopy", "FEXWasmMemoryBulkSet", "FEXWasmMemoryCAS128",',
            1,
        )
    return patched, patched != worker_text


# Growable SharedArrayBuffer Store & WebAssembly.Module Precompile/Sharing adapted from
# tidemarksh/tidemark packages/engine/src/index.ts (MIT OR Apache-2.0, used under MIT);
# see THIRD_PARTY_NOTICES.md.
def _upgrade_index_audio_registry(text):
    patched = text
    if "fexAudioRegistrySab" not in patched:
        workers_anchor = "    const workers = new Set();"
        if workers_anchor in patched:
            patched = patched.replace(
                workers_anchor,
                workers_anchor + '\n    const fexAudioRegistrySab = typeof SharedArrayBuffer === "function" ? new SharedArrayBuffer(4096) : null;',
                1,
            )
    if "fex_audio_registry_sab" not in patched:
        old_post = """                post_worker_init(workers, worker, copy_fault || memoryGrants
                    ? {
                        ...init,
                        ...(copy_fault ? { copy_fault } : {}),
                        ...(memoryGrants ? { dylink_memory_grants: memoryGrants } : {}),
                    }
                    : init, init.type === "forwarded_init" ? [init.port] : undefined);"""
        new_post = """                post_worker_init(workers, worker, copy_fault || memoryGrants || fexAudioRegistrySab
                    ? {
                        ...init,
                        ...(fexAudioRegistrySab ? { fex_audio_registry_sab: fexAudioRegistrySab } : {}),
                        ...(copy_fault ? { copy_fault } : {}),
                        ...(memoryGrants ? { dylink_memory_grants: memoryGrants } : {}),
                    }
                    : init, init.type === "forwarded_init" ? [init.port] : undefined);"""
        if old_post in patched:
            patched = patched.replace(old_post, new_post, 1)
    if 'case "audio_close": {' in patched and 'case "audio_open":' not in patched:
        old_audio_cases = '                        case "audio_pcm":\n                        case "audio_pause":\n                        case "audio_close": {'
        new_audio_cases = '                        case "audio_pcm":\n                        case "audio_pause":\n                        case "audio_open":\n                        case "audio_error":\n                        case "audio_stats":\n                        case "audio_close": {'
        if old_audio_cases in patched:
            patched = patched.replace(old_audio_cases, new_audio_cases, 1)
        else:
            patched = re.sub(
                r'^([ \t]*)case "audio_close": \{',
                r'\1case "audio_open":\n\1case "audio_error":\n\1case "audio_stats":\n\1case "audio_close": {',
                patched,
                count=1,
                flags=re.MULTILINE,
            )
    return patched


def _upgrade_index_gpu_routing(index_text):
    patched = index_text
    if 'gpuServiceWorker = new Worker(' in patched and 'gpuWorkerUrl.searchParams.set("gpuTrace", "1")' not in patched:
        patched = re.sub(
            r'^([ \t]*)gpuServiceWorker = new Worker\(new URL\("./private-gpu/GpuServiceWorker\.js", import\.meta\.url\), \{\s*\n'
            r'[ \t]*type: "module",\s*\n'
            r'[ \t]*name: "fex-gpu-service",\s*\n'
            r'[ \t]*\}\);',
            r'\1const gpuTraceEnabled = Boolean(globalThis.__fexGpuTrace);\n'
            r'\1const gpuWorkerUrl = new URL("./private-gpu/GpuServiceWorker.js", import.meta.url);\n'
            r'\1if (gpuTraceEnabled) {\n'
            r'\1    gpuWorkerUrl.searchParams.set("gpuTrace", "1");\n'
            r'\1}\n'
            r'\1gpuServiceWorker = new Worker(gpuWorkerUrl, {\n'
            r'\1    type: "module",\n'
            r'\1    name: "fex-gpu-service",\n'
            r'\1});\n'
            r'\1try {\n'
            r'\1    gpuServiceWorker.postMessage({ type: "init", gpuTrace: gpuTraceEnabled });\n'
            r'\1}\n'
            r'\1catch { }',
            patched,
            count=1,
            flags=re.MULTILINE,
        )
    if 'message.type === "gpu_frame_bitmap"' in patched and 'message.type === "gpu_trace"' not in patched:
        patched = patched.replace(
            'message.type === "gpu_backend_info" || message.type === "gpu_frame_bitmap"',
            'message.type === "gpu_backend_info" || message.type === "gpu_frame_bitmap" || message.type === "gpu_error" || message.type === "gpu_trace"',
            1,
        )
    if 'case "gpu_frame_bitmap": {' in patched and 'case "gpu_trace":' not in patched:
        patched = re.sub(
            r'^([ \t]*)case "gpu_backend_info":\s*\n[ \t]*case "gpu_frame_bitmap": \{',
            r'\1case "gpu_backend_info":\n\1case "gpu_frame_bitmap":\n\1case "gpu_error":\n\1case "gpu_trace": {',
            patched,
            count=1,
            flags=re.MULTILINE,
        )
    return patched


def _code_cache_put_case_source():
    code_cache_put_case = """                        case "code_cache_put": {
                            const batch = message.batch;
                            if (batch && typeof indexedDB !== "undefined" && typeof indexedDB.open === "function") {
                                if (!globalThis.__fexCodeCacheHostSeen) {
                                    globalThis.__fexCodeCacheHostSeen = new Set();
                                }
                                if (!globalThis.__fexCodeCacheHostDbs) {
                                    globalThis.__fexCodeCacheHostDbs = new Map();
                                }
                                if (!globalThis.__fexCodeCacheHostMirror) {
                                    globalThis.__fexCodeCacheHostMirror = new Map();
                                }
                                if (!globalThis.__fexCloseHostCodeCache) {
                                    globalThis.__fexCloseHostCodeCache = () => {
                                        globalThis.__fexCodeCacheHostPrecompileGen = (globalThis.__fexCodeCacheHostPrecompileGen || 0) + 1;
                                        globalThis.__fexCodeCacheHostSeen?.clear();
                                        if (globalThis.__fexCodeCacheHostMirror) {
                                            for (const mEntry of globalThis.__fexCodeCacheHostMirror.values()) {
                                                mEntry?.rows?.clear();
                                                if (mEntry) mEntry.totalBytes = 0;
                                            }
                                            globalThis.__fexCodeCacheHostMirror.clear();
                                        }
                                        if (globalThis.__fexCodeCacheHostPacked) {
                                            for (const pEntry of globalThis.__fexCodeCacheHostPacked.values()) {
                                                if (pEntry) {
                                                    pEntry.sharedBuffer = null;
                                                    pEntry.deltaHashes?.clear();
                                                    pEntry.deletedHashes?.clear();
                                                    pEntry.packedHashes?.clear();
                                                }
                                            }
                                            globalThis.__fexCodeCacheHostPacked.clear();
                                        }
                                        if (globalThis.__fexCodeCacheHostCompiledModules) {
                                            for (const modMap of globalThis.__fexCodeCacheHostCompiledModules.values()) {
                                                if (modMap) modMap.__cachedEntries = null;
                                                modMap?.__hits?.clear();
                                                modMap?.clear();
                                            }
                                            globalThis.__fexCodeCacheHostCompiledModules.clear();
                                        }
                                        globalThis.__fexCodeCacheHostHydratePromises?.clear();
                                        const hTimers = globalThis.__fexCodeCacheHostHydrateTimers;
                                        if (hTimers) {
                                            for (const t of hTimers.values()) {
                                                clearTimeout(t);
                                            }
                                            hTimers.clear();
                                        }
                                        const dbs = globalThis.__fexCodeCacheHostDbs;
                                        if (!dbs)
                                            return;
                                        for (const entry of dbs.values()) {
                                            try {
                                                entry.db?.close?.();
                                            }
                                            catch { }
                                        }
                                        dbs.clear();
                                        if (typeof ArrayBuffer === "function" && typeof ArrayBuffer.prototype.transfer === "function") {
                                            try {
                                                new ArrayBuffer(64 * 1024 * 1024).transfer(0);
                                            }
                                            catch { }
                                        }
                                    };
                                }
                                const dbName = batch.dbName || "fex-wasm-code-cache";
                                const seen = globalThis.__fexCodeCacheHostSeen;
                                const mirrorMap = globalThis.__fexCodeCacheHostMirror;
                                let mirror = mirrorMap.get(dbName);
                                if (!mirror) {
                                    mirror = { rows: new Map(), totalBytes: 0 };
                                    mirrorMap.set(dbName, mirror);
                                }
                                if (batch.clear) {
                                    seen.clear();
                                    mirror.rows.clear();
                                    mirror.totalBytes = 0;
                                }
                                const rawOps = Array.isArray(batch.ops) ? batch.ops : [];
                                const filtered = [];
                                const newlySeen = [];
                                for (let i = 0; i < rawOps.length; i++) {
                                    const op = rawOps[i];
                                    if (!op || !op.hash)
                                        continue;
                                    if (op.op === "delete") {
                                        seen.delete(op.hash);
                                        const prevMirror = mirror.rows.get(op.hash);
                                        if (prevMirror) {
                                            mirror.totalBytes = Math.max(0, mirror.totalBytes - (prevMirror.bytes?.byteLength || 0));
                                            mirror.rows.delete(op.hash);
                                        }
                                        filtered.push(op);
                                    }
                                    else {
                                        const alreadySeen = seen.has(op.hash);
                                        if (alreadySeen && mirror.rows.has(op.hash)) {
                                            const existingMirror = mirror.rows.get(op.hash);
                                            mirror.rows.delete(op.hash);
                                            mirror.rows.set(op.hash, existingMirror);
                                        }
                                        else if (op.bytes && op.bytes.byteLength > 0) {
                                            const prevMirror = mirror.rows.get(op.hash);
                                            if (prevMirror) {
                                                mirror.totalBytes = Math.max(0, mirror.totalBytes - (prevMirror.bytes?.byteLength || 0));
                                                mirror.rows.delete(op.hash);
                                            }
                                            mirror.rows.set(op.hash, { hash: op.hash, abiKey: op.abiKey || "", bytes: op.bytes });
                                            mirror.totalBytes += op.bytes.byteLength;
                                            while (mirror.rows.size > 16384 || (mirror.totalBytes > 64 * 1024 * 1024 && mirror.rows.size > 0)) {
                                                const oldestKey = mirror.rows.keys().next().value;
                                                const oldestRow = mirror.rows.get(oldestKey);
                                                mirror.rows.delete(oldestKey);
                                                if (oldestRow)
                                                    mirror.totalBytes = Math.max(0, mirror.totalBytes - (oldestRow.bytes?.byteLength || 0));
                                            }
                                        }
                                        if (!alreadySeen) {
                                            if (seen.size < 65536) {
                                                seen.add(op.hash);
                                                newlySeen.push(op.hash);
                                            }
                                            filtered.push(op);
                                        }
                                    }
                                }
                                const rollbackSeen = (hashes) => {
                                    for (let i = 0; i < hashes.length; i++)
                                        seen.delete(hashes[i]);
                                };
                                if (batch.clear || filtered.length > 0) {
                                    if (batch.clear) {
                                        const clearPacked = globalThis.__fexCodeCacheHostPacked?.get(dbName);
                                        if (clearPacked) {
                                            clearPacked.sharedBuffer = null;
                                            clearPacked.deltaHashes?.clear();
                                            clearPacked.deletedHashes?.clear();
                                            clearPacked.packedHashes?.clear();
                                        }
                                        globalThis.__fexCodeCacheHostPacked?.delete(dbName);
                                        const clearModMap = globalThis.__fexCodeCacheHostCompiledModules?.get(dbName);
                                        if (clearModMap) {
                                            clearModMap.__cachedEntries = null;
                                            clearModMap.__hits?.clear();
                                            clearModMap.clear();
                                        }
                                        globalThis.__fexCodeCacheHostCompiledModules?.delete(dbName);
                                        globalThis.__fexCodeCacheHostHydratePromises?.delete(dbName);
                                        const clearTimer = globalThis.__fexCodeCacheHostHydrateTimers?.get(dbName);
                                        if (clearTimer !== undefined) {
                                            clearTimeout(clearTimer);
                                            globalThis.__fexCodeCacheHostHydrateTimers.delete(dbName);
                                        }
                                    }
                                    else {
                                        const packedEntry = globalThis.__fexCodeCacheHostPacked?.get(dbName);
                                        if (packedEntry) {
                                            for (let i = 0; i < filtered.length; i++) {
                                                const fop = filtered[i];
                                                if (fop.op === "delete") {
                                                    if (fop.hash)
                                                        packedEntry.deletedHashes?.add(fop.hash);
                                                    if ((packedEntry.deletedHashes?.size || 0) >= 8192)
                                                        packedEntry.forceRebuild = true;
                                                }
                                                else if (fop.hash) {
                                                    packedEntry.deltaHashes.add(fop.hash);
                                                }
                                            }
                                            packedEntry.dirtyOps += filtered.length;
                                        }
                                    }
                                    const dbs = globalThis.__fexCodeCacheHostDbs;
                                    let hostEntry = dbs.get(dbName);
                                    if (!hostEntry) {
                                        const entry = { db: null, promise: null };
                                        entry.promise = new Promise((resolve) => {
                                            try {
                                                const req = indexedDB.open(dbName, 1);
                                                req.onupgradeneeded = () => {
                                                    const db = req.result;
                                                    if (!db.objectStoreNames.contains("modules")) {
                                                        db.createObjectStore("modules", { keyPath: "hash" });
                                                    }
                                                };
                                                req.onsuccess = () => {
                                                    const db = req.result;
                                                    entry.db = db;
                                                    db.onclose = () => {
                                                        if (dbs.get(dbName) === entry)
                                                            dbs.delete(dbName);
                                                    };
                                                    db.onversionchange = () => {
                                                        try {
                                                            db.close?.();
                                                        }
                                                        catch { }
                                                        if (dbs.get(dbName) === entry)
                                                            dbs.delete(dbName);
                                                    };
                                                    resolve(db);
                                                };
                                                req.onerror = () => {
                                                    if (dbs.get(dbName) === entry)
                                                        dbs.delete(dbName);
                                                    resolve(null);
                                                };
                                                req.onblocked = () => {
                                                    if (dbs.get(dbName) === entry)
                                                        dbs.delete(dbName);
                                                    resolve(null);
                                                };
                                            }
                                            catch {
                                                if (dbs.get(dbName) === entry)
                                                    dbs.delete(dbName);
                                                resolve(null);
                                            }
                                        });
                                        dbs.set(dbName, entry);
                                        hostEntry = entry;
                                    }
                                    const submitHostBatch = (db) => {
                                        if (!db) {
                                            rollbackSeen(newlySeen);
                                            filtered.length = 0;
                                            return;
                                        }
                                        const MAX_HOST_BATCH = 64;
                                        const chunks = filtered.length === 0 ? 1 : Math.ceil(filtered.length / MAX_HOST_BATCH);
                                        for (let c = 0; c < chunks; c++) {
                                            const start = c * MAX_HOST_BATCH;
                                            const end = Math.min(filtered.length, start + MAX_HOST_BATCH);
                                            const chunkHashes = [];
                                            for (let i = start; i < end; i++) {
                                                if (filtered[i].op !== "delete")
                                                    chunkHashes.push(filtered[i].hash);
                                            }
                                            try {
                                                const tx = db.transaction("modules", "readwrite");
                                                tx.onerror = () => rollbackSeen(chunkHashes);
                                                tx.onabort = () => rollbackSeen(chunkHashes);
                                                const store = tx.objectStore("modules");
                                                if (c === 0 && batch.clear)
                                                    store.clear();
                                                for (let i = start; i < end; i++) {
                                                    const op = filtered[i];
                                                    filtered[i] = null;
                                                    if (op.op === "delete")
                                                        store.delete(op.hash);
                                                    else {
                                                        store.put({ hash: op.hash, abiKey: op.abiKey || "", bytes: op.bytes });
                                                        op.bytes = null;
                                                    }
                                                }
                                                if (typeof tx.commit === "function")
                                                    tx.commit();
                                            }
                                            catch {
                                                rollbackSeen(chunkHashes);
                                                if (dbs.get(dbName) === hostEntry)
                                                    dbs.delete(dbName);
                                            }
                                        }
                                        filtered.length = 0;
                                    };
                                    batch.ops = null;
                                    if (hostEntry.db)
                                        submitHostBatch(hostEntry.db);
                                    else
                                        void hostEntry.promise.then(submitHostBatch);
                                }
                            }
                            break;
                        }
                        case "code_cache_hydrate_req": {
                            const port = message.port;
                            if (port && typeof port.postMessage === "function") {
                                const respond = (rows, mirrorEntry) => {
                                    try {
                                        if (message.supportsPacked === true && typeof SharedArrayBuffer === "function") {
                                            if (!globalThis.__fexCodeCacheHostPacked) {
                                                globalThis.__fexCodeCacheHostPacked = new Map();
                                            }
                                            let packed = globalThis.__fexCodeCacheHostPacked.get(dbName);
                                            const hasRows = Array.isArray(rows) && rows.length > 0;
                                            if (hasRows || packed?.sharedBuffer) {
                                                const rawDirtyThresh = globalThis.__fexCodeCacheHostPackedDirtyThreshold;
                                                const dirtyThresh = typeof rawDirtyThresh === "number" && Number.isFinite(rawDirtyThresh) && rawDirtyThresh >= 1 ? rawDirtyThresh : 16384;
                                                const rawRebuildTtl = globalThis.__fexCodeCacheHostPackedRebuildTtlMs;
                                                const rebuildTtlMs = typeof rawRebuildTtl === "number" && Number.isFinite(rawRebuildTtl) && rawRebuildTtl >= 0 ? rawRebuildTtl : 1800000;
                                                const nowMs = Date.now();
                                                const needRebuild = !packed
                                                    || packed.forceRebuild
                                                    || packed.dirtyOps >= dirtyThresh
                                                    || (packed.dirtyOps >= 512 && packed.count < 2048)
                                                    || ((mirrorEntry?.rows?.size || 0) >= 1024 && packed.count < 1024)
                                                    || (packed.dirtyOps > 0 && (mirrorEntry?.rows?.size || 0) >= 256 && (mirrorEntry?.rows?.size || 0) > packed.count * 2 && packed.count < 4096)
                                                    || (packed.dirtyOps > 0 && (mirrorEntry?.totalBytes || 0) >= 60 * 1024 * 1024)
                                                    || (message.rehydrate === true && packed.dirtyOps >= 1024 && (mirrorEntry?.rows?.size || 0) >= 1024 && (packed.count < 4096 || packed.dirtyOps >= 4096))
                                                    || (packed.dirtyOps > 0 && (nowMs - packed.builtAtMs) >= rebuildTtlMs);
                                                let didRebuild = false;
                                                if (needRebuild && (hasRows || (packed?.sharedBuffer && mirrorEntry && mirrorEntry.rows.size > 0))) {
                                                    const packHostCacheRows = (rowList) => {
                                                        const enc = typeof TextEncoder === "function" ? new TextEncoder() : null;
                                                        const isAscii = (s) => {
                                                            for (let j = 0; j < s.length; j++) {
                                                                if (s.charCodeAt(j) >= 0x80) return false;
                                                            }
                                                            return true;
                                                        };
                                                        const n = rowList.length;
                                                        const validHashes = new Array(n);
                                                        const validAbis = new Array(n);
                                                        const validBytes = new Array(n);
                                                        const packedHashes = new Map();
                                                        let totalBytes = 16;
                                                        let validCount = 0;
                                                        for (let i = 0; i < n; i++) {
                                                            const r = rowList[i];
                                                            const rb = r?.bytes instanceof Uint8Array ? r.bytes : r?.bytes instanceof ArrayBuffer ? new Uint8Array(r.bytes) : null;
                                                            if (!r?.hash || !rb)
                                                                continue;
                                                            const hs = typeof r.hash === "string" ? r.hash : String(r.hash);
                                                            const hb = isAscii(hs) ? hs : (enc ? enc.encode(hs) : hs);
                                                            const hLen = typeof hb === "string" ? hb.length : hb.byteLength;
                                                            const as = r.abiKey ? (typeof r.abiKey === "string" ? r.abiKey : String(r.abiKey)) : "";
                                                            packedHashes.set(hs, as);
                                                            const ab = as ? (isAscii(as) ? as : (enc ? enc.encode(as) : as)) : "";
                                                            const abLen = typeof ab === "string" ? ab.length : ab.byteLength;
                                                            const recBytes = (12 + hLen + abLen + rb.byteLength + 3) & ~3;
                                                            validHashes[validCount] = hb;
                                                            validAbis[validCount] = ab;
                                                            validBytes[validCount] = rb;
                                                            validCount += 1;
                                                            totalBytes += recBytes;
                                                        }
                                                        const rawMaxBytes = globalThis.__fexCodeCacheHostPackedMaxBytes;
                                                        const maxByteLength = typeof rawMaxBytes === "number" && Number.isFinite(rawMaxBytes) && rawMaxBytes >= totalBytes
                                                            ? Math.floor(rawMaxBytes)
                                                            : Math.max(totalBytes, 512 * 1024 * 1024);
                                                        let sab;
                                                        if (maxByteLength > totalBytes) {
                                                            try {
                                                                sab = new SharedArrayBuffer(totalBytes, { maxByteLength });
                                                            }
                                                            catch {
                                                                sab = new SharedArrayBuffer(totalBytes);
                                                            }
                                                        }
                                                        else {
                                                            sab = new SharedArrayBuffer(totalBytes);
                                                        }
                                                        const u8 = new Uint8Array(sab);
                                                        const dv = new DataView(sab);
                                                        dv.setUint32(0, 0x46455843, true);
                                                        dv.setUint32(4, 1, true);
                                                        dv.setUint32(8, validCount, true);
                                                        dv.setUint32(12, 0, true);
                                                        let off = 16;
                                                        for (let i = 0; i < validCount; i++) {
                                                            const hb = validHashes[i];
                                                            const ab = validAbis[i];
                                                            const rb = validBytes[i];
                                                            validHashes[i] = null;
                                                            validAbis[i] = null;
                                                            validBytes[i] = null;
                                                            const hLen = typeof hb === "string" ? hb.length : hb.byteLength;
                                                            const abLen = typeof ab === "string" ? ab.length : ab.byteLength;
                                                            dv.setUint32(off, hLen, true);
                                                            dv.setUint32(off + 4, abLen, true);
                                                            dv.setUint32(off + 8, rb.byteLength, true);
                                                            off += 12;
                                                            if (typeof hb === "string") {
                                                                for (let j = 0; j < hLen; j++) u8[off + j] = hb.charCodeAt(j) & 0x7f;
                                                            }
                                                            else {
                                                                u8.set(hb, off);
                                                            }
                                                            off += hLen;
                                                            if (abLen > 0) {
                                                                if (typeof ab === "string") {
                                                                    for (let j = 0; j < abLen; j++) u8[off + j] = ab.charCodeAt(j) & 0x7f;
                                                                }
                                                                else {
                                                                    u8.set(ab, off);
                                                                }
                                                                off += abLen;
                                                            }
                                                            u8.set(rb, off);
                                                            off += rb.byteLength;
                                                            off = (off + 3) & ~3;
                                                        }
                                                        validHashes.length = 0;
                                                        validAbis.length = 0;
                                                        validBytes.length = 0;
                                                        return { sharedBuffer: sab, maxByteLength: sab.maxByteLength ?? totalBytes, count: validCount, writeOffset: totalBytes, packedHashes, builtAtMs: nowMs, dirtyOps: 0, forceRebuild: false, deltaHashes: new Set(), deletedHashes: new Set() };
                                                    };
                                                    let appendedInPlace = false;
                                                    if (
                                                        !hasRows
                                                        && !packed?.forceRebuild
                                                        && packed?.sharedBuffer?.growable === true
                                                        && typeof packed.sharedBuffer.grow === "function"
                                                        && (!packed.deletedHashes || packed.deletedHashes.size === 0)
                                                        && mirrorEntry
                                                        && mirrorEntry.rows.size > 0
                                                        && packed.packedHashes
                                                        && Number.isSafeInteger(packed.writeOffset)
                                                    ) {
                                                        const enc = typeof TextEncoder === "function" ? new TextEncoder() : null;
                                                        const isAscii = (s) => {
                                                            for (let j = 0; j < s.length; j++) {
                                                                if (s.charCodeAt(j) >= 0x80) return false;
                                                            }
                                                            return true;
                                                        };
                                                        let canAppend = true;
                                                        let appendBytes = 0;
                                                        const appendRows = [];
                                                        for (const [mh, mr] of mirrorEntry.rows) {
                                                            const rb = mr?.bytes instanceof Uint8Array ? mr.bytes : mr?.bytes instanceof ArrayBuffer ? new Uint8Array(mr.bytes) : null;
                                                            if (!mh || !rb || rb.byteLength === 0)
                                                                continue;
                                                            const hs = typeof mh === "string" ? mh : String(mh);
                                                            const as = mr.abiKey ? (typeof mr.abiKey === "string" ? mr.abiKey : String(mr.abiKey)) : "";
                                                            if (packed.packedHashes.has(hs)) {
                                                                if (packed.packedHashes.get(hs) === as) {
                                                                    continue;
                                                                }
                                                                canAppend = false;
                                                                break;
                                                            }
                                                            const hb = isAscii(hs) ? hs : (enc ? enc.encode(hs) : hs);
                                                            const hLen = typeof hb === "string" ? hb.length : hb.byteLength;
                                                            const ab = as ? (isAscii(as) ? as : (enc ? enc.encode(as) : as)) : "";
                                                            const abLen = typeof ab === "string" ? ab.length : ab.byteLength;
                                                            const recBytes = (12 + hLen + abLen + rb.byteLength + 3) & ~3;
                                                            appendRows.push({ hs, as, hb, hLen, ab, abLen, rb });
                                                            appendBytes += recBytes;
                                                        }
                                                        if (canAppend && appendRows.length === 0) {
                                                            packed.builtAtMs = nowMs;
                                                            packed.dirtyOps = 0;
                                                            packed.forceRebuild = false;
                                                            packed.deltaHashes?.clear();
                                                            mirrorEntry.rows.clear();
                                                            mirrorEntry.totalBytes = 0;
                                                            hStats.lastRowCount = packed.count;
                                                            didRebuild = true;
                                                            appendedInPlace = true;
                                                        }
                                                        else if (canAppend && appendRows.length > 0 && packed.writeOffset + appendBytes <= packed.maxByteLength) {
                                                            const pSab = packed.sharedBuffer;
                                                            const newTotalBytes = packed.writeOffset + appendBytes;
                                                            pSab.grow(newTotalBytes);
                                                            const pU8 = new Uint8Array(pSab);
                                                            const pDv = new DataView(pSab);
                                                            let off = packed.writeOffset;
                                                            for (let i = 0; i < appendRows.length; i++) {
                                                                const item = appendRows[i];
                                                                pDv.setUint32(off, item.hLen, true);
                                                                pDv.setUint32(off + 4, item.abLen, true);
                                                                pDv.setUint32(off + 8, item.rb.byteLength, true);
                                                                off += 12;
                                                                if (typeof item.hb === "string") {
                                                                    for (let j = 0; j < item.hLen; j++) pU8[off + j] = item.hb.charCodeAt(j) & 0x7f;
                                                                }
                                                                else {
                                                                    pU8.set(item.hb, off);
                                                                }
                                                                off += item.hLen;
                                                                if (item.abLen > 0) {
                                                                    if (typeof item.ab === "string") {
                                                                        for (let j = 0; j < item.abLen; j++) pU8[off + j] = item.ab.charCodeAt(j) & 0x7f;
                                                                    }
                                                                    else {
                                                                        pU8.set(item.ab, off);
                                                                    }
                                                                    off += item.abLen;
                                                                }
                                                                pU8.set(item.rb, off);
                                                                off += item.rb.byteLength;
                                                                off = (off + 3) & ~3;
                                                                packed.packedHashes.set(item.hs, item.as);
                                                            }
                                                            const newCount = packed.count + appendRows.length;
                                                            pDv.setUint32(8, newCount, true);
                                                            packed.count = newCount;
                                                            packed.writeOffset = off;
                                                            packed.builtAtMs = nowMs;
                                                            packed.dirtyOps = 0;
                                                            packed.forceRebuild = false;
                                                            packed.deltaHashes?.clear();
                                                            mirrorEntry.rows.clear();
                                                            mirrorEntry.totalBytes = 0;
                                                            hStats.packedAppends = (hStats.packedAppends || 0) + 1;
                                                            hStats.lastRowCount = packed.count;
                                                            didRebuild = true;
                                                            appendedInPlace = true;
                                                        }
                                                    }
                                                    if (!appendedInPlace) {
                                                    let rowsToPack = rows;
                                                    let mergedMap = null;
                                                    if (!hasRows && packed?.sharedBuffer && mirrorEntry && mirrorEntry.rows.size > 0) {
                                                        mergedMap = new Map();
                                                        const pSab = packed.sharedBuffer;
                                                        const pU8 = new Uint8Array(pSab);
                                                        const pDv = new DataView(pSab);
                                                        if (pU8.byteLength >= 16 && pDv.getUint32(0, true) === 0x46455843 && pDv.getUint32(4, true) === 1) {
                                                            const pCount = Math.min(packed.count >>> 0, pDv.getUint32(8, true));
                                                            const pDec = typeof TextDecoder === "function" ? new TextDecoder() : null;
                                                            const decStr = (s, l) => {
                                                                if (l === 0) return "";
                                                                let out = "";
                                                                for (let j = 0; j < l; j++) {
                                                                    const c = pU8[s + j];
                                                                    if (c >= 0x80 && pDec) return pDec.decode(pU8.slice(s, s + l));
                                                                    out += String.fromCharCode(c);
                                                                }
                                                                return out;
                                                            };
                                                            let pOff = 16;
                                                            for (let pi = 0; pi < pCount && pOff + 12 <= pU8.byteLength; pi++) {
                                                                const hl = pDv.getUint32(pOff, true);
                                                                const al = pDv.getUint32(pOff + 4, true);
                                                                const bl = pDv.getUint32(pOff + 8, true);
                                                                pOff += 12;
                                                                if (pOff + hl + al + bl > pU8.byteLength) break;
                                                                const ph = decStr(pOff, hl);
                                                                pOff += hl;
                                                                const pa = decStr(pOff, al);
                                                                pOff += al;
                                                                const pb = pU8.subarray(pOff, pOff + bl);
                                                                pOff = (pOff + bl + 3) & ~3;
                                                                if (ph && (!packed.deletedHashes || !packed.deletedHashes.has(ph))) {
                                                                    mergedMap.set(ph, { hash: ph, abiKey: pa, bytes: pb });
                                                                }
                                                            }
                                                        }
                                                        for (const [mh, mr] of mirrorEntry.rows) {
                                                            if (mr && mr.bytes && mr.bytes.byteLength > 0) {
                                                                mergedMap.set(mh, mr);
                                                            }
                                                        }
                                                        rowsToPack = Array.from(mergedMap.values());
                                                    }
                                                    const prevPacked = packed;
                                                    packed = packHostCacheRows(rowsToPack);
                                                    rowsToPack = null;
                                                    if (mergedMap) {
                                                        mergedMap.clear();
                                                        mergedMap = null;
                                                    }
                                                    globalThis.__fexCodeCacheHostPacked.set(dbName, packed);
                                                    if (prevPacked && prevPacked !== packed) {
                                                        prevPacked.sharedBuffer = null;
                                                        prevPacked.deltaHashes?.clear();
                                                        prevPacked.deletedHashes?.clear();
                                                        prevPacked.packedHashes?.clear();
                                                    }
                                                    hStats.packedRebuilds = (hStats.packedRebuilds || 0) + 1;
                                                    hStats.lastRowCount = packed.count;
                                                    didRebuild = true;
                                                    if (mirrorEntry && mirrorEntry.rows.size > 0) {
                                                        mirrorEntry.rows.clear();
                                                        mirrorEntry.totalBytes = 0;
                                                    }
                                                    }
                                                    const curHp = globalThis.__fexCodeCacheHostHydratePromises?.get(dbName);
                                                    if (curHp && !curHp.__fexPackedBacked) {
                                                        const compactSentinel = Promise.resolve([]);
                                                        compactSentinel.__fexPackedBacked = true;
                                                        compactSentinel.__fexPackedOwnerId = curHp.__fexHydrateId;
                                                        globalThis.__fexCodeCacheHostHydratePromises.set(dbName, compactSentinel);
                                                    }
                                                    const modMap = globalThis.__fexCodeCacheHostCompiledModules?.get(dbName);
                                                    const compiledList = message.supportsCompiledModules === true && modMap && modMap.size > 0
                                                        ? (modMap.__cachedEntries ?? (modMap.__cachedEntries = Array.from(modMap.entries())))
                                                        : null;
                                                    const payload = { sharedBuffer: packed.sharedBuffer, count: packed.count };
                                                    try {
                                                        port.postMessage(compiledList ? { ...payload, compiledModules: compiledList } : payload);
                                                        if (compiledList)
                                                            hStats.compiledModuleShares = (hStats.compiledModuleShares || 0) + 1;
                                                    }
                                                    catch {
                                                        if (compiledList)
                                                            hStats.compiledModuleFallbacks = (hStats.compiledModuleFallbacks || 0) + 1;
                                                        port.postMessage(payload);
                                                    }
                                                }
                                                if (!didRebuild) {
                                                    let deltaRows = null;
                                                    if (packed.deltaHashes && packed.deltaHashes.size > 0 && mirrorEntry && mirrorEntry.rows.size > 0) {
                                                        deltaRows = [];
                                                        for (const dh of packed.deltaHashes) {
                                                            const dr = mirrorEntry.rows.get(dh);
                                                            if (dr && dr.bytes && dr.bytes.byteLength > 0) {
                                                                deltaRows.push(dr);
                                                            }
                                                        }
                                                        if (deltaRows.length === 0)
                                                            deltaRows = null;
                                                    }
                                                    const modMap = globalThis.__fexCodeCacheHostCompiledModules?.get(dbName);
                                                    const compiledList = message.supportsCompiledModules === true && modMap && modMap.size > 0
                                                        ? (modMap.__cachedEntries ?? (modMap.__cachedEntries = Array.from(modMap.entries())))
                                                        : null;
                                                    const payload = deltaRows ? { sharedBuffer: packed.sharedBuffer, count: packed.count, deltaRows } : { sharedBuffer: packed.sharedBuffer, count: packed.count };
                                                    try {
                                                        port.postMessage(compiledList ? { ...payload, compiledModules: compiledList } : payload);
                                                        if (compiledList)
                                                            hStats.compiledModuleShares = (hStats.compiledModuleShares || 0) + 1;
                                                    }
                                                    catch {
                                                        if (compiledList)
                                                            hStats.compiledModuleFallbacks = (hStats.compiledModuleFallbacks || 0) + 1;
                                                        port.postMessage(payload);
                                                    }
                                                }
                                            }
                                            else {
                                                port.postMessage({ rows });
                                            }
                                        }
                                        else {
                                            port.postMessage({ rows });
                                        }
                                    }
                                    catch { }
                                    finally {
                                        try {
                                            port.close?.();
                                        }
                                        catch { }
                                    }
                                };
                                if (typeof indexedDB === "undefined" || typeof indexedDB.open !== "function") {
                                    respond(null);
                                    break;
                                }
                                const dbName = message.dbName || "fex-wasm-code-cache";
                                if (!globalThis.__fexCodeCacheHostDbs) {
                                    globalThis.__fexCodeCacheHostDbs = new Map();
                                }
                                if (!globalThis.__fexCodeCacheHostHydratePromises) {
                                    globalThis.__fexCodeCacheHostHydratePromises = new Map();
                                }
                                if (!globalThis.__fexCodeCacheHostHydrateTimers) {
                                    globalThis.__fexCodeCacheHostHydrateTimers = new Map();
                                }
                                if (!globalThis.__fexCodeCacheHostHydrateStats) {
                                    globalThis.__fexCodeCacheHostHydrateStats = {
                                        requests: 0,
                                        idbReads: 0,
                                        sharedHits: 0,
                                        errors: 0,
                                        ttlEvictions: 0,
                                        lastRowCount: 0,
                                        lastHydrateMs: 0,
                                        packedRebuilds: 0,
                                        packedAppends: 0,
                                    };
                                }
                                if (!globalThis.__fexCodeCacheHostMirror) {
                                    globalThis.__fexCodeCacheHostMirror = new Map();
                                }
                                const hStats = globalThis.__fexCodeCacheHostHydrateStats;
                                hStats.requests += 1;
                                if (!globalThis.__fexCloseHostCodeCache) {
                                    globalThis.__fexCloseHostCodeCache = () => {
                                        globalThis.__fexCodeCacheHostPrecompileGen = (globalThis.__fexCodeCacheHostPrecompileGen || 0) + 1;
                                        globalThis.__fexCodeCacheHostSeen?.clear();
                                        if (globalThis.__fexCodeCacheHostMirror) {
                                            for (const mEntry of globalThis.__fexCodeCacheHostMirror.values()) {
                                                mEntry?.rows?.clear();
                                                if (mEntry) mEntry.totalBytes = 0;
                                            }
                                            globalThis.__fexCodeCacheHostMirror.clear();
                                        }
                                        if (globalThis.__fexCodeCacheHostPacked) {
                                            for (const pEntry of globalThis.__fexCodeCacheHostPacked.values()) {
                                                if (pEntry) {
                                                    pEntry.sharedBuffer = null;
                                                    pEntry.deltaHashes?.clear();
                                                    pEntry.deletedHashes?.clear();
                                                    pEntry.packedHashes?.clear();
                                                }
                                            }
                                            globalThis.__fexCodeCacheHostPacked.clear();
                                        }
                                        if (globalThis.__fexCodeCacheHostCompiledModules) {
                                            for (const modMap of globalThis.__fexCodeCacheHostCompiledModules.values()) {
                                                if (modMap) modMap.__cachedEntries = null;
                                                modMap?.__hits?.clear();
                                                modMap?.clear();
                                            }
                                            globalThis.__fexCodeCacheHostCompiledModules.clear();
                                        }
                                        globalThis.__fexCodeCacheHostHydratePromises?.clear();
                                        const hTimers = globalThis.__fexCodeCacheHostHydrateTimers;
                                        if (hTimers) {
                                            for (const t of hTimers.values()) {
                                                clearTimeout(t);
                                            }
                                            hTimers.clear();
                                        }
                                        const dbs = globalThis.__fexCodeCacheHostDbs;
                                        if (!dbs)
                                            return;
                                        for (const entry of dbs.values()) {
                                            try {
                                                entry.db?.close?.();
                                            }
                                            catch { }
                                        }
                                        dbs.clear();
                                        if (typeof ArrayBuffer === "function" && typeof ArrayBuffer.prototype.transfer === "function") {
                                            try {
                                                new ArrayBuffer(64 * 1024 * 1024).transfer(0);
                                            }
                                            catch { }
                                        }
                                    };
                                }
                                const hydratePromises = globalThis.__fexCodeCacheHostHydratePromises;
                                let hydratePromise = hydratePromises.get(dbName);
                                if (hydratePromise && message.supportsPacked === true && typeof SharedArrayBuffer === "function") {
                                    const fastPacked = globalThis.__fexCodeCacheHostPacked?.get(dbName);
                                    if (fastPacked) {
                                        const rawDirtyThresh = globalThis.__fexCodeCacheHostPackedDirtyThreshold;
                                        const dirtyThresh = typeof rawDirtyThresh === "number" && Number.isFinite(rawDirtyThresh) && rawDirtyThresh >= 1 ? rawDirtyThresh : 16384;
                                        const rawRebuildTtl = globalThis.__fexCodeCacheHostPackedRebuildTtlMs;
                                        const rebuildTtlMs = typeof rawRebuildTtl === "number" && Number.isFinite(rawRebuildTtl) && rawRebuildTtl >= 0 ? rawRebuildTtl : 1800000;
                                        const nowMs = Date.now();
                                        const mirrorEntry = globalThis.__fexCodeCacheHostMirror?.get(dbName);
                                        const needRebuild = fastPacked.forceRebuild
                                            || fastPacked.dirtyOps >= dirtyThresh
                                            || (fastPacked.dirtyOps >= 512 && fastPacked.count < 2048)
                                            || ((mirrorEntry?.rows?.size || 0) >= 1024 && fastPacked.count < 1024)
                                            || (fastPacked.dirtyOps > 0 && (mirrorEntry?.rows?.size || 0) >= 256 && (mirrorEntry?.rows?.size || 0) > fastPacked.count * 2 && fastPacked.count < 4096)
                                            || (fastPacked.dirtyOps > 0 && (mirrorEntry?.totalBytes || 0) >= 60 * 1024 * 1024)
                                            || (message.rehydrate === true && fastPacked.dirtyOps >= 1024 && (mirrorEntry?.rows?.size || 0) >= 1024 && (fastPacked.count < 4096 || fastPacked.dirtyOps >= 4096))
                                            || (fastPacked.dirtyOps > 0 && (nowMs - fastPacked.builtAtMs) >= rebuildTtlMs);
                                        if (!needRebuild) {
                                            hStats.sharedHits += 1;
                                            let deltaRows = null;
                                            if (fastPacked.deltaHashes && fastPacked.deltaHashes.size > 0 && mirrorEntry && mirrorEntry.rows.size > 0) {
                                                deltaRows = [];
                                                for (const dh of fastPacked.deltaHashes) {
                                                    const dr = mirrorEntry.rows.get(dh);
                                                    if (dr && dr.bytes && dr.bytes.byteLength > 0) {
                                                        deltaRows.push(dr);
                                                    }
                                                }
                                                if (deltaRows.length === 0)
                                                    deltaRows = null;
                                            }
                                            const modMap = globalThis.__fexCodeCacheHostCompiledModules?.get(dbName);
                                            const compiledList = message.supportsCompiledModules === true && modMap && modMap.size > 0
                                                ? (modMap.__cachedEntries ?? (modMap.__cachedEntries = Array.from(modMap.entries())))
                                                : null;
                                            const payload = deltaRows ? { sharedBuffer: fastPacked.sharedBuffer, count: fastPacked.count, deltaRows } : { sharedBuffer: fastPacked.sharedBuffer, count: fastPacked.count };
                                            try {
                                                port.postMessage(compiledList ? { ...payload, compiledModules: compiledList } : payload);
                                                if (compiledList)
                                                    hStats.compiledModuleShares = (hStats.compiledModuleShares || 0) + 1;
                                            }
                                            catch {
                                                if (compiledList) {
                                                    hStats.compiledModuleFallbacks = (hStats.compiledModuleFallbacks || 0) + 1;
                                                    try {
                                                        port.postMessage(payload);
                                                    }
                                                    catch { }
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                                if (hydratePromise) {
                                    hStats.sharedHits += 1;
                                } else {
                                    const tHydrateStart = typeof performance?.now === "function" ? performance.now() : Date.now();
                                    hStats.idbReads += 1;
                                    const dbs = globalThis.__fexCodeCacheHostDbs;
                                    let hostEntry = dbs.get(dbName);
                                    if (!hostEntry) {
                                        const entry = { db: null, promise: null };
                                        entry.promise = new Promise((resolve) => {
                                            try {
                                                const req = indexedDB.open(dbName, 1);
                                                req.onupgradeneeded = () => {
                                                    const db = req.result;
                                                    if (!db.objectStoreNames.contains("modules")) {
                                                        db.createObjectStore("modules", { keyPath: "hash" });
                                                    }
                                                };
                                                req.onsuccess = () => {
                                                    const db = req.result;
                                                    entry.db = db;
                                                    db.onclose = () => {
                                                        if (dbs.get(dbName) === entry)
                                                            dbs.delete(dbName);
                                                    };
                                                    db.onversionchange = () => {
                                                        try {
                                                            db.close?.();
                                                        }
                                                        catch { }
                                                        if (dbs.get(dbName) === entry)
                                                            dbs.delete(dbName);
                                                    };
                                                    resolve(db);
                                                };
                                                req.onerror = () => {
                                                    if (dbs.get(dbName) === entry)
                                                        dbs.delete(dbName);
                                                    resolve(null);
                                                };
                                                req.onblocked = () => {
                                                    if (dbs.get(dbName) === entry)
                                                        dbs.delete(dbName);
                                                    resolve(null);
                                                };
                                            }
                                            catch {
                                                if (dbs.get(dbName) === entry)
                                                    dbs.delete(dbName);
                                                resolve(null);
                                            }
                                        });
                                        dbs.set(dbName, entry);
                                        hostEntry = entry;
                                    }
                                    hydratePromise = (hostEntry.db ? Promise.resolve(hostEntry.db) : hostEntry.promise).then((db) => {
                                        if (!db) {
                                            hStats.errors += 1;
                                            if (hydratePromises.get(dbName) === hydratePromise)
                                                hydratePromises.delete(dbName);
                                            return null;
                                        }
                                        return new Promise((resolve) => {
                                            try {
                                                const tx = db.transaction("modules", "readonly");
                                                const store = tx.objectStore("modules");
                                                const req = store.getAll();
                                                req.onsuccess = () => {
                                                    const res = Array.isArray(req.result) ? req.result : [];
                                                    hStats.lastRowCount = res.length;
                                                    hStats.lastHydrateMs = Math.max(0, (typeof performance?.now === "function" ? performance.now() : Date.now()) - tHydrateStart);
                                                    resolve(res);
                                                };
                                                req.onerror = () => {
                                                    hStats.errors += 1;
                                                    if (hydratePromises.get(dbName) === hydratePromise)
                                                        hydratePromises.delete(dbName);
                                                    resolve(null);
                                                };
                                                tx.onerror = () => {
                                                    hStats.errors += 1;
                                                    if (hydratePromises.get(dbName) === hydratePromise)
                                                        hydratePromises.delete(dbName);
                                                    resolve(null);
                                                };
                                                tx.onabort = () => {
                                                    hStats.errors += 1;
                                                    if (hydratePromises.get(dbName) === hydratePromise)
                                                        hydratePromises.delete(dbName);
                                                    resolve(null);
                                                };
                                            }
                                            catch {
                                                hStats.errors += 1;
                                                if (hydratePromises.get(dbName) === hydratePromise)
                                                    hydratePromises.delete(dbName);
                                                resolve(null);
                                            }
                                        });
                                    });
                                    hydratePromise.__fexHydrateId = (globalThis.__fexCodeCacheHostHydrateSeq = (globalThis.__fexCodeCacheHostHydrateSeq || 0) + 1);
                                    hydratePromises.set(dbName, hydratePromise);
                                    void hydratePromise.then((rows) => {
                                        if (!rows || hydratePromises.get(dbName) !== hydratePromise)
                                            return;
                                        const hTimers = globalThis.__fexCodeCacheHostHydrateTimers;
                                        const prevTimer = hTimers?.get(dbName);
                                        if (prevTimer !== undefined)
                                            clearTimeout(prevTimer);
                                        const rawTtl = globalThis.__fexCodeCacheHostHydrateTtlMs;
                                        const ttlMs = typeof rawTtl === "number" && Number.isFinite(rawTtl) && rawTtl >= 0 ? rawTtl : 1800000;
                                        const timer = setTimeout(() => {
                                            if (hTimers?.get(dbName) === timer)
                                                hTimers.delete(dbName);
                                            const curHp = hydratePromises.get(dbName);
                                            if (curHp === hydratePromise || (hydratePromise.__fexHydrateId && curHp?.__fexPackedOwnerId === hydratePromise.__fexHydrateId)) {
                                                hydratePromises.delete(dbName);
                                                hStats.ttlEvictions += 1;
                                            }
                                        }, ttlMs);
                                        timer?.unref?.();
                                        hTimers?.set(dbName, timer);
                                        if (!hydratePromise.__fexPrecompileStarted && typeof WebAssembly?.compile === "function" && rows.length > 0) {
                                            hydratePromise.__fexPrecompileStarted = true;
                                            const existingModMap = globalThis.__fexCodeCacheHostCompiledModules?.get(dbName);
                                            const rawMaxPre = globalThis.__fexCodeCacheHostPrecompileMax;
                                            const maxPre = typeof rawMaxPre === "number" && Number.isFinite(rawMaxPre) && rawMaxPre >= 0 ? Math.floor(rawMaxPre) : 2048;
                                            const gen = globalThis.__fexCodeCacheHostPrecompileGen || 0;
                                            if (maxPre > 0 && !(existingModMap && existingModMap.size >= 1024)) {
                                                const ranked = [];
                                                for (let idx = 0; idx < rows.length; idx++) {
                                                    const r = rows[idx];
                                                    if (!r || !r.hash || !r.bytes)
                                                        continue;
                                                    const len = r.bytes.byteLength || 0;
                                                    if (len < 8)
                                                        continue;
                                                    const hitScore = Number.isFinite(r.hits) ? r.hits : (Number.isFinite(r.hitCount) ? r.hitCount : 0);
                                                    if (hitScore <= 0 && len > 16384)
                                                        continue;
                                                    ranked.push({ r, hits: hitScore > 0 ? hitScore : 0, len, idx });
                                                }
                                                rows = null;
                                                ranked.sort((a, b) => {
                                                    if (b.hits !== a.hits) return b.hits - a.hits;
                                                    if (a.len !== b.len) return a.len - b.len;
                                                    const ah = String(a.r.hash || "");
                                                    const bh = String(b.r.hash || "");
                                                    if (ah !== bh) return ah < bh ? -1 : 1;
                                                    return b.idx - a.idx;
                                                });
                                                if (ranked.length > maxPre)
                                                    ranked.length = maxPre;
                                                const tPrecompileStart = typeof performance?.now === "function" ? performance.now() : Date.now();
                                                void (async () => {
                                                    if (!globalThis.__fexCodeCacheHostCompiledModules) {
                                                        globalThis.__fexCodeCacheHostCompiledModules = new Map();
                                                    }
                                                    let modMap = globalThis.__fexCodeCacheHostCompiledModules.get(dbName);
                                                    if (!modMap) {
                                                        modMap = new Map();
                                                        globalThis.__fexCodeCacheHostCompiledModules.set(dbName, modMap);
                                                    }
                                                    const rawMaxMods = globalThis.__fexCodeCacheHostMaxCompiledModules;
                                                    const maxMods = typeof rawMaxMods === "number" && Number.isFinite(rawMaxMods) && rawMaxMods >= 1 ? Math.floor(rawMaxMods) : 32768;
                                                    for (let i = 0; i < ranked.length; i += 2) {
                                                        if ((globalThis.__fexCodeCacheHostPrecompileGen || 0) !== gen || modMap.size >= maxMods) {
                                                            ranked.length = 0;
                                                            return;
                                                        }
                                                        const batchPromises = [];
                                                        let addedInBatch = false;
                                                        for (let j = i; j < i + 2 && j < ranked.length; j++) {
                                                            const rowItem = ranked[j];
                                                            const r = rowItem?.r;
                                                            const hitScore = rowItem?.hits || 0;
                                                            ranked[j] = null;
                                                            if (!r || !r.hash || !r.bytes)
                                                                continue;
                                                            const key = r.abiKey ? `${r.abiKey}:${r.hash}` : r.hash;
                                                            if (modMap.has(key))
                                                                continue;
                                                            let src = r.bytes;
                                                            if (ArrayBuffer.isView(src)) {
                                                                src = (typeof SharedArrayBuffer === "function" && src.buffer instanceof SharedArrayBuffer)
                                                                    ? src.slice()
                                                                    : new Uint8Array(src.buffer, src.byteOffset, src.byteLength);
                                                            }
                                                            else if (!(src instanceof ArrayBuffer)) {
                                                                continue;
                                                            }
                                                            if (src.byteLength === 0)
                                                                continue;
                                                            const compilePromise = WebAssembly.compile(src).then((mod) => {
                                                                if ((globalThis.__fexCodeCacheHostPrecompileGen || 0) !== gen)
                                                                    return;
                                                                if (!modMap.has(key) && modMap.size < maxMods) {
                                                                    modMap.set(key, mod);
                                                                    addedInBatch = true;
                                                                    if (!modMap.__hits)
                                                                        modMap.__hits = new Map();
                                                                    modMap.__hits.set(key, Math.max(modMap.__hits.get(key) || 0, hitScore, 2));
                                                                    hStats.precompiledModules = (hStats.precompiledModules || 0) + 1;
                                                                }
                                                            }).catch(() => { });
                                                            src = null;
                                                            batchPromises.push(compilePromise);
                                                        }
                                                        if (batchPromises.length > 0) {
                                                            await Promise.all(batchPromises);
                                                            if (addedInBatch)
                                                                modMap.__cachedEntries = null;
                                                            if (i + 2 < ranked.length && typeof setTimeout === "function") {
                                                                await new Promise((r) => setTimeout(r, 0));
                                                            }
                                                        }
                                                    }
                                                    ranked.length = 0;
                                                    if ((globalThis.__fexCodeCacheHostPrecompileGen || 0) === gen) {
                                                        hStats.precompileMs = Math.max(0, (typeof performance?.now === "function" ? performance.now() : Date.now()) - tPrecompileStart);
                                                    }
                                                })();
                                            }
                                        }
                                    });
                                }
                                void hydratePromise.then((baseRows) => {
                                    const mirrorEntry = globalThis.__fexCodeCacheHostMirror?.get(dbName);
                                    let effectiveBase = baseRows;
                                    if ((!Array.isArray(effectiveBase) || effectiveBase.length === 0) && hydratePromise.__fexPackedBacked) {
                                        const curPacked = globalThis.__fexCodeCacheHostPacked?.get(dbName);
                                        let skipUnpackForAppend = false;
                                        if (
                                            !curPacked?.forceRebuild
                                            && curPacked?.sharedBuffer?.growable === true
                                            && typeof curPacked.sharedBuffer.grow === "function"
                                            && (!curPacked.deletedHashes || curPacked.deletedHashes.size === 0)
                                            && mirrorEntry
                                            && mirrorEntry.rows.size > 0
                                            && curPacked.packedHashes
                                            && Number.isSafeInteger(curPacked.writeOffset)
                                        ) {
                                            let appendEst = 0;
                                            let noOverwrite = true;
                                            for (const [mh, mr] of mirrorEntry.rows) {
                                                const rbLen = mr?.bytes?.byteLength || 0;
                                                if (!mh || rbLen === 0) continue;
                                                const hs = typeof mh === "string" ? mh : String(mh);
                                                const as = mr.abiKey ? (typeof mr.abiKey === "string" ? mr.abiKey : String(mr.abiKey)) : "";
                                                if (curPacked.packedHashes.has(hs)) {
                                                    if (curPacked.packedHashes.get(hs) === as) {
                                                        continue;
                                                    }
                                                    noOverwrite = false;
                                                    break;
                                                }
                                                const asLen = as ? as.length * 3 : 0;
                                                appendEst += (12 + hs.length * 3 + asLen + rbLen + 3) & ~3;
                                            }
                                            if (noOverwrite && curPacked.writeOffset + appendEst <= curPacked.maxByteLength) {
                                                skipUnpackForAppend = true;
                                            }
                                        }
                                        if (skipUnpackForAppend) {
                                            respond([], mirrorEntry);
                                            effectiveBase = null;
                                            baseRows = null;
                                            return;
                                        }
                                        if (curPacked?.sharedBuffer && curPacked.count > 0) {
                                            const sab = curPacked.sharedBuffer;
                                            const u8 = new Uint8Array(sab);
                                            const dv = new DataView(sab);
                                            if (u8.byteLength >= 16 && dv.getUint32(0, true) === 0x46455843 && dv.getUint32(4, true) === 1) {
                                                const rowCount = Math.min(curPacked.count >>> 0, dv.getUint32(8, true));
                                                const dec = typeof TextDecoder === "function" ? new TextDecoder() : null;
                                                const decAscii = (start, len) => {
                                                    if (len === 0) return "";
                                                    let s = "";
                                                    for (let k = 0; k < len; k++) {
                                                        const c = u8[start + k];
                                                        if (c >= 0x80 && dec) return dec.decode(u8.slice(start, start + len));
                                                        s += String.fromCharCode(c);
                                                    }
                                                    return s;
                                                };
                                                const unpacked = [];
                                                let off = 16;
                                                for (let k = 0; k < rowCount && off + 12 <= u8.byteLength; k++) {
                                                    const hLen = dv.getUint32(off, true);
                                                    const aLen = dv.getUint32(off + 4, true);
                                                    const bLen = dv.getUint32(off + 8, true);
                                                    off += 12;
                                                    if (off + hLen + aLen + bLen > u8.byteLength) break;
                                                    const hash = decAscii(off, hLen);
                                                    off += hLen;
                                                    const abiKey = aLen > 0 ? decAscii(off, aLen) : "";
                                                    off += aLen;
                                                    const bytes = u8.subarray(off, off + bLen);
                                                    off = (off + bLen + 3) & ~3;
                                                    if (hash && !curPacked.deletedHashes?.has(hash)) {
                                                        unpacked.push({ hash, abiKey, bytes });
                                                    }
                                                }
                                                effectiveBase = unpacked;
                                            }
                                        }
                                    }
                                    if (!mirrorEntry || mirrorEntry.rows.size === 0) {
                                        respond(effectiveBase, mirrorEntry);
                                        effectiveBase = null;
                                        baseRows = null;
                                        return;
                                    }
                                    if (!Array.isArray(effectiveBase) || effectiveBase.length === 0) {
                                        const mRows = Array.from(mirrorEntry.rows.values());
                                        hStats.lastRowCount = mRows.length;
                                        respond(mRows, mirrorEntry);
                                        effectiveBase = null;
                                        baseRows = null;
                                        return;
                                    }
                                    const merged = [];
                                    const seenMerge = new Set();
                                    for (const mr of mirrorEntry.rows.values()) {
                                        if (mr?.hash && !seenMerge.has(mr.hash)) {
                                            seenMerge.add(mr.hash);
                                            merged.push(mr);
                                        }
                                    }
                                    for (let i = effectiveBase.length - 1; i >= 0 && merged.length < 65536; i--) {
                                        const br = effectiveBase[i];
                                        if (br?.hash && !seenMerge.has(br.hash)) {
                                            seenMerge.add(br.hash);
                                            merged.push(br);
                                        }
                                    }
                                    merged.reverse();
                                    hStats.lastRowCount = merged.length;
                                    respond(merged, mirrorEntry);
                                    merged.length = 0;
                                    seenMerge.clear();
                                    effectiveBase = null;
                                    baseRows = null;
                                });
                            }
                            break;
                        }
                        case "code_cache_module_share": {
                            const dbName = typeof message.dbName === "string" && message.dbName ? message.dbName : "fex-wasm-code-cache";
                            if (!globalThis.__fexCodeCacheHostCompiledModules) {
                                globalThis.__fexCodeCacheHostCompiledModules = new Map();
                            }
                            let modMap = globalThis.__fexCodeCacheHostCompiledModules.get(dbName);
                            if (!modMap) {
                                modMap = new Map();
                                globalThis.__fexCodeCacheHostCompiledModules.set(dbName, modMap);
                            }
                            if (!modMap.__hits)
                                modMap.__hits = new Map();
                            const modHits = modMap.__hits;
                            const rawMaxMods = globalThis.__fexCodeCacheHostMaxCompiledModules;
                            const maxMods = typeof rawMaxMods === "number" && Number.isFinite(rawMaxMods) && rawMaxMods >= 1 ? Math.floor(rawMaxMods) : 32768;
                            const recordMod = (hash, mod) => {
                                if (!hash || !(mod instanceof WebAssembly.Module))
                                    return;
                                modHits.set(hash, (modHits.get(hash) || 0) + 1);
                                if (modMap.has(hash)) {
                                    modMap.delete(hash);
                                }
                                else if (modMap.size >= maxMods) {
                                    let victim;
                                    let victimHits = Infinity;
                                    let probed = 0;
                                    for (const k of modMap.keys()) {
                                        const h = modHits.get(k) || 0;
                                        if (h < victimHits) {
                                            victim = k;
                                            victimHits = h;
                                            if (h <= 1)
                                                break;
                                        }
                                        if (++probed >= 16)
                                            break;
                                    }
                                    if (victim !== undefined) {
                                        modMap.delete(victim);
                                        modHits.delete(victim);
                                    }
                                }
                                modMap.set(hash, mod);
                                modMap.__cachedEntries = null;
                            };
                            if (Array.isArray(message.modules)) {
                                for (let i = 0; i < message.modules.length; i++) {
                                    const pair = message.modules[i];
                                    if (Array.isArray(pair) && pair.length >= 2)
                                        recordMod(pair[0], pair[1]);
                                }
                            }
                            else {
                                recordMod(message.hash, message.module);
                            }
                            break;
                        }
"""
    return code_cache_put_case


def _code_cache_stats_case_source(round_scoped=False):
    sink_call = "sink?.(message, context.round);" if round_scoped else "sink?.(message);"
    return (
        """                        case "code_cache_stats": {
                            const sink = globalThis.__fexCodeCacheSink ?? globalThis.__fexDisplaySink;
                            """
        + sink_call
        + """
                            break;
                        }
"""
    )


def patch_compiled_index_js(index_text):
    generic_worker_runtime = 'case "worker_extension":' in index_text
    if generic_worker_runtime:
        if 'raw?.type === "worker_extension" && raw.provider === "code-arena"' in index_text:
            raise ValueError(
                "generic Worker runtime contains a stale private envelope rewrite; rebuild from unpatched distro sources"
            )
        # Generic providers already deliver their payload through bootMachine's
        # onWorkerMessage callback. Keep the main switch free of private cache
        # routing; the private CodeCacheHost module handles that provider.
        patched = _upgrade_index_gpu_routing(_upgrade_index_audio_registry(index_text))
        return patched, patched != index_text
    normalized_envelope = False
    if 'case "code_cache_stats":' in index_text and "__fexCodeCacheHostDbs" in index_text and "op.bytes = null;" in index_text and "code_cache_hydrate_req" in index_text and "__fexCodeCacheHostHydrateTtlMs" in index_text and "__fexCodeCacheHostHydrateStats" in index_text and "__fexCodeCacheHostMirror" in index_text and "packHostCacheRows" in index_text and "hasRows || packed?.sharedBuffer" in index_text and "__fexCodeCacheHostPackedDirtyThreshold" in index_text and "rawDirtyThresh : 16384" in index_text and "deletedHashes?.size || 0) >= 8192" in index_text and "Math.floor(rawMaxPre) : 2048" in index_text and "Math.floor(rawMaxMods) : 32768" in index_text and "rawRebuildTtl : 1800000" in index_text and "rawTtl : 1800000" in index_text and "__fexCodeCacheHostCompiledModules" in index_text and "modMap.__hits" in index_text and "hitScore, 2" in index_text and "fastPacked.count < 1024" in index_text and "maxByteLength" in index_text and "__fexCodeCacheHostPrecompileGen" in index_text and "precompileMs" in index_text and "b.hits !== a.hits" in index_text and "a.len - b.len" in index_text and "existingModMap.size >= 1024" in index_text and "i += 2" in index_text and "__fexPackedOwnerId" in index_text and "ranked[j] = null;" in index_text and "ranked.length = 0;" in index_text and "prevPacked.sharedBuffer = null;" in index_text and "modMap?.__hits?.clear();" in index_text and "mirrorEntry?.rows?.size || 0) >= 256" in index_text and "message.rehydrate === true" in index_text and "(packed.count < 4096 || packed.dirtyOps >= 4096)" in index_text and "(fastPacked.count < 4096 || fastPacked.dirtyOps >= 4096)" in index_text and ("const workers = new Set();" not in index_text or "fex_audio_registry_sab" in index_text) and ('case "audio_close": {' not in index_text or 'case "audio_open":' in index_text) and ('gpuServiceWorker = new Worker(' not in index_text or 'gpuWorkerUrl.searchParams.set("gpuTrace", "1")' in index_text) and ('message.type === "gpu_frame_bitmap"' not in index_text or 'message.type === "gpu_trace"' in index_text) and ('case "gpu_frame_bitmap": {' not in index_text or 'case "gpu_trace":' in index_text) and "seen.size < 65536" in index_text and "Math.max(totalBytes, 512 * 1024 * 1024)" in index_text and "merged.length < 65536" in index_text:
        return index_text, normalized_envelope
    code_cache_put_case = _code_cache_put_case_source()

    if 'case "code_cache_put":' in index_text:
        old_start = index_text.index('                        case "code_cache_put": {')
        stats_idx = index_text.index('                        case "code_cache_stats": {', old_start)
        return _upgrade_index_gpu_routing(_upgrade_index_audio_registry(index_text[:old_start] + code_cache_put_case + index_text[stats_idx:])), True
    if 'case "code_cache_stats":' in index_text:
        stats_anchor = '                        case "code_cache_stats": {'
        return _upgrade_index_gpu_routing(_upgrade_index_audio_registry(index_text.replace(stats_anchor, code_cache_put_case + stats_anchor, 1))), True
    worker_exit_anchor = '                        case "worker_exit": {'
    if worker_exit_anchor not in index_text:
        raise ValueError("index.js missing worker_exit switch case anchor")
    patched = index_text.replace(
        worker_exit_anchor,
        code_cache_put_case + _code_cache_stats_case_source() + worker_exit_anchor,
        1,
    )
    return _upgrade_index_gpu_routing(_upgrade_index_audio_registry(patched)), True


def code_cache_host_module_source():
    """Render the private provider callback adapter from the shared cache cases."""
    return (
        "// SPDX-License-Identifier: MIT\n"
        "export function handleCodeCacheHostMessage(message, context = {}) {\n"
        "  if (!message || typeof message.type !== \"string\") return false;\n"
        "  switch (message.type) {\n"
        + _code_cache_put_case_source()
        + _code_cache_stats_case_source(round_scoped=True)
        + "    default: return false;\n"
        + "  }\n"
        + "  return true;\n"
        + "}\n"
    )


def sync_runtime_dir(args):
    runtime_dir = args.sync_runtime_dir
    if runtime_dir.is_symlink() or not runtime_dir.is_dir():
        raise ValueError(f"--sync-runtime-dir must be an existing non-symlink directory: {runtime_dir}")
    resolved = runtime_dir.resolve(strict=True)
    if resolved.is_relative_to(PROJECT):
        raise ValueError("--sync-runtime-dir must point outside the source repository")

    kernel_dist = resolved / "kernel" / "dist"
    code_arena_dir = kernel_dist / "private-code-arena"
    worker_js = kernel_dist / "worker.js"
    manifest_path = resolved / "private-code-arena-build.json"
    for required in (kernel_dist, code_arena_dir):
        if not required.is_dir():
            raise ValueError(f"runtime directory missing required folder: {required}")
    for required in (worker_js, manifest_path):
        if not required.is_file():
            raise ValueError(f"runtime directory missing required file: {required}")

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(manifest, dict) or not re.fullmatch(r"[0-9a-f]{40}", str(manifest.get("distroRevision", ""))):
        raise ValueError(f"invalid distroRevision in {manifest_path}")
    manifest_helpers = sorted(set(manifest.get("helpers") or []))
    cpp = PROJECT / "Source/Interface/HLE/RuntimeImports.cpp"
    expected_helpers = sorted(set(re.findall(r'"(FEXWasm\w+)"', cpp.read_text(encoding="utf-8"))))
    if manifest_helpers != expected_helpers:
        raise ValueError(
            "private-code-arena-build.json helpers mismatch RuntimeImports.cpp; full rebuild required"
        )

    synced_files = []
    arena_targets = [code_arena_dir]
    mirrored_arena = resolved / "runtime" / "private-code-arena"
    if mirrored_arena.is_dir():
        arena_targets.append(mirrored_arena)

    arena_contents = runtime_arena_modules(code_arena_dir, manifest)
    arena_modules = list(arena_contents)
    for target_dir in arena_targets:
        for name in arena_modules:
            dest = target_dir / f"{name}.js"
            content = arena_contents[name]
            if not args.dry_run:
                dest.write_text(content, encoding="utf-8")
            synced_files.append(str(dest))

    worker_text = worker_js.read_text(encoding="utf-8")
    patched_worker, worker_patched = patch_compiled_worker_js(worker_text)
    if worker_patched:
        if not args.dry_run:
            worker_js.write_text(patched_worker, encoding="utf-8")
        synced_files.append(str(worker_js))

    index_js = kernel_dist / "index.js"
    index_patched = False
    if index_js.is_file():
        index_text = index_js.read_text(encoding="utf-8")
        patched_index, index_patched = patch_compiled_index_js(index_text)
        if index_patched:
            if not args.dry_run:
                index_js.write_text(patched_index, encoding="utf-8")
            synced_files.append(str(index_js))

    runner_src = PROJECT / "test" / "fex-browser-runner.html"
    runner_dst = resolved / "runtime" / "fex-browser-runner.html"
    runner_synced = False
    if runner_src.is_file() and runner_dst.is_file():
        if not args.dry_run:
            runner_dst.write_text(runner_src.read_text(encoding="utf-8"), encoding="utf-8")
        runner_synced = True
        synced_files.append(str(runner_dst))

    runtime_modules_synced = 0
    runtime_check_targets = []
    if not args.update_code_arena_only:
        runtime_groups = (
            ("private-display", DISP_SOURCES),
            ("private-audio", AUDIO_SOURCES),
            ("private-gpu", GPU_SOURCES),
        )
        for subdir, names in runtime_groups:
            src_dir = PROJECT / "runtime" / subdir
            for base_dir in (kernel_dist / subdir, resolved / "runtime" / subdir):
                if not base_dir.is_dir():
                    continue
                for name in names:
                    src_file = src_dir / f"{name}.js"
                    if not src_file.is_file():
                        continue
                    dst_file = base_dir / f"{name}.js"
                    if not args.dry_run:
                        dst_file.write_text(src_file.read_text(encoding="utf-8"), encoding="utf-8")
                        runtime_check_targets.append(dst_file)
                    synced_files.append(str(dst_file))
                    runtime_modules_synced += 1

    if not args.dry_run:
        node_exe = shutil.which("node")
        if node_exe:
            check_targets = [
                worker_js,
                *([index_js] if index_patched else []),
                *(code_arena_dir / f"{name}.js" for name in arena_modules),
                *runtime_check_targets,
            ]
            for target in check_targets:
                subprocess.run([node_exe, "--check", str(target)], check=True)
        updated_manifest = dict(manifest)
        updated_manifest["codeCacheSynced"] = True
        updated_manifest["codeCacheDbName"] = "fex-wasm-code-cache"
        updated_manifest["codeCacheMaxEntries"] = 65536
        updated_manifest["codeCacheMaxTotalBytes"] = 512 * 1024 * 1024
        _atomic_write_text(manifest_path, json.dumps(updated_manifest, indent=2) + "\n")

    print(
        json.dumps(
            {
                "ok": True,
                "runtimeDir": str(resolved),
                "distroRevision": manifest["distroRevision"],
                "workerPatched": worker_patched,
                "indexPatched": index_patched,
                "runnerSynced": runner_synced,
                "runtimeModulesSynced": runtime_modules_synced,
                "syncedFiles": synced_files,
                "dryRun": bool(args.dry_run),
            },
            indent=2,
        )
    )


def check_sync_runtime_dir(args):
    runtime_dir = args.check_sync
    if runtime_dir.is_symlink() or not runtime_dir.is_dir():
        raise ValueError(f"--check-sync must be an existing non-symlink directory: {runtime_dir}")
    resolved = runtime_dir.resolve(strict=True)
    kernel_dist = resolved / "kernel" / "dist"
    code_arena_dir = kernel_dist / "private-code-arena"
    for required in (kernel_dist, code_arena_dir):
        if not required.is_dir():
            raise ValueError(f"runtime directory missing required folder: {required}")

    runtime_groups = (
        ("private-display", DISP_SOURCES),
        ("private-audio", AUDIO_SOURCES),
        ("private-gpu", GPU_SOURCES),
    )
    mismatches = []
    checked_files = []
    for subdir, names in runtime_groups:
        src_dir = PROJECT / "runtime" / subdir
        for base_dir in (kernel_dist / subdir, resolved / "runtime" / subdir):
            if not base_dir.is_dir():
                continue
            for name in names:
                src_file = src_dir / f"{name}.js"
                if not src_file.is_file():
                    continue
                dst_file = base_dir / f"{name}.js"
                if not dst_file.is_file():
                    mismatches.append({"path": str(dst_file), "reason": "missing"})
                elif dst_file.read_bytes() != src_file.read_bytes():
                    mismatches.append({"path": str(dst_file), "reason": "content-mismatch"})
                else:
                    checked_files.append(str(dst_file))

    js_files = sorted(
        {
            p
            for root in (kernel_dist, resolved / "runtime")
            if root.is_dir()
            for p in root.rglob("*.js")
            if "node_modules" not in p.parts
        }
    )
    syntax_errors = []
    node_exe = shutil.which("node")
    if node_exe:
        for target in js_files:
            res = subprocess.run([node_exe, "--check", str(target)], capture_output=True, text=True)
            if res.returncode != 0:
                syntax_errors.append(
                    {
                        "path": str(target),
                        "reason": "syntax-error",
                        "stderr": res.stderr.strip(),
                    }
                )

    ok = not mismatches and not syntax_errors
    print(
        json.dumps(
            {
                "ok": ok,
                "runtimeDir": str(resolved),
                "checkedFiles": len(checked_files),
                "jsSyntaxChecked": len(js_files),
                "mismatches": mismatches,
                "syntaxErrors": syntax_errors,
            },
            indent=2,
        )
    )
    if not ok:
        raise ValueError(
            f"--check-sync failed: {len(mismatches)} mismatch(es), {len(syntax_errors)} syntax error(s)"
        )


def patch_runtime_dir(args):
    runtime_dir = args.patch_runtime_dir
    if runtime_dir.is_symlink() or not runtime_dir.is_dir():
        raise ValueError(f"--patch-runtime-dir must be an existing non-symlink directory: {runtime_dir}")
    resolved = runtime_dir.resolve(strict=True)
    if resolved.is_relative_to(PROJECT):
        raise ValueError("--patch-runtime-dir must point outside the source repository")

    kernel_dist = resolved / "kernel" / "dist"
    index_js = kernel_dist / "index.js"
    worker_js = kernel_dist / "worker.js"
    if not kernel_dist.is_dir():
        raise ValueError(f"runtime directory missing required folder: {kernel_dist}")
    for required in (index_js, worker_js):
        if not required.is_file():
            raise ValueError(f"runtime directory missing required file: {required}")

    manifest_path = resolved / "private-code-arena-build.json"
    manifest = {}
    if manifest_path.is_file():
        loaded_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        if isinstance(loaded_manifest, dict):
            manifest = loaded_manifest
    arena_dist = kernel_dist / "private-code-arena"
    arena_contents = runtime_arena_modules(arena_dist, manifest)

    patched_index, index_patched = patch_compiled_index_js(index_js.read_text(encoding="utf-8"))
    if index_patched:
        index_js.write_text(patched_index, encoding="utf-8")

    patched_worker, worker_patched = patch_compiled_worker_js(worker_js.read_text(encoding="utf-8"))
    if worker_patched:
        worker_js.write_text(patched_worker, encoding="utf-8")

    copied_files = []
    check_targets = [index_js, worker_js]

    code_cache_content = arena_contents["PersistentCodeCache"]
    code_cache_targets = [arena_dist / "PersistentCodeCache.js"]
    mirrored_arena = resolved / "runtime" / "private-code-arena"
    if mirrored_arena.is_dir():
        code_cache_targets.append(mirrored_arena / "PersistentCodeCache.js")
    for dst in code_cache_targets:
        dst.parent.mkdir(parents=True, exist_ok=True)
        existing = dst.read_text(encoding="utf-8") if dst.is_file() else None
        if existing != code_cache_content:
            dst.write_text(code_cache_content, encoding="utf-8")
            copied_files.append(str(dst))
        check_targets.append(dst)

    for name in ("WorkerImports", "WorkerImportProvider", "CodeCacheHost"):
        content = arena_contents.get(name)
        if content is None:
            continue
        targets = [arena_dist / f"{name}.js"]
        if mirrored_arena.is_dir():
            targets.append(mirrored_arena / f"{name}.js")
        for dst in targets:
            dst.parent.mkdir(parents=True, exist_ok=True)
            existing = dst.read_text(encoding="utf-8") if dst.is_file() else None
            if existing != content:
                dst.write_text(content, encoding="utf-8")
                copied_files.append(str(dst))
            check_targets.append(dst)

    for subdir in ("private-display", "private-audio", "private-gpu", "private-wayland"):
        src_dir = PROJECT / "runtime" / subdir
        if not src_dir.is_dir():
            continue
        src_files = sorted(src_dir.glob("*.js"))
        dist_sub = kernel_dist / subdir
        mirrored_sub = resolved / "runtime" / subdir
        target_dirs = []
        if subdir in ("private-display", "private-audio", "private-gpu") or dist_sub.is_dir():
            target_dirs.append(dist_sub)
        if mirrored_sub.is_dir():
            target_dirs.append(mirrored_sub)
        for target_dir in target_dirs:
            target_dir.mkdir(parents=True, exist_ok=True)
            for src_file in src_files:
                dst_file = target_dir / src_file.name
                src_bytes = src_file.read_bytes()
                if not dst_file.is_file() or dst_file.read_bytes() != src_bytes:
                    dst_file.write_bytes(src_bytes)
                    copied_files.append(str(dst_file))
                check_targets.append(dst_file)

    if arena_dist.is_dir():
        mod_dst = arena_dist / "GeneratedCodeModule.js"
        mod_bytes = arena_contents["GeneratedCodeModule"].encode("utf-8")
        if not mod_dst.is_file() or mod_dst.read_bytes() != mod_bytes:
            mod_dst.write_bytes(mod_bytes)
            copied_files.append(str(mod_dst))
        check_targets.append(mod_dst)

    runner_src = PROJECT / "test" / "fex-browser-runner.html"
    runtime_sub = resolved / "runtime"
    runner_synced = False
    if runner_src.is_file() and runtime_sub.is_dir():
        runner_dst = runtime_sub / "fex-browser-runner.html"
        runner_bytes = runner_src.read_bytes()
        if not runner_dst.is_file() or runner_dst.read_bytes() != runner_bytes:
            runner_dst.write_bytes(runner_bytes)
            copied_files.append(str(runner_dst))
            runner_synced = True

    manifest_updated = False
    if manifest_path.is_file():
        if isinstance(manifest, dict):
            desired_manifest = {
                "codeCacheSynced": True,
                "codeCacheDbName": "fex-wasm-code-cache",
                "codeCacheMaxEntries": 65536,
                "codeCacheMaxTotalBytes": 512 * 1024 * 1024,
            }
            if any(manifest.get(k) != v for k, v in desired_manifest.items()):
                manifest.update(desired_manifest)
                _atomic_write_text(manifest_path, json.dumps(manifest, indent=2) + "\n")
                manifest_updated = True

    node_exe = shutil.which("node")
    if not node_exe:
        raise ValueError("node executable not found for --patch-runtime-dir syntax verification")
    for target in check_targets:
        subprocess.run([node_exe, "--check", str(target)], check=True)

    print(
        json.dumps(
            {
                "ok": True,
                "runtimeDir": str(resolved),
                "indexPatched": index_patched,
                "workerPatched": worker_patched,
                "runnerSynced": runner_synced,
                "manifestUpdated": manifest_updated,
                "copiedFiles": copied_files,
                "checkedFiles": len(check_targets),
            },
            indent=2,
        )
    )


def build(args):
    if args.check_sync is not None:
        check_sync_runtime_dir(args)
        return
    if args.patch_runtime_dir is not None:
        patch_runtime_dir(args)
        return
    if args.sync_runtime_dir is not None:
        sync_runtime_dir(args)
        return
    missing = [
        flag
        for flag, val in (
            ("--distro-source", args.distro_source),
            ("--revision", args.revision),
            ("--base-kernel", args.base_kernel),
            ("--tsc", args.tsc),
            ("--out", args.out),
        )
        if not val
    ]
    if missing:
        raise ValueError(f"missing required build arguments: {', '.join(missing)}")
    distro = args.distro_source.resolve(strict=True)
    base = args.base_kernel.resolve(strict=True)
    out = args.out.resolve()
    if not re.fullmatch(r"[0-9a-f]{40}", args.revision):
        raise ValueError("--revision must be a full Git commit")
    if (
        args.out.is_symlink()
        or out.exists()
        or out.is_relative_to(distro)
        or out.is_relative_to(PROJECT)
        or out.is_relative_to(base)
    ):
        raise ValueError(
            "--out must be a new directory outside the source and base package"
        )
    if (
        subprocess.check_output(
            ["git", "-C", str(distro), "rev-parse", f"{args.revision}^{{commit}}"],
            text=True,
        ).strip()
        != args.revision
    ):
        raise ValueError("--revision must identify a commit")
    tsc = shutil.which(args.tsc)
    if tsc is None:
        raise ValueError("--tsc must name an executable")
    tsc = str(Path(tsc).absolute())
    types = distro / "packages/kernel/node_modules/@types"
    if not (types / "node/package.json").is_file():
        raise ValueError(
            "the distro workspace must provide installed kernel Node types"
        )
    bytes_package = (base / "node_modules/@lowland/bytes").resolve(strict=True)
    vmlinux = (base / "vmlinux.wasm").resolve(strict=True)
    for asset in (
        bytes_package / "dist/index.d.ts",
        bytes_package / "dist/index.js",
        vmlinux,
    ):
        if not asset.is_file() or not asset.stat().st_size:
            raise ValueError(f"required base kernel asset missing or empty: {asset}")
    cpp = PROJECT / "Source/Interface/HLE/RuntimeImports.cpp"
    helpers = sorted(
        set(
            args.helper
            or re.findall(r'"(FEXWasm\w+)"', cpp.read_text(encoding="utf-8"))
        )
    )
    if not helpers or any(
        not re.fullmatch(r"FEXWasm[A-Za-z0-9_]+", name) for name in helpers
    ):
        raise ValueError("expected private FEXWasm helper exports")

    with tempfile.TemporaryDirectory(
        prefix=".private-code-arena-", dir=out.parent
    ) as temp:
        stage = Path(temp)
        kernel = export_kernel(distro, args.revision, stage)
        public_arena = export_code_arena(distro, args.revision, stage)
        if public_arena is None:
            print(
                "warning: selected distro revision has no @lowland/code-arena package; "
                "using the private compatibility sources",
                file=sys.stderr,
            )
        public_info = validate_public_arena_package(public_arena) if public_arena else None
        generic_worker_imports = supports_generic_worker_imports(kernel / "src", public_info)
        node_modules = kernel / "node_modules"
        (node_modules / "@lowland").mkdir(parents=True)
        (node_modules / "@types").symlink_to(types)
        (node_modules / "@lowland/bytes").symlink_to(bytes_package)
        if not generic_worker_imports:
            patch_kernel(kernel / "src", helpers)
        patch_termination_reason_compatibility(kernel / "src")
        arena_manifest = stage_arena(
            kernel / "src",
            kernel / "dist/private-code-arena",
            public_arena,
            helper_names=helpers,
            generic_worker_imports=generic_worker_imports,
        )
        if args.enable_display:
            patch_display_kernel(kernel / "src")
            stage_display(kernel / "src", kernel / "dist/private-display")
        if args.enable_audio or args.enable_display:
            patch_audio_kernel(kernel / "src")
            stage_audio(kernel / "src", kernel / "dist/private-audio")
        if args.enable_gpu:
            patch_gpu_kernel(kernel / "src")
            stage_gpu(kernel / "src", kernel / "dist/private-gpu")
        subprocess.run([tsc, "-p", "tsconfig.json"], cwd=kernel, check=True)
        if not (kernel / "dist/index.js").is_file():
            raise ValueError("TypeScript did not emit the runtime")
        (node_modules / "@types").unlink()
        (kernel / "vmlinux.wasm").symlink_to(vmlinux)
        shutil.rmtree(kernel / "src")
        (kernel / "tsconfig.json").unlink()
        ready = stage / "ready"
        ready.mkdir()
        kernel.rename(ready / "kernel")
        (ready / "private-code-arena-build.json").write_text(
            json.dumps(
                {
                    "distroRevision": args.revision,
                    "helpers": helpers,
                    **arena_manifest,
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
        ready.rename(out)
    print(out / "kernel/dist/index.js")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--distro-source", type=Path)
    parser.add_argument(
        "--revision", help="full Git commit of public distro sources"
    )
    parser.add_argument(
        "--base-kernel", type=Path, help="matching wasm64 kernel package"
    )
    parser.add_argument(
        "--tsc", help="pinned TypeScript compiler executable"
    )
    parser.add_argument("--out", type=Path, help="new output directory")
    parser.add_argument(
        "--sync-runtime-dir",
        type=Path,
        help="Sync wired PersistentCodeCache + private-code-arena/*.js + worker.js into an existing external runtime directory.",
    )
    parser.add_argument(
        "--patch-runtime-dir",
        type=Path,
        help="Idempotently patch kernel/dist/index.js + worker.js, copy PersistentCodeCache.mjs + runtime/private-{display,audio,gpu,wayland}/*.js, and run node --check.",
    )
    parser.add_argument(
        "--check-sync",
        type=Path,
        help="Verify synced private-display/private-audio/private-gpu files match runtime/private-* byte-for-byte and all .js files pass node --check without modifying the directory.",
    )
    parser.add_argument(
        "--update-code-arena-only",
        action="store_true",
        help="Limit --sync-runtime-dir updates to code-arena + worker + index + runner.",
    )
    parser.add_argument(
        "--update-runtime-only",
        action="store_true",
        help="Sync code-arena plus private-display/private-audio/private-gpu JS modules into kernel/dist and runtime.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Validate runtime directory and report planned sync files without writing.",
    )
    parser.add_argument(
        "--helper", action="append", help="override a helper name (repeatable)"
    )
    parser.add_argument(
        "--enable-display",
        action="store_true",
        help="Include private fex_disp_v1 display and input ring imports.",
    )
    parser.add_argument(
        "--enable-audio",
        action="store_true",
        help="Include private fex_audio_v1 shared-memory PCM ring imports.",
    )
    parser.add_argument(
        "--enable-gpu",
        action="store_true",
        help="Include private fex_gpu_v1 WebGPU/WebGL2 command-ring executor.",
    )
    try:
        build(parser.parse_args())
    except (
        OSError,
        ValueError,
        subprocess.CalledProcessError,
        tarfile.TarError,
    ) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
