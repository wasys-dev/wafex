#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the private code arena runtime from an exact distro revision.

The output kernel package borrows the caller's matching vmlinux.wasm and
@lowland/bytes package. Keep these inputs available for its lifetime. The
kernel index path is suitable for --kernel-js in run-linux-fex.sh.
"""

import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile


PROJECT = Path(__file__).resolve().parents[1]
NAMESPACE = "fex_jit_v1"
IMPORTS = ("create", "destroy", "publish", "release", "invoke")
ARENA_SOURCES = ("GeneratedCodeImports", "GeneratedCodeArena", "GeneratedCodeModule")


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


def patch_kernel(source, helpers):
    wasm = source / "wasm.ts"
    anchor = r'  "env\0memory\0memory",'
    allowed = "\n".join(rf'  "{NAMESPACE}\0{name}\0function",' for name in IMPORTS)
    replace_once(wasm, anchor, f"{anchor}\n{allowed}")

    typed = source / "user-functions.ts"
    anchor = "  const code = signatures.flatMap"
    replace_once(
        typed,
        anchor,
        f'''  if (address === "i64") {{
    signatures.push(
      ["{NAMESPACE}", "create", [], i],
      ["{NAMESPACE}", "destroy", [i], i],
      ["{NAMESPACE}", "publish", [i, i, w, w, i], w],
      ["{NAMESPACE}", "release", [i, i], i],
      ["{NAMESPACE}", "invoke", [i, i, i, w], w],
    );
  }}
{anchor}''',
    )
    anchor = "  if (!functions.length) return true;"
    replace_once(
        typed,
        anchor,
        f'''{anchor}
  if (address !== "i64" && functions.some((entry) => entry.module === "{NAMESPACE}"))
    return false;''',
    )

    worker = source / "worker.ts"
    anchor = 'import { user_function_imports_supported } from "./user-functions.ts";'
    replace_once(
        worker,
        anchor,
        anchor
        + '\nimport { createGeneratedCodeImports } from "./private-code-arena/GeneratedCodeImports.js";',
    )
    anchor = "const stop_worker = () => {\n  try {"
    replace_once(
        worker,
        anchor,
        """const active_generated_code_retires = new Set<() => void>();
const retire_active_generated_code = () => {
  for (const retire of active_generated_code_retires) {
    try {
      retire();
    } catch {}
  }
  active_generated_code_retires.clear();
};

const stop_worker = () => {
  try {
    retire_active_generated_code();""",
    )
    anchor = "      worker_exit() {\n        terminate_for_membership_retirement(cleanup_active_worker_membership());"
    replace_once(
        worker,
        anchor,
        """      worker_exit() {
        retire_active_generated_code();
        terminate_for_membership_retirement(cleanup_active_worker_membership());""",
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
          maxSlots: 16384,
          maxBytes: 128 * 1024 * 1024,
          maxArenas: 4,
        }});
      }}
      return generatedCode.imports.{NAMESPACE};
    }};
    const requestsGeneratedCode = WebAssembly.Module.imports(context.module).some(
      (entry) => entry.module === "{NAMESPACE}",
    );
    if (requestsGeneratedCode && context.address !== "i64")
      throw new Error("generated code requires a wasm64 process");
{anchor}      ...(requestsGeneratedCode ? {{
        {NAMESPACE}: {{
          create: () => generatedImports().create(),
          destroy: (id: number) => generatedImports().destroy(id),
          publish: (id: number, generation: number, bytes: bigint, size: bigint, count: number) =>
            generatedImports().publish(id, generation, bytes, size, count),
          release: (id: number, generation: number) => generatedImports().release(id, generation),
          invoke: (id: number, generation: number, ordinal: number, frame: bigint) =>
            generatedImports().invoke(id, generation, ordinal, frame),
        }},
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


def stage_arena(source, output):
    declarations = source / "private-code-arena"
    declarations.mkdir()
    (declarations / "GeneratedCodeImports.d.ts").write_text(
        f"""export function createGeneratedCodeImports(options: {{
  memory: WebAssembly.Memory;
  helpers: Record<string, Function>;
  maxSlots: number;
  maxBytes: number;
  maxArenas: number;
}}): {{
  imports: {{
    {NAMESPACE}: {{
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
    assets = PROJECT / "Source" / "Interface" / "Utils"
    output.mkdir(parents=True)
    for name in ARENA_SOURCES:
        script = (assets / f"{name}.mjs").read_text(encoding="utf-8")
        for dependency in ARENA_SOURCES:
            script = script.replace(f'"./{dependency}.mjs"', f'"./{dependency}.js"')
            script = script.replace(f"'./{dependency}.mjs'", f"'./{dependency}.js'")
        (output / f"{name}.js").write_text(script, encoding="utf-8")


def build(args):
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
        node_modules = kernel / "node_modules"
        (node_modules / "@lowland").mkdir(parents=True)
        (node_modules / "@types").symlink_to(types)
        (node_modules / "@lowland/bytes").symlink_to(bytes_package)
        patch_kernel(kernel / "src", helpers)
        stage_arena(kernel / "src", kernel / "dist/private-code-arena")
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
            json.dumps({"distroRevision": args.revision, "helpers": helpers}, indent=2)
            + "\n",
            encoding="utf-8",
        )
        ready.rename(out)
    print(out / "kernel/dist/index.js")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--distro-source", type=Path, required=True)
    parser.add_argument(
        "--revision", required=True, help="full Git commit of public distro sources"
    )
    parser.add_argument(
        "--base-kernel", type=Path, required=True, help="matching wasm64 kernel package"
    )
    parser.add_argument(
        "--tsc", required=True, help="pinned TypeScript compiler executable"
    )
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    parser.add_argument(
        "--helper", action="append", help="override a helper name (repeatable)"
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
