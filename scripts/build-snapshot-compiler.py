# SPDX-License-Identifier: MIT
"""Build the one-shot compiler with the SDK and archives of a wasm64 FEX build."""
import argparse
import os
import concurrent.futures
import datetime
import hashlib
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile


def _sha256_file(path):
    if not path.is_file():
        return None
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _git_head(repo_dir):
    try:
        return subprocess.check_output(
            ["git", "-C", str(repo_dir), "rev-parse", "HEAD"],
            text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return None


def _parse_hooks_version(bridge_header):
    if not bridge_header.is_file():
        return None
    m = re.search(
        r"^\s*#\s*define\s+WAFEX_PERSISTENT_DISPATCH_HOOKS_VERSION\s+(\d+)u?\b",
        bridge_header.read_text(encoding="utf-8", errors="replace"),
        re.MULTILINE,
    )
    return int(m.group(1)) if m else None


def _git_submodule_head(repo_dir, rel_path):
    sub_dir = repo_dir / rel_path
    if (sub_dir / ".git").exists():
        head = _git_head(sub_dir)
        if head:
            return head
    try:
        out = subprocess.check_output(
            ["git", "-C", str(repo_dir), "ls-tree", "HEAD", rel_path],
            text=True, stderr=subprocess.DEVNULL).strip()
        # Format: "160000 commit <sha>\tExternal/FEX"
        parts = out.split()
        if len(parts) >= 3 and parts[1] == "commit" and re.fullmatch(r"[0-9a-f]{40}", parts[2]):
            return parts[2]
    except Exception:
        pass
    return None


def write_manifest(output, repo_root, memory_provider, include_softfloat):
    manifest = {
        "wafex_int_commit": _git_head(repo_root),
        "fex_commit": _git_submodule_head(repo_root, "External/FEX"),
        "hooks_version": _parse_hooks_version(output / "ExternalDispatchBridge.h"),
        "compiler_wasm_sha256": _sha256_file(output / "compiler.wasm"),
        "codecache_o_sha256": _sha256_file(output / "codecache.o"),
        "codecache_adapter_o_sha256": _sha256_file(output / "codecache_adapter.o"),
        "dispatch_o_sha256": _sha256_file(output / "dispatch.o"),
        "memory_o_sha256": _sha256_file(output / "memory.o"),
        "helper_shims_o_sha256": _sha256_file(output / "helper_shims.o"),
        "profile": "general" if (memory_provider == "external" and include_softfloat) else memory_provider,
        "built_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }
    (output / "MANIFEST.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest


def build(root, output, link, memory_provider, software_probe, compiler_allocator,
          include_softfloat=False, include_external_codecache=False, kwfex_headers=None,
          cache_capacity=4096, cache_l1_capacity=4096, cache_l1_ways=2,
          cache_chain_capacity=64):
    source = Path(__file__).resolve().parents[1] / "Source"
    core = source / "Interface/Core"
    helpers = core / "Helpers"
    tool = source / "Tools/SnapshotCompiler"
    output.mkdir(parents=True, exist_ok=True)
    commands = json.loads((root / "compile_commands.json").read_text())
    row, = [x for x in commands if x["file"].endswith("/JIT/IRCompiler.cpp")]
    cc = shlex.split(row["command"])
    flags = [a for a in cc[:cc.index("-o")] if not a.startswith("-flto")]
    if "-DARCHITECTURE_wasm64=1" not in flags or not flags[1].startswith("--target=wasm64-"):
        raise ValueError("Expected a wasm64 FEX SDK build")
    runtime = core / "Runtime"
    provider = {"external": "ExternalGuestMemory.cpp", "software": "GuestMemory.cpp"}[memory_provider]
    subprocess.run([flags[0], "-I" + str(runtime), "-I" + str(core), "-I" + str(source), *flags[1:],
                    "-O2", "-mbulk-memory", "-c", str(runtime / provider),
                    "-o", str(output / "memory.o")], cwd=root, check=True)
    softfloat_objects = []
    if include_softfloat:
        if memory_provider != "external":
            raise ValueError("--include-external-helpers/--include-softfloat is only for --memory-provider external")
        # Build wafex's existing SoftFloat/SSE and CPU/random helper sources for ExternalMM.
        # Keep them as separate objects alongside memory.o so the kernel/executor
        # link can pull them in incrementally with SoftFloat-3e/cephes archives.
        for name in ("SoftFloat.cpp", "SoftFloatInteger.cpp", "SoftFloatUnary.cpp", "SoftFloatCompare.cpp",
                     "SSEFloat32.cpp", "SSEFloat64.cpp", "SSEFMA.cpp", "SSEHalf.cpp",
                     "CPUFeatures.cpp", "ProcessorInfo.cpp", "Random.cpp"):
            obj = output / (Path(name).stem + ".o")
            extra = ["-DWAFEX_EXTERNAL_FREESTANDING=1"] if name in ("CPUFeatures.cpp", "ProcessorInfo.cpp", "Random.cpp") else []
            subprocess.run([flags[0], "-I" + str(helpers), "-I" + str(core), "-I" + str(source),
                            *flags[1:], *extra, "-O2", "-msimd128", "-mbulk-memory",
                            "-c", str(helpers / name), "-o", str(obj)], cwd=root, check=True)
            softfloat_objects.append(obj.name)
    objects = []
    # Compile every wasm64 JIT/*.cpp TU from this tree (matching compile_commands.json)
    # with CodeEmitter/include prepended FIRST so all TUs share the exact same
    # CodeEmitter::FunctionEmitter ABI and WrapMem32Addresses lowering.
    cc_jit_names = {
        Path(x["file"]).name for x in commands
        if "/Source/Interface/Core/JIT/" in x["file"] and x["file"].endswith(".cpp")
    }
    jit_sources = sorted(p for p in (core / "JIT").glob("*.cpp") if not cc_jit_names or p.name in cc_jit_names)
    sources = [core / "GuestIRCompiler.cpp", *jit_sources, tool / "main.cpp"]
    # Recompile Arm64 OpcodeDispatcher.cpp directly so NEON MLA/etc. patches
    # in External/FEX override libFEXCore.a without rebuilding the full SDK.
    arm64_disp = source.parent / "External/FEX/FEXCore/Source/Interface/Core/Frontends/Arm64/OpcodeDispatcher.cpp"
    if arm64_disp.is_file():
        arm64_rows = [x for x in commands if x["file"].endswith("/Frontends/Arm64/OpcodeDispatcher.cpp")]
        arm64_cc = shlex.split(arm64_rows[0]["command"]) if arm64_rows else None
        arm64_flags = [a for a in arm64_cc[:arm64_cc.index("-o")] if not a.startswith("-flto")] if arm64_cc else flags
        arm64_obj = str(output / "Arm64OpcodeDispatcher.o")
        objects.append(arm64_obj)
        subprocess.run([*arm64_flags, "-O2", "-c", str(arm64_disp), "-o", arm64_obj], cwd=root, check=True)
    ra_pass = source.parent / "External/FEX/FEXCore/Source/Interface/IR/Passes/RegisterAllocationPass.cpp"
    if ra_pass.is_file():
        ra_rows = [x for x in commands if x["file"].endswith("/IR/Passes/RegisterAllocationPass.cpp")]
        ra_cc = shlex.split(ra_rows[0]["command"]) if ra_rows else None
        ra_flags = [a for a in ra_cc[:ra_cc.index("-o")] if not a.startswith("-flto")] if ra_cc else flags
        ra_obj = str(output / "RegisterAllocationPass.o")
        objects.append(ra_obj)
        subprocess.run([*ra_flags, "-O2", "-c", str(ra_pass), "-o", ra_obj], cwd=root, check=True)
    wasm_guest_opt = source.parent / "Source/Interface/IR/Passes/WasmGuestOptPass.cpp"
    if wasm_guest_opt.is_file():
        wgo_rows = [x for x in commands if x["file"].endswith("/IR/Passes/WasmGuestOptPass.cpp")]
        wgo_cc = shlex.split(wgo_rows[0]["command"]) if wgo_rows else None
        wgo_flags = [a for a in wgo_cc[:wgo_cc.index("-o")] if not a.startswith("-flto")] if wgo_cc else flags
        wgo_obj = str(output / "WasmGuestOptPass.o")
        objects.append(wgo_obj)
        subprocess.run([*wgo_flags, "-O2", "-c", str(wasm_guest_opt), "-o", wgo_obj], cwd=root, check=True)
    # C1-w143: Recompile BranchFoldingPass.cpp and RedundantFlagCalculationElimination.cpp
    # so RMW prefix-flag barriers override pre-built libFEXCore.a.
    branch_fold = source.parent / "Source/Interface/IR/Passes/BranchFoldingPass.cpp"
    if branch_fold.is_file():
        bf_rows = [x for x in commands if x["file"].endswith("/IR/Passes/BranchFoldingPass.cpp")]
        bf_cc = shlex.split(bf_rows[0]["command"]) if bf_rows else None
        bf_flags = [a for a in bf_cc[:bf_cc.index("-o")] if not a.startswith("-flto")] if bf_cc else flags
        bf_obj = str(output / "BranchFoldingPass.o")
        objects.append(bf_obj)
        subprocess.run([*bf_flags, "-O2", "-c", str(branch_fold), "-o", bf_obj], cwd=root, check=True)
    rfce_pass = source.parent / "External/FEX/FEXCore/Source/Interface/IR/Passes/RedundantFlagCalculationElimination.cpp"
    if rfce_pass.is_file():
        rf_rows = [x for x in commands if x["file"].endswith("/IR/Passes/RedundantFlagCalculationElimination.cpp")]
        rf_cc = shlex.split(rf_rows[0]["command"]) if rf_rows else None
        rf_flags = [a for a in rf_cc[:rf_cc.index("-o")] if not a.startswith("-flto")] if rf_cc else flags
        rf_obj = str(output / "RedundantFlagCalculationElimination.o")
        objects.append(rf_obj)
        subprocess.run([*rf_flags, "-O2", "-c", str(rfce_pass), "-o", rf_obj], cwd=root, check=True)
    # Recompile WasmGather.cpp and Vector.cpp directly so H1-w229 fixes
    # (256-bit vgather/vpgather Invalid() + vpdpbuud unsigned pairwise add)
    # override pre-built libFEXCore.a without rebuilding the full SDK.
    wasm_gather = core / "OpcodeDispatcher/WasmGather.cpp"
    if wasm_gather.is_file():
        wg_rows = [x for x in commands if x["file"].endswith("/OpcodeDispatcher/WasmGather.cpp")]
        wg_cc = shlex.split(wg_rows[0]["command"]) if wg_rows else None
        wg_flags = [a for a in wg_cc[:wg_cc.index("-o")] if not a.startswith("-flto")] if wg_cc else flags
        wg_obj = str(output / "WasmGather.o")
        objects.append(wg_obj)
        subprocess.run([*wg_flags, "-O2", "-c", str(wasm_gather), "-o", wg_obj], cwd=root, check=True)
    vec_disp = source.parent / "External/FEX/FEXCore/Source/Interface/Core/OpcodeDispatcher/Vector.cpp"
    if vec_disp.is_file():
        vd_rows = [x for x in commands if x["file"].endswith("/OpcodeDispatcher/Vector.cpp")]
        vd_cc = shlex.split(vd_rows[0]["command"]) if vd_rows else None
        vd_flags = [a for a in vd_cc[:vd_cc.index("-o")] if not a.startswith("-flto")] if vd_cc else flags
        vd_obj = str(output / "VectorOpcodeDispatcher.o")
        objects.append(vd_obj)
        subprocess.run([*vd_flags, "-O2", "-c", str(vec_disp), "-o", vd_obj], cwd=root, check=True)
    avx128_disp = source.parent / "External/FEX/FEXCore/Source/Interface/Core/OpcodeDispatcher/AVX_128.cpp"
    if avx128_disp.is_file():
        ax_rows = [x for x in commands if x["file"].endswith("/OpcodeDispatcher/AVX_128.cpp")]
        ax_cc = shlex.split(ax_rows[0]["command"]) if ax_rows else None
        ax_flags = [a for a in ax_cc[:ax_cc.index("-o")] if not a.startswith("-flto")] if ax_cc else flags
        ax_obj = str(output / "AVX128OpcodeDispatcher.o")
        objects.append(ax_obj)
        subprocess.run([*ax_flags, "-O2", "-c", str(avx128_disp), "-o", ax_obj], cwd=root, check=True)
    # ENOSPC-2237 / C3-w96 / C1-w125: Recompile EVERY runtime TU that embeds or
    # instantiates CodeEmitter::ModuleBuilder (CodeManager, ContextRuntime,
    # CallbackTrampoline) against this tree's exact Emitter.h so sizeof, field
    # offsets (MemoryIs32Bit/SecondMemoryImported), ctor initialization, and
    # ~ModuleBuilder() are 100% ODR-identical across compiler.wasm!
    code_emitter_inc = source.parent / "CodeEmitter/include"
    for rel_tu, obj_name in (
        ("Interface/Core/CodeManager.cpp", "CodeManager.o"),
        ("Interface/Context/ContextRuntime.cpp", "ContextRuntime.o"),
        ("Interface/Thunk/CallbackTrampoline.cpp", "CallbackTrampoline.o"),
    ):
        tu_path = source / rel_tu
        if tu_path.is_file():
            tu_rows = [x for x in commands if x["file"].endswith("/" + rel_tu)]
            tu_cc = shlex.split(tu_rows[0]["command"]) if tu_rows else None
            tu_flags = [a for a in tu_cc[:tu_cc.index("-o")] if not a.startswith("-flto")] if tu_cc else flags
            tu_obj = str(output / obj_name)
            objects.append(tu_obj)
            subprocess.run([
                tu_flags[0], "-I" + str(code_emitter_inc), "-I" + str(core), "-I" + str(source),
                *tu_flags[1:], "-O2", "-c", str(tu_path), "-o", tu_obj
            ], cwd=root, check=True)
    if compiler_allocator == "libc":
        # Use FEX's own non-rpmalloc hooks for the standalone compiler.
        # This changes neither the executor nor the guest memory provider.
        hooks = source.parent / "External/FEX/FEXCore/Source/Utils/AllocatorHooks.cpp"
        objects.append(str(output / "AllocatorHooks.o"))
        subprocess.run([*flags, "-UENABLE_FEX_ALLOCATOR", "-O2", "-c", str(hooks),
                        "-o", objects[-1]], cwd=root, check=True)
    if software_probe:
        flags.append("-DWAFEX_SOFTWARE_PROBE=1")
        sources.append(source.parent / "test/snapshot-software.cpp")
        objects.extend([str(output / "memory.o"),
                        "-Wl,--export=WafexMemoryLoad,--export=WafexMemoryStore,--export=WafexMemoryAtomic",
                        "-Wl,--export=WafexMemoryLoadVector,--export=WafexMemoryStoreVector"])
    code_emitter_inc = source.parent / "CodeEmitter/include"
    compile_jobs = []
    for src in sources:
        obj_path = str(output / src.with_suffix(".o").name)
        objects.append(obj_path)
        cmd = [flags[0], "-I" + str(code_emitter_inc), "-I" + str(tool),
               "-I" + str(core), "-I" + str(source),
               *flags[1:], "-O2", "-DWAFEX_SNAPSHOT_COMPILER=1",
               "-c", str(src), "-o", obj_path]
        compile_jobs.append(cmd)
    with concurrent.futures.ThreadPoolExecutor(max_workers=int(os.environ.get("WAFEX_SNAPSHOT_JOBS", "8"))) as pool:
        list(pool.map(lambda cmd: subprocess.run(cmd, cwd=root, check=True), compile_jobs))
    if link:
        line = link.read_text()
    else:
        line = subprocess.check_output(["ninja", "-t", "commands", "Bin/FEXOfflineCompiler"],
                                       cwd=root, text=True).splitlines()[-1]
    args = shlex.split(line)
    libs = args[args.index("Bin/FEXOfflineCompiler")+1:]
    if libs[-2:] == ["&&", ":"]:
        libs = libs[:-2]
    if compiler_allocator == "libc":
        libs = [arg for arg in libs if Path(arg).name not in ("libJemallocLibs.a", "librpmalloc.a")]
    fetch = "_ZN7FEXCore3CPU31Wasm64ReadGuestInstructionBytesEPNS_4Core19InternalThreadStateEmPvmPm"
    _explicit_exports = [
        "WafexCompileSnapshot", "WafexCompileRegionBatch", "WafexCloseCompiler",
        "WafexGetLastDecodedBytes", "WafexBranchPageControl",
        "__wasm_call_ctors", "__wasm_process_args",
        "__init_libc", "__libc_start_init", "__wasm_init_tls",
        "__stack_pointer", "__tls_base", "__tls_size", "__tls_align",
        "_start",
    ]
    _export_flags = [f"-Wl,--export-if-defined={sym}" for sym in _explicit_exports]
    # Replace --export-dynamic (3,171 dead funcs = 944.8 KiB Code + 779 KiB Export)
    # with explicit exports + --gc-sections + --strip-all (H1 W216: ~-3.22 MiB / -30.4%).
    link = [*flags[:3], "-mreference-types", "-mtail-call", "-msimd128",
            "-flto=thin", "-fuse-ld=lld",
            "-Wl,--no-export-dynamic,--gc-sections,--strip-all,--thinlto-jobs=2",
            *_export_flags, "-Wl,--wrap=" + fetch]
    subprocess.run([*link, *objects, *libs, "-o", str(output / "compiler.wasm")],
                   cwd=root, check=True)
    # The experiment is a separate link. Do not modify the SDK compiler,
    # its manifest, or any object included in the published snapshot.
    trial = os.environ.get("WAFEX_CIR_TRIAL_OUTPUT")
    if trial:
        dest = Path(trial).resolve()
        if dest.is_relative_to(output.resolve()):
            raise ValueError("CIR trial output must be outside the snapshot package")
        with tempfile.TemporaryDirectory(dir=dest.parent) as scratch:
            trial_objects = list(objects)
            for src in (core / "GuestIRCompiler.cpp", tool / "main.cpp",
                        core / "Interpreter/ColdIR2BExport.cpp"):
                obj = str(Path(scratch) / src.with_suffix(".o").name)
                subprocess.run([*compile_jobs[0][:-4], "-DWAFEX_ENABLE_COLD_IR3=1",
                                "-DWAFEX_EXPERIMENTAL_CIR_EXPORT=1", "-c", str(src), "-o", obj],
                               cwd=root, check=True)
                if src.name == "ColdIR2BExport.cpp":
                    trial_objects.append(obj)
                else:
                    trial_objects[trial_objects.index(str(output / Path(obj).name))] = obj
            subprocess.run([*link, *trial_objects, *libs, "-o", str(dest)], cwd=root, check=True)
    # Z3 W500: optional separate frontend-reuse compiler.wasm link (default OFF;
    # stock compiler.wasm is completely untouched).
    reuse_trial = os.environ.get("WAFEX_FRONTEND_REUSE_COMPILER_OUTPUT")
    if reuse_trial:
        rdest = Path(reuse_trial).resolve()
        if rdest.is_relative_to(output.resolve()):
            raise ValueError("Frontend reuse compiler output must be outside the snapshot package")
        with tempfile.TemporaryDirectory(dir=rdest.parent) as rscratch:
            r_objects = list(objects)
            r_sources = [core / "GuestIRCompiler.cpp", tool / "main.cpp", *jit_sources,
                         core / "CodeManager.cpp",
                         source / "Interface/Context/ContextRuntime.cpp",
                         source / "Interface/Thunk/CallbackTrampoline.cpp",
                         core / "ColdFrontendReuseCache.cpp",
                         core / "ColdFrontendReuseIRSnapshot.cpp"]
            def _compile_reuse(src):
                obj = str(Path(rscratch) / src.with_suffix(".o").name)
                subprocess.run([*compile_jobs[0][:-4], "-DWAFEX_SNAPSHOT_COMPILER_FRONTEND_REUSE=1",
                                "-c", str(src), "-o", obj],
                               cwd=root, check=True)
                return src, obj
            with concurrent.futures.ThreadPoolExecutor(max_workers=int(os.environ.get("WAFEX_SNAPSHOT_JOBS", "8"))) as rpool:
                for src, obj in rpool.map(_compile_reuse, r_sources):
                    if src.name in ("ColdFrontendReuseCache.cpp", "ColdFrontendReuseIRSnapshot.cpp"):
                        r_objects.append(obj)
                    else:
                        r_objects[r_objects.index(str(output / Path(obj).name))] = obj
            # Keep function names in the isolated reuse trial for trap attribution.
            rlink = [opt.replace("--strip-all", "--strip-debug") for opt in link]
            rlink.append("-Wl,--export-if-defined=WafexFrontendReuseControl")
            subprocess.run([*rlink, *r_objects, *libs, "-o", str(rdest)], cwd=root, check=True)
            syms_out = os.environ.get("WAFEX_FRONTEND_REUSE_SYMS_OUTPUT")
            if syms_out:
                sdest = Path(syms_out).resolve()
                sym_wasm = Path(rscratch) / "reuse-compiler.sym.wasm"
                slink = [a.replace(",--strip-all", "") for a in rlink]
                subprocess.run([*slink, *r_objects, *libs, "-o", str(sym_wasm)], cwd=root, check=True)
                def _u(buf, p):
                    v = 0; sh = 0
                    while True:
                        b = buf[p]; p += 1
                        v |= (b & 0x7f) << sh
                        if not (b & 0x80):
                            return v, p
                        sh += 7
                def _fn_info(path):
                    wb = path.read_bytes()
                    pos = 8; imp_fns = 0; def_fns = 0; names = {}
                    while pos < len(wb):
                        sid = wb[pos]; pos += 1
                        ssz, pos = _u(wb, pos)
                        pl = wb[pos:pos + ssz]; pos += ssz
                        if sid == 2:
                            cnt, p = _u(pl, 0)
                            for _ in range(cnt):
                                ml, p = _u(pl, p); p += ml
                                nl, p = _u(pl, p); p += nl
                                kind = pl[p]; p += 1
                                if kind == 0:
                                    _, p = _u(pl, p); imp_fns += 1
                                elif kind == 1:
                                    p += 1; f = pl[p]; p += 1; _, p = _u(pl, p)
                                    if f & 1:
                                        _, p = _u(pl, p)
                                elif kind == 2:
                                    f = pl[p]; p += 1; _, p = _u(pl, p)
                                    if f & 1:
                                        _, p = _u(pl, p)
                                elif kind == 3:
                                    p += 2
                        elif sid == 3:
                            def_fns, _ = _u(pl, 0)
                        elif sid == 0:
                            nl, p = _u(pl, 0)
                            if pl[p:p + nl] == b"name":
                                p += nl
                                while p < len(pl):
                                    sub = pl[p]; p += 1
                                    sl, p = _u(pl, p)
                                    sp = pl[p:p + sl]; p += sl
                                    if sub == 1:
                                        cnt, q = _u(sp, 0)
                                        for _ in range(cnt):
                                            idx, q = _u(sp, q)
                                            fl, q = _u(sp, q)
                                            names[idx] = sp[q:q + fl].decode("utf-8", "replace")
                                            q += fl
                    return imp_fns, def_fns, names
                si, sd, snames = _fn_info(sym_wasm)
                ri, rd, _ = _fn_info(rdest)
                targets = [10361, 2020, 1426, 1419, 3256]
                lines = [f"stripped_fns imp={ri} def={rd} total={ri+rd}",
                         f"sym_fns imp={si} def={sd} total={si+sd} name_count={len(snames)}"]
                for t in targets:
                    lines.append(f"fn[{t}] = {snames.get(t, '<missing>')}")
                for t in targets:
                    for d in (-2, -1, 1, 2):
                        k = t + d
                        if k in snames:
                            lines.append(f"  neighbor fn[{k}] = {snames[k]}")
                sdest.parent.mkdir(parents=True, exist_ok=True)
                sdest.write_text("\n".join(lines) + "\n")
                # Also write exact disassembly summary via wasm-objdump if installed
                objdump = shutil.which("wasm-objdump")
                if objdump:
                    dis = subprocess.run([objdump, "-d", "-j", "Code", str(sym_wasm)],
                                         capture_output=True, text=True)
                    if dis.returncode == 0:
                        in_t = False; buf_lines = []
                        want = {f"func[{t}]" for t in targets}
                        for ln in dis.stdout.splitlines():
                            if " func[" in ln:
                                in_t = any(w in ln for w in want)
                            if in_t:
                                buf_lines.append(ln)
                        (sdest.parent / "reuse-compiler.trap-disasm.txt").write_text("\n".join(buf_lines[:600]) + "\n")
    # Pure-Python post-link strip of unused exports and name section (H1 W214/W235).
    # Needed because Nix clang wrapper can re-inject --export-dynamic after
    # -Wl,--no-export-dynamic, leaving 11,327 exports & 1.47 MiB name section.
    _keep_exports = set(_explicit_exports) | {"memory", "__indirect_function_table"}
    def _uleb_dec(buf, pos):
        val = 0; sh = 0
        while True:
            b = buf[pos]; pos += 1
            val |= (b & 0x7f) << sh
            if not (b & 0x80):
                return val, pos
            sh += 7
    def _uleb_enc(val):
        out = bytearray()
        while True:
            b = val & 0x7f; val >>= 7
            out.append(b | (0x80 if val else 0))
            if not val:
                return bytes(out)
    _wb = (output / "compiler.wasm").read_bytes()
    _out = bytearray(_wb[:8]); _pos = 8
    while _pos < len(_wb):
        _sid = _wb[_pos]; _pos += 1
        _ssz, _pos = _uleb_dec(_wb, _pos)
        _payload = _wb[_pos:_pos + _ssz]; _pos += _ssz
        if _sid == 0:
            _nlen, _np = _uleb_dec(_payload, 0)
            if _payload[_np:_np + _nlen] == b"name":
                continue
        elif _sid == 7:
            _cnt, _ep = _uleb_dec(_payload, 0)
            _kept = bytearray(); _kcnt = 0
            for _ in range(_cnt):
                _st = _ep
                _nlen, _ep = _uleb_dec(_payload, _ep)
                _name = _payload[_ep:_ep + _nlen].decode("utf-8", "replace"); _ep += _nlen
                _ep += 1  # kind byte
                _, _ep = _uleb_dec(_payload, _ep)  # index
                if _name in _keep_exports:
                    _kept += _payload[_st:_ep]; _kcnt += 1
            _payload = _uleb_enc(_kcnt) + bytes(_kept)
        _out.append(_sid); _out += _uleb_enc(len(_payload)); _out += _payload
    (output / "compiler.wasm").write_bytes(bytes(_out))

    # Build the executor separately. Consumers need only the packaged ABI and
    # object, never FEX declarations or offsets in their own source.
    subprocess.run([os.environ.get("WAFEX_FREESTANDING_CC", "clang-22"), "--target=wasm64-unknown-unknown", "-O2", "-mbulk-memory",
                    "-ffreestanding", "-Wall", "-Wextra", "-Werror", "-c",
                    str(runtime / "SnapshotExecutor.c"), "-o", str(output / "executor.o")], check=True)
    shutil.copyfile(runtime / "SnapshotExecutor.h", output / "SnapshotExecutor.h")
    dispatch = core / "Dispatcher"
    subprocess.run([os.environ.get("WAFEX_FREESTANDING_CC", "clang-22"), "--target=wasm64-unknown-unknown", "-O2", "-mbulk-memory",
                    "-ffreestanding", "-Wall", "-Wextra", "-Werror", "-I" + str(runtime),
                    "-c", str(dispatch / "SnapshotDispatch.c"), "-o", str(output / "dispatch.o")], check=True)
    shutil.copyfile(dispatch / "SnapshotDispatch.h", output / "SnapshotDispatch.h")
    if (dispatch / "ExternalDispatchBridge.h").exists():
        shutil.copyfile(dispatch / "ExternalDispatchBridge.h", output / "ExternalDispatchBridge.h")
    cache_defines = [f"-DWAFEX_EXT_CACHE_CAPACITY={cache_capacity}",
                     f"-DWAFEX_EXT_CACHE_L1_CAPACITY={cache_l1_capacity}",
                     f"-DWAFEX_EXT_CACHE_L1_WAYS={cache_l1_ways}",
                     f"-DWAFEX_EXT_CACHE_CHAIN_CAP={cache_chain_capacity}"]
    if (runtime / "ExternalCodeCacheFreestanding.c").exists():
        subprocess.run([os.environ.get("WAFEX_FREESTANDING_CC", "clang-22"), "--target=wasm64-unknown-unknown", "-O2", "-mbulk-memory",
                        "-ffreestanding", "-DWAFEX_EXTERNAL_FREESTANDING=1", *cache_defines,
                        "-Wall", "-Wextra", "-Werror",
                        "-I" + str(runtime), "-I" + str(dispatch),
                        "-c", str(runtime / "ExternalCodeCacheFreestanding.c"),
                        "-o", str(output / "codecache.o")], check=True)
        shutil.copyfile(runtime / "ExternalCodeCacheFreestanding.h",
                        output / "ExternalCodeCacheFreestanding.h")
    if (runtime / "ExternalCodeCacheAdapter.c").exists() and (runtime / "ExternalGuestIsa.h").exists():
        subprocess.run([os.environ.get("WAFEX_FREESTANDING_CC", "clang-22"), "--target=wasm64-unknown-unknown", "-O2", "-mbulk-memory",
                        "-ffreestanding", "-DWAFEX_EXTERNAL_FREESTANDING=1", *cache_defines,
                        "-Wall", "-Wextra", "-Werror",
                        "-I" + str(source), "-I" + str(runtime), "-I" + str(dispatch),
                        "-c", str(runtime / "ExternalCodeCacheAdapter.c"),
                        "-o", str(output / "codecache_adapter.o")], check=True)
        for hdr in ("ExternalCodeCacheAdapter.h", "ExternalGuestIsa.h"):
            if (runtime / hdr).exists():
                shutil.copyfile(runtime / hdr, output / hdr)
    codecache_objects = []
    if include_external_codecache:
        if memory_provider != "external":
            raise ValueError("--include-external-codecache requires --memory-provider external")
        cc_sources = [runtime / "ExternalCodeCache.cpp", runtime / "ExternalCodeCacheBridge.cpp"]
        missing = [str(s) for s in cc_sources if not s.exists()]
        if missing:
            raise FileNotFoundError(f"Missing ExternalCodeCache sources: {', '.join(missing)}")
        extra_inc = ["-I" + str(kwfex_headers)] if kwfex_headers else []
        for src in cc_sources:
            obj = output / (src.stem + ".o")
            subprocess.run([flags[0], "-I" + str(runtime), "-I" + str(core), "-I" + str(source),
                            *extra_inc, *flags[1:], "-O2", "-mbulk-memory",
                            "-c", str(src), "-o", str(obj)], cwd=root, check=True)
            codecache_objects.append(obj.name)
        for hdr in ("ExternalCodeCache.h", "ExternalCodeCacheBridge.h"):
            if (runtime / hdr).exists():
                shutil.copyfile(runtime / hdr, output / hdr)
        (output / "external-codecache-link-inputs.json").write_text(json.dumps({
            "objects": codecache_objects,
            "exports": [
                "WafexExternalCodeCachePopulateHooks",
                "WafexExternalCodeCacheSetPersistentReuse",
                "WafexExternalCodeCachePrepareBlock",
                "WafexExternalCodeCacheLookupBlock",
                "WafexExternalCodeCacheInstallBlock",
                "WafexExternalCodeCacheReleaseBlock",
                "WafexExternalCodeCacheSyncInvalidation",
                "WafexExternalCodeCacheOnDataCacheFlush",
                "WafexExternalCodeCacheReleaseAll",
            ],
            "freestandingNotes": [
                "ExternalCodeCache uses std::unordered_map/std::list/std::vector (requires libc++/allocator or fixed-capacity pool).",
                "Links against BatchModuleCodeManager (CodeManager.cpp) and WafexBumpTailCacheEpoch (TailCache.h).",
                "ExternalCodeCacheBridge.h optionally includes kwfex mm_invalidation.h and slot_manager.h.",
            ],
        }, indent=2) + "\n")
    for name in ["snapshot-block.mjs", "snapshot-compiler.mjs", "fastmem-helpers-wasm.mjs"]:
        src_js = source.parent / "runtime" / name
        if src_js.is_file():
            shutil.copyfile(src_js, output / name)
    (output / "memory-provider").write_text(memory_provider + "\n")
    (output / "compiler-allocator").write_text(compiler_allocator + "\n")
    if include_softfloat:
        support_libs = [arg for arg in libs if any(k in Path(arg).name.lower() for k in ("softfloat", "cephes"))]
        manifest = json.dumps({
            "objects": softfloat_objects,
            "supportLibs": support_libs,
            "exports": [
                "WafexFlushExternalMemoryCache",
                "WafexSoftFloatBinary", "WafexSoftFloatConvert",
                "WafexSoftFloatFromInteger", "WafexSoftFloatToInteger",
                "WafexSoftFloatUnary", "WafexSoftFloatCompare",
                "WafexSSEFloat32", "WafexSSEFloat64", "WafexSSEHalfConvert",
                "WafexSSEFMA32", "WafexSSEFMA64",
                "WafexCPUID", "WafexXGetBV", "WafexCycleCounter",
                "WafexProcessorID", "WafexRandom",
            ],
        }, indent=2) + "\n"
        (output / "external-helpers-link-inputs.json").write_text(manifest)
        (output / "softfloat-link-inputs.json").write_text(manifest)
    write_manifest(output, source.parent, memory_provider, include_softfloat)


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("build", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--link", type=Path, help="saved final Ninja command for Bin/FEXOfflineCompiler")
    p.add_argument("--memory-provider", choices=("external", "software"), default="external",
                   help="select the memory runtime object (software needs the regular wafex HLE runtime)")
    p.add_argument("--software-probe", action="store_true", help="link the SoftwareMM test fixture into the SDK module")
    p.add_argument("--compiler-allocator", choices=("original", "libc"), default="original")
    p.add_argument("--include-softfloat", "--include-external-helpers", dest="include_softfloat",
                   action="store_true",
                   help="compile SoftFloat/SSE/CPU/random helper objects and record link inputs for ExternalMM")
    p.add_argument("--include-external-codecache", action="store_true",
                   help="compile ExternalCodeCache{,Bridge}.cpp and emit external-codecache-link-inputs.json")
    p.add_argument("--kwfex-headers", type=Path, default=None,
                   help="optional path to kwfex/backends/wafex/wasm headers for ExternalCodeCacheBridge.cpp")
    p.add_argument("--cache-capacity", type=int, default=4096)
    p.add_argument("--cache-l1-capacity", type=int, default=4096)
    p.add_argument("--cache-l1-ways", type=int, choices=(1, 2), default=2)
    p.add_argument("--cache-chain-capacity", type=int, default=64)
    args = p.parse_args()
    if args.software_probe and args.memory_provider != "software":
        p.error("--software-probe requires --memory-provider software")
    if args.include_softfloat and args.memory_provider != "external":
        p.error("--include-external-helpers/--include-softfloat requires --memory-provider external")
    if args.include_external_codecache and args.memory_provider != "external":
        p.error("--include-external-codecache requires --memory-provider external")
    for name, value in (("--cache-capacity", args.cache_capacity),
                        ("--cache-l1-capacity", args.cache_l1_capacity)):
        if value < 2 or value & (value - 1):
            p.error(f"{name} must be a power of two >= 2")
    if args.cache_chain_capacity < 0:
        p.error("--cache-chain-capacity must be nonnegative")
    set_count = args.cache_l1_capacity // args.cache_l1_ways
    if (args.cache_l1_capacity % args.cache_l1_ways or set_count < 2 or
            set_count & (set_count - 1)):
        p.error("L1 capacity / ways must be a power-of-two set count >= 2")
    build(args.build.resolve(), args.output.resolve(), args.link, args.memory_provider,
          args.software_probe, args.compiler_allocator, args.include_softfloat,
          args.include_external_codecache,
          args.kwfex_headers.resolve() if args.kwfex_headers else None,
          args.cache_capacity, args.cache_l1_capacity, args.cache_l1_ways,
          args.cache_chain_capacity)
