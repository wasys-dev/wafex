import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-wow64-probe.py"
SPEC = importlib.util.spec_from_file_location("build_wow64_probe", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def run_builder(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        text=True,
        capture_output=True,
    )


class BuildWow64ProbeTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = str(pathlib.Path(tmp) / "wow64_probe.exe")
            bad_cases = [
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", out_exe, "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", out_exe, "--gui", "--d3d9", "--dry-run"], "not allowed with argument"),
                (["--output", out_exe, "--no-draw", "--dry-run"], "--no-draw requires --d3d9-draw or --d3d11-draw"),
                (["--output", out_exe, "--hold-ms", "-1", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--hold-ms", "4294967296", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--subsystem", "invalid", "--dry-run"], "invalid choice: 'invalid'"),
            ]
            for cli_args, expected_err in bad_cases:
                res = run_builder(*cli_args)
                self.assertNotEqual(res.returncode, 0, msg=f"expected failure for {cli_args}")
                self.assertIn(expected_err, res.stderr, msg=f"stderr mismatch for {cli_args}")

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            res_dir_out = run_builder("--output", str(tmp_path), "--dry-run")
            self.assertNotEqual(res_dir_out.returncode, 0)
            self.assertIn("--output must not be a directory", res_dir_out.stderr)

            res_dir_manifest = run_builder("--output", str(tmp_path / "probe.exe"), "--manifest-out", str(tmp_path), "--dry-run")
            self.assertNotEqual(res_dir_manifest.returncode, 0)
            self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

            colliding = str(tmp_path / "same.exe")
            res_collision = run_builder("--output", colliding, "--manifest-out", colliding, "--dry-run")
            self.assertNotEqual(res_collision.returncode, 0)
            self.assertIn("--manifest-out must differ from --output", res_collision.stderr)

    def test_dry_run_manifests_for_all_probe_modes(self) -> None:
        modes = [
            ([], "WOW64_PROBE_OK", {"gui": False, "d3d9": False, "d3d9Draw": False, "d3d11": False, "d3d11Draw": False, "noDraw": False, "holdMs": 0}),
            (["--gui"], "WOW64_GUI_PROBE_OK", {"gui": True}),
            (["--d3d9"], "WOW64_D3D9_PROBE_OK", {"d3d9": True}),
            (["--d3d9-draw", "--no-draw", "--hold-ms", "250"], "WOW64_D3D9_DRAW_OK", {"d3d9Draw": True, "noDraw": True, "holdMs": 250}),
            (["--d3d11"], "WOW64_D3D11_PROBE_OK", {"d3d11": True}),
            (["--d3d11-draw", "--no-draw"], "WOW64_D3D11_DRAW_OK", {"d3d11Draw": True, "noDraw": True, "subsystem": "WINDOWS_CUI"}),
            (["--subsystem", "windows"], "WOW64_PROBE_OK", {"subsystem": "WINDOWS_GUI"}),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            for idx, (extra_args, expected_marker, expected_fields) in enumerate(modes):
                out_exe = tmp_path / f"probe_{idx}.exe"
                manifest_path = tmp_path / f"manifest_{idx}.json"
                res = run_builder(
                    "--output", str(out_exe),
                    "--manifest-out", str(manifest_path),
                    "--dry-run",
                    *extra_args,
                )
                self.assertEqual(res.returncode, 0, msg=res.stderr)
                self.assertFalse(out_exe.exists())
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                self.assertEqual(manifest["format"], "PE32")
                self.assertEqual(manifest["machine"], "I386")
                self.assertEqual(manifest["machineCode"], "0x014c")
                self.assertEqual(manifest["optionalMagic"], "0x10b")
                self.assertEqual(manifest["marker"], expected_marker)
                self.assertTrue(manifest["dryRun"])
                self.assertEqual(manifest["sizeBytes"], 0)
                self.assertIsNone(manifest["sha256"])
                for key, val in expected_fields.items():
                    self.assertEqual(manifest[key], val, msg=f"mismatch on {key} for {extra_args}")

    def test_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = pathlib.Path(tmp) / "probe.exe"
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--output", str(out_exe)],
                text=True,
                capture_output=True,
                env=env,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("clang not found or not executable", res.stderr)

    def test_verify_pe32_header_accepts_i386_pe32_and_rejects_pe32_plus_or_corrupt(self) -> None:
        def make_pe(machine: int, opt_magic: int, subsystem: int | None = None) -> bytearray:
            buf = bytearray(0xA0 if subsystem is not None else 0x80)
            buf[0:2] = b"MZ"
            buf[0x3C:0x40] = (0x40).to_bytes(4, "little")
            buf[0x40:0x44] = b"PE\x00\x00"
            buf[0x44:0x46] = machine.to_bytes(2, "little")
            buf[0x58:0x5A] = opt_magic.to_bytes(2, "little")
            if subsystem is not None:
                buf[0x9C:0x9E] = subsystem.to_bytes(2, "little")
            return buf

        MOD.verify_pe32_header(bytes(make_pe(0x014C, 0x010B)))
        MOD.verify_pe32_header(bytes(make_pe(0x014C, 0x010B, subsystem=3)), expected_subsystem=3)
        MOD.verify_pe32_header(bytes(make_pe(0x014C, 0x010B, subsystem=2)), expected_subsystem=2)
        with self.assertRaisesRegex(RuntimeError, "Expected PE32 subsystem 2, got 3"):
            MOD.verify_pe32_header(bytes(make_pe(0x014C, 0x010B, subsystem=3)), expected_subsystem=2)
        with self.assertRaisesRegex(RuntimeError, "truncated before PE32 subsystem field"):
            MOD.verify_pe32_header(bytes(make_pe(0x014C, 0x010B)), expected_subsystem=3)

        with self.assertRaisesRegex(RuntimeError, "missing MZ"):
            MOD.verify_pe32_header(b"BAD")
        with self.assertRaisesRegex(RuntimeError, "invalid e_lfanew"):
            bad_off = make_pe(0x014C, 0x010B)
            bad_off[0x3C:0x40] = (0x10).to_bytes(4, "little")
            MOD.verify_pe32_header(bytes(bad_off))
        with self.assertRaisesRegex(RuntimeError, "missing PE signature"):
            bad_sig = make_pe(0x014C, 0x010B)
            bad_sig[0x40:0x44] = b"XX\x00\x00"
            MOD.verify_pe32_header(bytes(bad_sig))
        with self.assertRaisesRegex(RuntimeError, "Expected PE32 i386 machine 0x014c"):
            MOD.verify_pe32_header(bytes(make_pe(0x8664, 0x010B)))
        with self.assertRaisesRegex(RuntimeError, "Expected PE32 optional magic 0x010b"):
            MOD.verify_pe32_header(bytes(make_pe(0x014C, 0x020B)))

    def test_draw_probes_fix_stack_overflow_and_d3d11_uses_real_triangle_draw(self) -> None:
        src = SCRIPT.read_text(encoding="utf-8")
        self.assertNotIn("char px_msg[45]", src)
        self.assertNotIn("char px_msg[33]", src)
        self.assertEqual(src.count("char px_msg[64];"), 2)
        self.assertIn('static const char mid[] = " CORNER=0x";', src)
        self.assertIn("ctx->lpVtbl->Draw(ctx, 3u, 0u);", src)
        self.assertIn("WOW64_D3D11_DRAW_FAIL=shaders\\n", src)

    def test_stage_progress_markers_and_hex_error_formatting(self) -> None:
        src = SCRIPT.read_text(encoding="utf-8")
        for marker in (
            "WOW64_D3D9_STAGE=loadlib",
            "WOW64_D3D9_STAGE=create9",
            "WOW64_D3D9_STAGE=create_window",
            "WOW64_D3D9_STAGE=create_device",
            "WOW64_D3D9_STAGE=present",
            "WOW64_D3D11_STAGE=loadlib",
            "WOW64_D3D11_STAGE=createdev",
            "WOW64_D3D11_STAGE=create_window",
            "WOW64_D3D11_STAGE=create_device",
            "WOW64_D3D11_STAGE=present",
            " dt_ms=",
            "WOW64_D3D9_PROBE_ERR=",
            "WOW64_D3D9_DRAW_ERR=",
            "WOW64_D3D11_PROBE_ERR=",
            "WOW64_D3D11_DRAW_ERR=",
        ):
            self.assertIn(marker, src)
        self.assertIn("static void print_stage(const char* prefix, size_t prefix_len, uint32_t dt_ms)", src)
        self.assertIn("const DWORD start_tick = GetTickCount();", src)
        self.assertIn("static void print_hex_err(const char* prefix, size_t prefix_len, uint32_t code)", src)
        self.assertIn("char buf[64];", src)
        self.assertNotIn("d3dcompiler_47.dll", src)
        self.assertNotIn("D3DCompile", src)
        self.assertIn("k_vs_dxbc", src)
        self.assertIn("k_ps_dxbc", src)

    def test_no_draw_mode_shares_clear_color_and_guards_draw_in_d3d9_and_d3d11(self) -> None:
        src = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("0xFF102040u", src)
        self.assertIn("static const float clear_color[4] = {16.0f / 255.0f, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f};", src)
        self.assertEqual(src.count("#if WOW64_NO_DRAW"), 2)
        self.assertEqual(src.count("if ((center & 0x00FFFFFFu) != (corner & 0x00FFFFFFu))"), 2)
        self.assertIn("Skip triangle draw in --d3d9-draw / --d3d11-draw", src)

    def test_draw_probes_use_640x480_three_presents_and_terminate_cleanly(self) -> None:
        src = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('CreateWindowExA(0, cls_name, "FEX WoW64 D3D9 Draw", 0x90000000u, 0, 0, 640, 480', src)
        self.assertIn('CreateWindowExA(0, cls_name, "FEX WoW64 D3D11 Draw", 0x90000000u, 0, 0, 640, 480', src)
        self.assertEqual(src.count("for (int frame = 0; frame < 3; ++frame)"), 2)
        self.assertEqual(src.count("DestroyWindow(hwnd);"), 3)
        self.assertGreaterEqual(src.count("FlushFileBuffers(GetStdHandle(STD_OUTPUT_HANDLE));"), 3)
        self.assertLess(src.index("DestroyWindow(hwnd);"), src.index("TerminateProcess(GetCurrentProcess(), 0);"))
        self.assertIn("TerminateProcess(GetCurrentProcess(), 0);", src)
        self.assertIn("sd.BufferDesc.Format = 87u;", src)
        self.assertIn("st_desc.Format = 87u;", src)
        self.assertNotIn("Format = 28u;", src)

    def test_com_vtable_slot_static_asserts_present(self) -> None:
        src = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("offsetof(ID3D11DeviceContextVtbl, ClearRenderTargetView) == 50u * 4u", src)
        self.assertIn("offsetof(ID3D11DeviceContextVtbl, CopyResource) == 47u * 4u", src)
        self.assertIn("offsetof(ID3D11DeviceContextVtbl, Flush) == 111u * 4u", src)
        self.assertIn("sizeof(ID3D11DeviceContextVtbl) == 112u * 4u", src)
        self.assertIn("ctx->lpVtbl->Flush(ctx);", src)
        self.assertLess(src.index("ctx->lpVtbl->CopyResource(ctx, staging, backbuf);"), src.index("ctx->lpVtbl->Flush(ctx);"))
        self.assertLess(src.index("ctx->lpVtbl->Flush(ctx);"), src.index("ctx->lpVtbl->Map(ctx, staging,"))
        self.assertLess(src.index("ctx->lpVtbl->Unmap(ctx, staging, 0u);"), src.index("sc->lpVtbl->Present(sc, 0u, 0u);"))
        self.assertIn("offsetof(ID3D11DeviceContextVtbl, Draw) == 13u * 4u", src)
        self.assertIn("offsetof(IDirect3DDevice9Vtbl, DrawPrimitiveUP) == 83u * 4u", src)
        self.assertIn("offsetof(IDXGIDeviceVtbl, GetAdapter) == 7u * 4u", src)
        self.assertIn("offsetof(IDXGIAdapterVtbl, GetParent) == 6u * 4u", src)
        self.assertIn("offsetof(IDXGIFactoryVtbl, CreateSwapChain) == 10u * 4u", src)
        self.assertIn("WOW64_D3D11_STAGE=create_device dt_ms=", src)
        self.assertIn("WOW64_D3D11_STAGE=create_swapchain", src)
        self.assertIn("WOW64_D3D11_DRAW_FAIL=create_device hr=", src)
        self.assertIn("offsetof(ID3D11DeviceVtbl, CreateRasterizerState) == 22u * 4u", src)
        self.assertIn("offsetof(ID3D11DeviceContextVtbl, RSSetState) == 43u * 4u", src)
        self.assertIn("D3D11_CULL_NONE", src)
        self.assertIn("ctx->lpVtbl->RSSetState(ctx, rs_state);", src)
        self.assertIn("SetUnhandledExceptionFilter(wow64_d3d11_draw_seh_filter);", src)
        self.assertIn("WOW64_D3D11_DRAW_FAIL=seh code=", src)
        self.assertIn("AddVectoredExceptionHandler(1u, wow64_d3d11_draw_veh_handler);", src)
        self.assertIn("WOW64_D3D11_DRAW_VEH=code=", src)
        self.assertIn("offsetof(IDXGIFactory1Vtbl, EnumAdapters1) == 12u * 4u", src)
        self.assertIn('wow64_d3d11_log_loadlib("load_dxgi", "dxgi.dll")', src)
        self.assertIn('wow64_d3d11_log_loadlib("load_winevulkan", "winevulkan.dll")', src)
        self.assertIn("WOW64_D3D11_STAGE=dxgi_factory ok=", src)
        self.assertIn("WOW64_D3D11_STAGE=dxgi_adapter0 hr=", src)
        self.assertIn('wow64_d3d11_log_module_path("load_d3d11", d3d11_mod, 0u)', src)
        self.assertIn("WOW64_D3D11_STAGE=calling_create_device_hw", src)
        self.assertIn("WOW64_D3D11_STAGE=calling_create_device_adapter0", src)
        self.assertIn("WOW64_D3D11_STAGE=calling_create_device_warp", src)
        self.assertIn("offsetof(IDXGIAdapter1Vtbl, GetDesc1) == 10u * 4u", src)
        self.assertIn("sizeof(DXGI_ADAPTER_DESC1) == 296u", src)

    def test_thread_diag_compiles_pe32_with_create_thread_and_stage_marker(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_exe = pathlib.Path(td) / "wow64_thread_diag.exe"
            manifest_out = pathlib.Path(td) / "wow64_thread_diag.json"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--d3d11-draw",
                    "--thread-diag",
                    "--output",
                    str(out_exe),
                    "--manifest-out",
                    str(manifest_out),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            pe_bytes = out_exe.read_bytes()
            MOD.verify_pe32_header(pe_bytes)
            self.assertIn(b"WOW64_D3D11_STAGE=thread_diag ok=", pe_bytes)
            self.assertIn(b"CreateThread", pe_bytes)

    def test_d3d9_and_d3d11_draw_stage_timings_and_clean_teardown(self):
        with tempfile.TemporaryDirectory() as tmpdir:
            for flag, stages in (
                (
                    "--d3d9-draw",
                    [
                        b"WOW64_D3D9_STAGE=create_window",
                        b"WOW64_D3D9_STAGE=loadlib",
                        b"WOW64_D3D9_STAGE=create9",
                        b"WOW64_D3D9_STAGE=create_device",
                        b"WOW64_D3D9_STAGE=draw",
                        b"WOW64_D3D9_STAGE=present",
                        b"WOW64_D3D9_DRAW_OK",
                    ],
                ),
                (
                    "--d3d11-draw",
                    [
                        b"WOW64_D3D11_STAGE=create_window",
                        b"WOW64_D3D11_STAGE=loadlib",
                        b"WOW64_D3D11_STAGE=calling_create_device",
                        b"WOW64_D3D11_STAGE=create_device",
                        b"WOW64_D3D11_STAGE=create_swapchain",
                        b"WOW64_D3D11_STAGE=draw",
                        b"WOW64_D3D11_STAGE=present",
                        b"WOW64_D3D11_DRAW_OK",
                    ],
                ),
            ):
                out_exe = pathlib.Path(tmpdir) / f"probe-{flag.lstrip('-')}.exe"
                res = subprocess.run(
                    [sys.executable, str(SCRIPT), flag, "--output", str(out_exe)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(res.returncode, 0, msg=res.stderr)
                pe_bytes = out_exe.read_bytes()
                MOD.verify_pe32_header(pe_bytes)
                for marker in stages:
                    self.assertIn(marker, pe_bytes)
                self.assertIn(b"DestroyWindow", pe_bytes)
                self.assertIn(b"FlushFileBuffers", pe_bytes)
                self.assertIn(b"TerminateProcess", pe_bytes)


if __name__ == "__main__":
    unittest.main()
