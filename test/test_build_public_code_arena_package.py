#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts/build-private-code-arena-runtime.py"
SPEC = importlib.util.spec_from_file_location("build_private_code_arena_runtime", SCRIPT)
BUILDER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILDER)


class PublicCodeArenaPackageTest(unittest.TestCase):
    def test_private_kernel_bridge_accepts_both_namespaces_on_one_import_object(self):
        with tempfile.TemporaryDirectory(prefix="code-arena-namespace-") as temporary:
            source = Path(temporary)
            (source / "wasm.ts").write_text(
                '  "env\\0memory\\0memory",\n', encoding="utf-8"
            )
            (source / "user-functions.ts").write_text(
                "  const code = signatures.flatMap\n"
                "  if (!functions.length) return true;\n",
                encoding="utf-8",
            )
            (source / "worker.ts").write_text(
                'import { user_function_imports_supported } from "./user-functions.ts";\n'
                '  | { type: "worker_exit" };\n'
                "const stop_worker = () => {\n  try {\n"
                "      worker_exit() {\n"
                "  const poll_threads = new WeakMap<WebAssembly.Instance, ReturnType<typeof user_poll_thread>>();\n"
                '          syscall_v2: syscall("flags-v2"),\n'
                "    created = new WebAssembly.Instance(context.module, {\n"
                "    maintenanceReady = true;\n    return created;\n"
                "    instance = create_instance(context);\n",
                encoding="utf-8",
            )
            (source / "index.ts").write_text(
                "            default:\n              unreachable(message);\n",
                encoding="utf-8",
            )

            BUILDER.patch_kernel(source, ["FEXWasmHelper"])

            wasm = (source / "wasm.ts").read_text(encoding="utf-8")
            typed = (source / "user-functions.ts").read_text(encoding="utf-8")
            worker = (source / "worker.ts").read_text(encoding="utf-8")
            index = (source / "index.ts").read_text(encoding="utf-8")
            self.assertIn("wasm_code_arena_v1\\0create\\0function", wasm)
            self.assertIn('["wasm_code_arena_v1", "invoke", [i, i, i, w], w]', typed)
            self.assertIn('entry.module === "wasm_code_arena_v1"', typed)
            self.assertIn(
                "return generatedCode.imports.wasm_code_arena_v1 ?? generatedCode.imports.fex_jit_v1;",
                worker,
            )
            self.assertIn("fex_jit_v1: generatedCodeHostImports", worker)
            self.assertIn("wasm_code_arena_v1: generatedCodeHostImports", worker)
            self.assertIn('type: "code_cache_stats"', worker)
            self.assertIn('case "code_cache_stats"', index)

    def test_exports_pinned_package_stages_modules_and_keeps_legacy_fallback(self):
        with tempfile.TemporaryDirectory(prefix="public-code-arena-") as temporary:
            temp = Path(temporary)
            distro = temp / "distro"
            distro.mkdir()
            (distro / "README.md").write_text("old distro revision\n", encoding="utf-8")
            source_package = distro / "packages/code-arena"
            source = source_package / "src"
            source.mkdir(parents=True)
            (source_package / "package.json").write_text(
                json.dumps(
                    {
                        "name": "@wasys-dev/code-arena",
                        "version": "0.1.0-test",
                        "type": "module",
                        "exports": {
                            ".": {
                                "types": "./src/index.d.ts",
                                "default": "./src/index.mjs",
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            (source_package / "THIRD_PARTY_NOTICES.md").write_text(
                "Fixture notice retained with the published package.\n", encoding="utf-8"
            )
            (source / "index.mjs").write_text(
                "\n".join(
                    (
                        'export { GeneratedCodeArena } from "./GeneratedCodeArena.mjs";',
                        'export { createGeneratedCodeImports } from "./GeneratedCodeImports.mjs";',
                        'export { createPersistentCodeCache } from "./PersistentCodeCache.mjs";',
                        'export { inspectGeneratedCode } from "./GeneratedCodeModule.mjs";',
                        'export { createWorkerImportProvider, workerImportFunctions } from "./WorkerImports.mjs";',
                        "",
                    )
                ),
                encoding="utf-8",
            )
            (source / "index.d.ts").write_text(
                'export { GeneratedCodeArena } from "./GeneratedCodeArena.js";\n'
                'export { createGeneratedCodeImports } from "./GeneratedCodeImports.js";\n'
                'export { inspectGeneratedCode } from "./GeneratedCodeModule.js";\n'
                'export * from "./PersistentCodeCache.js";\n',
                encoding="utf-8",
            )
            with (source / "index.d.ts").open("a", encoding="utf-8") as index_types:
                index_types.write(
                    'export { createWorkerImportProvider, workerImportFunctions } from "./WorkerImports.js";\n'
                )
            (source / "WorkerImports.mjs").write_text(
                "export const workerImportFunctions = [{ module: 'wasm_code_arena_v1', name: 'create', parameters: [], results: [127] }];\n"
                "export let receivedOptions;\n"
                "export function createWorkerImportProvider(options) { receivedOptions = options; return { createInstance() { return {}; } }; }\n",
                encoding="utf-8",
            )
            (source / "WorkerImports.d.ts").write_text(
                "export const workerImportFunctions: readonly unknown[];\n"
                "export function createWorkerImportProvider(): unknown;\n",
                encoding="utf-8",
            )
            (source / "GeneratedCodeArena.mjs").write_text(
                "export class GeneratedCodeArena {}\n", encoding="utf-8"
            )
            (source / "GeneratedCodeImports.mjs").write_text(
                'import { createPersistentCodeCache } from "./PersistentCodeCache.mjs";\n'
                "export function createGeneratedCodeImports() { return createPersistentCodeCache(); }\n",
                encoding="utf-8",
            )
            (source / "PersistentCodeCache.mjs").write_text(
                'export function createPersistentCodeCache() { return { source: "public" }; }\n',
                encoding="utf-8",
            )
            (source / "GeneratedCodeModule.mjs").write_text(
                "export function inspectGeneratedCode() { return true; }\n",
                encoding="utf-8",
            )
            declarations = {
                "GeneratedCodeArena": "export declare class GeneratedCodeArena {}\n",
                "GeneratedCodeImports": "export declare function createGeneratedCodeImports(): unknown;\n",
                "PersistentCodeCache": "export declare function createPersistentCodeCache(): unknown;\n",
                "GeneratedCodeModule": "export declare function inspectGeneratedCode(): void;\n",
            }
            for name in BUILDER.ARENA_SOURCES:
                (source / f"{name}.d.ts").write_text(declarations[name], encoding="utf-8")

            subprocess.run(["git", "init", "--quiet", str(distro)], check=True)
            subprocess.run(
                ["git", "-C", str(distro), "config", "user.email", "test@example.invalid"],
                check=True,
            )
            subprocess.run(
                ["git", "-C", str(distro), "config", "user.name", "Runtime package test"],
                check=True,
            )
            subprocess.run(["git", "-C", str(distro), "add", "README.md"], check=True)
            subprocess.run(
                ["git", "-C", str(distro), "commit", "--quiet", "-m", "old distro without code arena"],
                check=True,
            )
            old_revision = subprocess.check_output(
                ["git", "-C", str(distro), "rev-parse", "HEAD"], text=True
            ).strip()
            subprocess.run(
                ["git", "-C", str(distro), "add", "packages/code-arena"], check=True
            )
            subprocess.run(
                ["git", "-C", str(distro), "commit", "--quiet", "-m", "code arena fixture"],
                check=True,
            )
            revision = subprocess.check_output(
                ["git", "-C", str(distro), "rev-parse", "HEAD"], text=True
            ).strip()

            archive = temp / "archive"
            archive.mkdir()
            exported_package = BUILDER.export_code_arena(distro, revision, archive)
            self.assertIsNotNone(exported_package)
            source_result = BUILDER.validate_public_arena_package(exported_package)
            self.assertEqual(source_result["version"], "0.1.0-test")
            self.assertTrue(source_result["workerImports"])

            kernel_source = temp / "kernel/src"
            staged = temp / "kernel/dist/private-code-arena"
            kernel_source.mkdir(parents=True)
            staged_info = BUILDER.stage_arena(kernel_source, staged, exported_package)
            self.assertEqual(staged_info["codeArenaSource"], "distro-package")
            self.assertEqual(staged_info["codeArenaVersion"], "0.1.0-test")
            self.assertIn("inspectGeneratedCode", staged_info["codeArenaExports"])
            host_source = (ROOT / "runtime/private-code-arena/CodeCacheHost.mjs").read_text(
                encoding="utf-8"
            )
            self.assertEqual(
                (staged / "CodeCacheHost.js").read_text(encoding="utf-8"),
                host_source,
            )
            self.assertIn(
                'from "./PersistentCodeCache.js"',
                (staged / "GeneratedCodeImports.js").read_text(encoding="utf-8"),
            )
            self.assertEqual(
                (staged / "GeneratedCodeArena.js").read_text(encoding="utf-8"),
                "export class GeneratedCodeArena {}\n",
            )
            imports_types = (kernel_source / "private-code-arena/GeneratedCodeImports.d.ts").read_text(
                encoding="utf-8"
            )
            self.assertIn("fex_jit_v1", imports_types)
            self.assertIn("wasm_code_arena_v1", imports_types)
            self.assertEqual(
                (staged / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8"),
                "Fixture notice retained with the published package.\n",
            )

            generic_staged = temp / "generic/kernel/dist/private-code-arena"
            generic_staged.parent.mkdir(parents=True)
            generic_source = temp / "generic/kernel/src"
            generic_source.mkdir(parents=True)
            generic_info = BUILDER.stage_arena(
                generic_source,
                generic_staged,
                exported_package,
                helper_names=["FEXWasmHelper"],
                generic_worker_imports=True,
            )
            self.assertTrue(generic_info["genericWorkerImportProviders"])
            self.assertTrue((generic_staged / "WorkerImports.js").is_file())
            provider_wrapper = (generic_staged / "WorkerImportProvider.js").read_text(encoding="utf-8")
            expected_wrapper = (
                (ROOT / "runtime/private-code-arena/WorkerImportProvider.mjs")
                .read_text(encoding="utf-8")
            )
            self.assertEqual(provider_wrapper, expected_wrapper)
            provider_options = (generic_staged / "WorkerImportProviderOptions.js").read_text(
                encoding="utf-8"
            )
            self.assertIn('"helperNames": ["FEXWasmHelper"]', provider_options)
            self.assertIn('"dbName": "fex-wasm-code-cache"', provider_options)
            runtime_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {
                    "codeArenaSource": "distro-package",
                    "genericWorkerImportProviders": True,
                    "helpers": ["FEXWasmHelper"],
                },
            )
            self.assertEqual(runtime_modules["WorkerImportProvider"], expected_wrapper)
            self.assertEqual(runtime_modules["WorkerImportProviderOptions"], provider_options)
            preserved_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
            )
            self.assertEqual(preserved_modules["WorkerImportProvider"], provider_wrapper)
            self.assertEqual(preserved_modules["WorkerImportProviderOptions"], provider_options)
            default_options_provider = (
                'import { createWorkerImportProvider as create, workerImportFunctions as publicFunctions } from "./WorkerImports.js";\n'
                'import options from "./WorkerImportProviderOptions.js";\n'
                'export const workerImportFunctions = [...publicFunctions, ...publicFunctions.map((signature) => ({ ...signature, module: "fex_jit_v1" }))];\n'
                'export function createWorkerImportProvider(_options, emit) { return create(options, emit); }\n'
            )
            default_options_module = 'export default { "helperNames": ["PinnedHelper"] };\n'
            (generic_staged / "WorkerImportProvider.js").write_text(
                default_options_provider, encoding="utf-8"
            )
            (generic_staged / "WorkerImportProviderOptions.js").write_text(
                default_options_module, encoding="utf-8"
            )
            default_pair_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
            )
            self.assertEqual(default_pair_modules["WorkerImportProvider"], default_options_provider)
            self.assertEqual(default_pair_modules["WorkerImportProviderOptions"], default_options_module)
            (generic_staged / "WorkerImportProvider.js").write_text(provider_wrapper, encoding="utf-8")
            (generic_staged / "WorkerImportProviderOptions.js").write_text(provider_options, encoding="utf-8")
            cache_host = (generic_staged / "CodeCacheHost.js").read_text(encoding="utf-8")
            self.assertEqual(cache_host, host_source)
            self.assertIn("export function handleCodeCacheHostMessage", cache_host)
            self.assertIn('case "code_cache_hydrate_req":', cache_host)
            self.assertIn('case "code_cache_module_share":', cache_host)
            self.assertIn('case "code_cache_stats":', cache_host)

            package_type = temp / "kernel/package.json"
            package_type.write_text('{"type":"module"}\n', encoding="utf-8")
            node_check = subprocess.run(
                [
                    "node",
                    "--input-type=module",
                    "-e",
                    (
                        'import { pathToFileURL } from "node:url";'
                        "const mod = await import(pathToFileURL(process.argv[1]).href);"
                        "if (typeof mod.createGeneratedCodeImports !== 'function') process.exit(2);"
                        'if (mod.createGeneratedCodeImports().source !== "public") process.exit(3);'
                    ),
                    str(staged / "GeneratedCodeImports.js"),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(node_check.returncode, 0, node_check.stderr)

            provider_check = subprocess.run(
                [
                    "node",
                    "--input-type=module",
                    "-e",
                    (
                        'import { pathToFileURL } from "node:url";'
                        "const mod = await import(pathToFileURL(process.argv[1]).href);"
                        "if (typeof mod.createWorkerImportProvider !== 'function') process.exit(2);"
                        "if (!Array.isArray(mod.workerImportFunctions)) process.exit(3);"
                        "if (mod.workerImportFunctions.length !== 2) process.exit(4);"
                        "if (!mod.workerImportFunctions.some((f) => f.module === 'fex_jit_v1')) process.exit(5);"
                        "const provider = mod.createWorkerImportProvider();"
                        "if (typeof provider.createInstance !== 'function') process.exit(6);"
                        "const core = await import(pathToFileURL(process.argv[1].replace('WorkerImportProvider.js', 'WorkerImports.js')).href);"
                        "if (core.receivedOptions.namespaces.join(',') !== 'wasm_code_arena_v1,fex_jit_v1') process.exit(7);"
                        "if (core.receivedOptions.helperNames.join(',') !== 'FEXWasmHelper') process.exit(8);"
                        "if (core.receivedOptions.maxSlots !== 32768 || core.receivedOptions.maxBytes !== 192 * 1024 * 1024) process.exit(9);"
                        "if (core.receivedOptions.maxArenas !== 4) process.exit(10);"
                        "if (core.receivedOptions.codeCache.dbName !== 'fex-wasm-code-cache') process.exit(11);"
                        "if (core.receivedOptions.codeCache.maxEntries !== 65536 || core.receivedOptions.codeCache.maxTotalBytes !== 512 * 1024 * 1024) process.exit(12);"
                    ),
                    str(generic_staged / "WorkerImportProvider.js"),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(provider_check.returncode, 0, provider_check.stderr)

            legacy_provider = (
                'import { createWorkerImportProvider as create, workerImportFunctions as publicFunctions } from "./WorkerImports.js";\n'
                'export const workerImportFunctions = [...publicFunctions, ...publicFunctions.map((signature) => ({ ...signature, module: "fex_jit_v1" }))];\n'
                'export function createWorkerImportProvider(_options, emit) {\n'
                '  return create({"namespaces": ["wasm_code_arena_v1", "fex_jit_v1"], "helperNames": ["PinnedHelper"], "maxSlots": 32768}, emit);\n'
                '}\n'
            )
            (generic_staged / "WorkerImportProvider.js").write_text(legacy_provider, encoding="utf-8")
            (generic_staged / "WorkerImportProviderOptions.js").unlink()
            legacy_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
            )
            self.assertEqual(legacy_modules["WorkerImportProvider"], legacy_provider)
            self.assertNotIn("WorkerImportProviderOptions", legacy_modules)
            (generic_staged / "WorkerImportProvider.js").write_text(expected_wrapper, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "imports missing options module"):
                BUILDER.runtime_arena_modules(
                    generic_staged,
                    {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
                )

            self.assertIsNone(
                BUILDER.export_code_arena(distro, old_revision, temp / "old-archive")
            )
            with self.assertRaisesRegex(ValueError, "could not inspect distro revision"):
                BUILDER.export_code_arena(
                    distro, "missing-revision", temp / "invalid-revision-archive"
                )
            fallback_source = temp / "fallback/src"
            fallback_source.mkdir(parents=True)
            fallback = BUILDER.stage_arena(
                fallback_source, temp / "fallback/dist/private-code-arena"
            )
            self.assertEqual(fallback["codeArenaSource"], "private-compat-fallback")
            self.assertIsNone(fallback["codeArenaVersion"])
            self.assertTrue(
                (temp / "fallback/dist/private-code-arena/PersistentCodeCache.js").is_file()
            )

            (source_package / "package.json").unlink()
            subprocess.run(
                ["git", "-C", str(distro), "add", "-u", "packages/code-arena"],
                check=True,
            )
            subprocess.run(
                ["git", "-C", str(distro), "commit", "--quiet", "-m", "broken code-arena package"],
                check=True,
            )
            broken_revision = subprocess.check_output(
                ["git", "-C", str(distro), "rev-parse", "HEAD"], text=True
            ).strip()
            with self.assertRaisesRegex(ValueError, "has packages/code-arena but no package.json"):
                BUILDER.export_code_arena(distro, broken_revision, temp / "broken-archive")

    def test_generic_worker_import_capability_is_required_for_the_provider_route(self):
        with tempfile.TemporaryDirectory(prefix="worker-import-capability-") as temporary:
            source = Path(temporary)
            public_info = {"workerImports": True}
            (source / "index.ts").write_text(
                "workerImportProviders?: readonly WorkerImportProviderDescriptor[]\n",
                encoding="utf-8",
            )
            (source / "worker.ts").write_text(
                'loadWorkerImportProviders; type: "worker_extension"\n',
                encoding="utf-8",
            )
            (source / "dylink_process.ts").write_text(
                "workerImportHostFunctions?: readonly unknown[]\n",
                encoding="utf-8",
            )
            (source / "worker-imports.ts").write_text("// provider contract\n", encoding="utf-8")
            self.assertTrue(BUILDER.supports_generic_worker_imports(source, public_info))
            self.assertFalse(BUILDER.supports_generic_worker_imports(source, {"workerImports": False}))


if __name__ == "__main__":
    unittest.main()
