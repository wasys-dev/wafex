#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts/build-code-arena-runtime.py"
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
                '          syscall_flags: syscall("flags-v2"),\n'
                "    created = new WebAssembly.Instance(context.module, {\n"
                "    maintenanceReady = true;\n    return created;\n"
                "    instance = create_instance(context);\n",
                encoding="utf-8",
            )
            (source / "index.ts").write_text(
                "            default:\n              unreachable(message);\n",
                encoding="utf-8",
            )

            BUILDER.patch_kernel(source, ["WafexHelper"])

            wasm = (source / "wasm.ts").read_text(encoding="utf-8")
            typed = (source / "user-functions.ts").read_text(encoding="utf-8")
            worker = (source / "worker.ts").read_text(encoding="utf-8")
            index = (source / "index.ts").read_text(encoding="utf-8")
            self.assertIn("wasm_code_arena\\0create\\0function", wasm)
            self.assertIn('["wasm_code_arena", "invoke", [i, i, i, w], w]', typed)
            self.assertIn('entry.module === "wasm_code_arena"', typed)
            self.assertIn("return generatedCode.imports.wasm_code_arena;", worker)
            self.assertIn("wasm_code_arena: generatedCodeHostImports", worker)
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
                                "default": "./src/index.js",
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            (source_package / "THIRD_PARTY_NOTICES.md").write_text(
                "Fixture notice retained with the published package.\n", encoding="utf-8"
            )
            (source / "index.js").write_text(
                "\n".join(
                    (
                        'export { GeneratedCodeArena } from "./generated-code-arena.js";',
                        'export { createGeneratedCodeImports } from "./generated-code-imports.js";',
                        'export { createPersistentCodeCache } from "./persistent-code-cache.js";',
                        'export { inspectGeneratedCode } from "./generated-code-module.js";',
                        'export { createWorkerImportProvider, workerImportFunctions } from "./worker-imports.js";',
                        "",
                    )
                ),
                encoding="utf-8",
            )
            (source / "index.d.ts").write_text(
                'export { GeneratedCodeArena } from "./generated-code-arena.js";\n'
                'export { createGeneratedCodeImports } from "./generated-code-imports.js";\n'
                'export { inspectGeneratedCode } from "./generated-code-module.js";\n'
                'export * from "./persistent-code-cache.js";\n',
                encoding="utf-8",
            )
            with (source / "index.d.ts").open("a", encoding="utf-8") as index_types:
                index_types.write(
                    'export { createWorkerImportProvider, workerImportFunctions } from "./worker-imports.js";\n'
                )
            (source / "worker-imports.js").write_text(
                "export const workerImportFunctions = [{ module: 'wasm_code_arena', name: 'create', parameters: [], results: [127] }];\n"
                "export let receivedOptions;\n"
                "export function createWorkerImportProvider(options) { receivedOptions = options; return { createInstance() { return {}; } }; }\n",
                encoding="utf-8",
            )
            (source / "worker-imports.d.ts").write_text(
                "export const workerImportFunctions: readonly unknown[];\n"
                "export function createWorkerImportProvider(): unknown;\n",
                encoding="utf-8",
            )
            (source / "generated-code-arena.js").write_text(
                "export class GeneratedCodeArena {}\n", encoding="utf-8"
            )
            (source / "generated-code-imports.js").write_text(
                'import { createPersistentCodeCache } from "./persistent-code-cache.js";\n'
                "export function createGeneratedCodeImports() { return createPersistentCodeCache(); }\n",
                encoding="utf-8",
            )
            (source / "persistent-code-cache.js").write_text(
                'export function createPersistentCodeCache() { return { source: "public" }; }\n',
                encoding="utf-8",
            )
            (source / "generated-code-module.js").write_text(
                "export function inspectGeneratedCode() { return true; }\n",
                encoding="utf-8",
            )
            declarations = {
                "generated-code-arena": "export declare class GeneratedCodeArena {}\n",
                "generated-code-imports": "export declare function createGeneratedCodeImports(): unknown;\n",
                "persistent-code-cache": "export declare function createPersistentCodeCache(): unknown;\n",
                "generated-code-module": "export declare function inspectGeneratedCode(): void;\n",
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
            staged = temp / "kernel/dist/code-arena"
            kernel_source.mkdir(parents=True)
            staged_info = BUILDER.stage_arena(kernel_source, staged, exported_package)
            self.assertEqual(staged_info["codeArenaSource"], "distro-package")
            self.assertEqual(staged_info["codeArenaVersion"], "0.1.0-test")
            self.assertIn("inspectGeneratedCode", staged_info["codeArenaExports"])
            host_source = BUILDER.code_cache_host_module_source()
            self.assertEqual(
                (staged / "code-cache-host.js").read_text(encoding="utf-8"),
                host_source,
            )
            self.assertIn(
                'from "./persistent-code-cache.js"',
                (staged / "generated-code-imports.js").read_text(encoding="utf-8"),
            )
            self.assertEqual(
                (staged / "generated-code-arena.js").read_text(encoding="utf-8"),
                "export class GeneratedCodeArena {}\n",
            )
            imports_types = (kernel_source / "code-arena/generated-code-imports.d.ts").read_text(
                encoding="utf-8"
            )
            self.assertNotIn("fex_jit_v1", imports_types)
            self.assertIn("wasm_code_arena", imports_types)
            self.assertEqual(
                (staged / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8"),
                "Fixture notice retained with the published package.\n",
            )

            generic_staged = temp / "generic/kernel/dist/code-arena"
            generic_staged.parent.mkdir(parents=True)
            generic_source = temp / "generic/kernel/src"
            generic_source.mkdir(parents=True)
            generic_info = BUILDER.stage_arena(
                generic_source,
                generic_staged,
                exported_package,
                helper_names=["WafexHelper"],
                generic_worker_imports=True,
            )
            self.assertTrue(generic_info["genericWorkerImportProviders"])
            self.assertTrue((generic_staged / "worker-imports.js").is_file())
            provider_wrapper = (generic_staged / "worker-import-provider.js").read_text(encoding="utf-8")
            expected_wrapper = (
                (ROOT / "runtime/code-arena/worker-import-provider.mjs")
                .read_text(encoding="utf-8")
            )
            self.assertEqual(provider_wrapper, expected_wrapper)
            provider_options = (generic_staged / "worker-import-provider-options.js").read_text(
                encoding="utf-8"
            )
            self.assertIn('"helperNames": ["WafexHelper"]', provider_options)
            self.assertIn('"dbName": "wafex-code-cache"', provider_options)
            runtime_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {
                    "codeArenaSource": "distro-package",
                    "genericWorkerImportProviders": True,
                    "helpers": ["WafexHelper"],
                },
            )
            self.assertEqual(runtime_modules["worker-import-provider"], expected_wrapper)
            self.assertEqual(runtime_modules["worker-import-provider-options"], provider_options)
            preserved_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
            )
            self.assertEqual(preserved_modules["worker-import-provider"], provider_wrapper)
            self.assertEqual(preserved_modules["worker-import-provider-options"], provider_options)
            default_options_provider = (
                'import { createWorkerImportProvider as create, workerImportFunctions as publicFunctions } from "./worker-imports.js";\n'
                'import options from "./worker-import-provider-options.js";\n'
                'export const workerImportFunctions = publicFunctions;\n'
                'export function createWorkerImportProvider(_options, emit) { return create(options, emit); }\n'
            )
            default_options_module = 'export default { "helperNames": ["PinnedHelper"] };\n'
            (generic_staged / "worker-import-provider.js").write_text(
                default_options_provider, encoding="utf-8"
            )
            (generic_staged / "worker-import-provider-options.js").write_text(
                default_options_module, encoding="utf-8"
            )
            default_pair_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
            )
            self.assertEqual(default_pair_modules["worker-import-provider"], default_options_provider)
            self.assertEqual(default_pair_modules["worker-import-provider-options"], default_options_module)
            (generic_staged / "worker-import-provider.js").write_text(provider_wrapper, encoding="utf-8")
            (generic_staged / "worker-import-provider-options.js").write_text(provider_options, encoding="utf-8")
            cache_host = (generic_staged / "code-cache-host.js").read_text(encoding="utf-8")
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
                    str(staged / "generated-code-imports.js"),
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
                        "if (mod.workerImportFunctions.length !== 1) process.exit(4);"
                        "if (!mod.workerImportFunctions.some((f) => f.module === 'wasm_code_arena')) process.exit(5);"
                        "const provider = mod.createWorkerImportProvider();"
                        "if (typeof provider.createInstance !== 'function') process.exit(6);"
                        "const core = await import(pathToFileURL(process.argv[1].replace('worker-import-provider.js', 'worker-imports.js')).href);"
                        "if (core.receivedOptions.namespaces.join(',') !== 'wasm_code_arena') process.exit(7);"
                        "if (core.receivedOptions.helperNames.join(',') !== 'WafexHelper') process.exit(8);"
                        "if (core.receivedOptions.maxSlots !== 32768 || core.receivedOptions.maxBytes !== 192 * 1024 * 1024) process.exit(9);"
                        "if (core.receivedOptions.maxArenas !== 4) process.exit(10);"
                        "if (core.receivedOptions.codeCache.dbName !== 'wafex-code-cache') process.exit(11);"
                        "if (core.receivedOptions.codeCache.maxEntries !== 65536 || core.receivedOptions.codeCache.maxTotalBytes !== 512 * 1024 * 1024) process.exit(12);"
                    ),
                    str(generic_staged / "worker-import-provider.js"),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(provider_check.returncode, 0, provider_check.stderr)

            legacy_provider = (
                'import { createWorkerImportProvider as create, workerImportFunctions as publicFunctions } from "./worker-imports.js";\n'
                'export const workerImportFunctions = publicFunctions;\n'
                'export function createWorkerImportProvider(_options, emit) {\n'
                '  return create({"namespaces": ["wasm_code_arena"], "helperNames": ["PinnedHelper"], "maxSlots": 32768}, emit);\n'
                '}\n'
            )
            (generic_staged / "worker-import-provider.js").write_text(legacy_provider, encoding="utf-8")
            (generic_staged / "worker-import-provider-options.js").unlink()
            legacy_modules = BUILDER.runtime_arena_modules(
                generic_staged,
                {"codeArenaSource": "distro-package", "genericWorkerImportProviders": True},
            )
            self.assertEqual(legacy_modules["worker-import-provider"], legacy_provider)
            self.assertNotIn("worker-import-provider-options", legacy_modules)
            (generic_staged / "worker-import-provider.js").write_text(expected_wrapper, encoding="utf-8")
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
                fallback_source, temp / "fallback/dist/code-arena"
            )
            self.assertEqual(fallback["codeArenaSource"], "compat-fallback")
            self.assertIsNone(fallback["codeArenaVersion"])
            self.assertTrue(
                (temp / "fallback/dist/code-arena/persistent-code-cache.js").is_file()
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
            (source / "dylink-process.ts").write_text(
                "workerImportHostFunctions?: readonly unknown[]\n",
                encoding="utf-8",
            )
            (source / "worker-imports.ts").write_text("// provider contract\n", encoding="utf-8")
            self.assertTrue(BUILDER.supports_generic_worker_imports(source, public_info))
            self.assertFalse(BUILDER.supports_generic_worker_imports(source, {"workerImports": False}))

    def test_render_arena_module_injects_wafex_raw_syscall_flags(self):
        rendered = BUILDER.render_arena_module("generated-code-imports")
        self.assertIn("WafexRawSyscallFlags", rendered)
        self.assertIn("__fexRawSyscallFlags", rendered)


if __name__ == "__main__":
    unittest.main()
