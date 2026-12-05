# SPDX-License-Identifier: MIT
import importlib.util
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-d3d11-minigame.py"
FIXTURE = REPO_ROOT / "test" / "fixtures" / "d3d11-minigame-win64.c"
SPEC = importlib.util.spec_from_file_location("build_d3d11_minigame", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def run_builder(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        text=True,
        capture_output=True,
        env=env,
    )


class BuildD3d11MinigameTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = str(pathlib.Path(tmp) / "minigame.exe")
            bad_cases = [
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", out_exe, "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", out_exe, "--timeout-ms", "-1", "--dry-run"], "--timeout-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--timeout-ms", "4294967296", "--dry-run"], "--timeout-ms must be between 0 and 4294967295"),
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

            res_dir_manifest = run_builder(
                "--output", str(tmp_path / "minigame.exe"), "--manifest-out", str(tmp_path), "--dry-run"
            )
            self.assertNotEqual(res_dir_manifest.returncode, 0)
            self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

            colliding = str(tmp_path / "same.exe")
            res_collision = run_builder("--output", colliding, "--manifest-out", colliding, "--dry-run")
            self.assertNotEqual(res_collision.returncode, 0)
            self.assertIn("--manifest-out must differ from --output", res_collision.stderr)

    def test_dry_run_manifest_and_fixture_markers(self) -> None:
        src_text = FIXTURE.read_text(encoding="utf-8")
        for token in (
            "SPDX-License-Identifier: MIT",
            "MINIGAME_READY_OK",
            "MINIGAME_FRAME_STATE=",
            "MINIGAME_INPUT_DELTA=",
            "MINIGAME_PIXEL_CHANGE=1",
            "MINIGAME_INPUT_CHANGED_FRAME_OK",
            "MINIGAME_EXIT_OK",
            "0x0100u /* WM_KEYDOWN */",
            "0x0102u /* WM_CHAR */",
            "0x0201u /* WM_LBUTTONDOWN */",
            "0x90000000u, /* WS_POPUP | WS_VISIBLE */",
            "scd.BufferDesc.Format = 87; /* DXGI_FORMAT_B8G8R8A8_UNORM */",
            "MINIGAME_PIXEL_READBACK=",
            "MINIGAME_READBACK_MAP_FAIL=0x",
            "MINIGAME_STAGE=createwin",
            "MINIGAME_STAGE=device driver=hw fl=0x",
            "MINIGAME_STAGE=swapchain",
            "MINIGAME_STAGE=shaders",
            "MINIGAME_STAGE=warmup_present",
            "#define MINIGAME_USE_D3DCOMPILE 0",
            "CreateTexture2D",
            "CopyResource",
            "warmup < 3",
            "Sleep(150);",
            "0x1Bu /* VK_ESCAPE */",
            "0x51u /* 'Q' */",
            "WINDOW_WIDTH 640",
            "WINDOW_HEIGHT 480",
            "k_vs_dxbc",
            "k_ps_dxbc",
            "CreateRasterizerState",
            "RSSetState",
            "D3D11_CULL_NONE",
            "Sleep(500);",
        ):
            self.assertIn(token, src_text)
        self.assertIn("#if MINIGAME_USE_D3DCOMPILE", src_text)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            out_exe = tmp_path / "minigame.exe"
            manifest_path = tmp_path / "minigame.json"
            res = run_builder(
                "--output", str(out_exe),
                "--manifest-out", str(manifest_path),
                "--timeout-ms", "15000",
                "--hold-ms", "50",
                "--subsystem", "windows",
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            self.assertFalse(out_exe.exists())
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["format"], "PE32+")
            self.assertEqual(manifest["machine"], "AMD64")
            self.assertEqual(manifest["subsystem"], "WINDOWS_GUI")
            self.assertEqual(manifest["windowWidth"], 640)
            self.assertEqual(manifest["windowHeight"], 480)
            self.assertEqual(manifest["timeoutMs"], 15000)
            self.assertEqual(manifest["holdMs"], 50)
            self.assertTrue(manifest["embeddedDxbc"])
            self.assertFalse(manifest["useD3dCompile"])
            self.assertEqual(manifest["shaderModel"], "vs_4_0/ps_4_0")
            self.assertEqual(
                manifest["markers"],
                [
                    "MINIGAME_READY_OK",
                    "MINIGAME_FRAME_STATE=",
                    "MINIGAME_INPUT_DELTA=",
                    "MINIGAME_PIXEL_CHANGE=1",
                    "MINIGAME_INPUT_CHANGED_FRAME_OK",
                    "MINIGAME_EXIT_OK",
                ],
            )
            self.assertTrue(manifest["dryRun"])
            self.assertEqual(manifest["sizeBytes"], 0)
            self.assertIsNone(manifest["sha256"])

    def test_embedded_dxbc_containers_have_valid_headers_and_chunks(self) -> None:
        import re

        src_text = FIXTURE.read_text(encoding="utf-8")
        for sym in ("k_vs_dxbc", "k_ps_dxbc"):
            m = re.search(rf"{sym}\[(\d+)\]\s*=\s*\{{(.*?)\}};", src_text, re.S)
            self.assertIsNotNone(m, msg=f"missing {sym}")
            assert m is not None
            declared_len = int(m.group(1))
            raw = bytes(int(tok, 16) for tok in re.findall(r"0x[0-9a-fA-F]{2}", m.group(2)))
            self.assertEqual(len(raw), declared_len)
            self.assertEqual(raw[:4], b"DXBC")
            total_size = int.from_bytes(raw[24:28], "little")
            chunk_count = int.from_bytes(raw[28:32], "little")
            self.assertEqual(total_size, len(raw))
            self.assertEqual(chunk_count, 3)
            tags = []
            for idx in range(chunk_count):
                off = int.from_bytes(raw[32 + idx * 4 : 36 + idx * 4], "little")
                tags.append(raw[off : off + 4])
            self.assertEqual(tags, [b"ISGN", b"OSGN", b"SHDR"])

    def test_dxbc_modified_md5_checksums_are_valid(self) -> None:
        import math
        import re
        import struct

        s_shifts = [7, 12, 17, 22] * 4 + [5, 9, 14, 20] * 4 + [4, 11, 16, 23] * 4 + [6, 10, 15, 21] * 4
        k_table = [int(abs(math.sin(i + 1)) * (2**32)) & 0xFFFFFFFF for i in range(64)]

        def md5_compress(state: tuple[int, int, int, int], block: bytes) -> tuple[int, int, int, int]:
            a, b, c, d = state
            words = struct.unpack("<16I", block)
            for i in range(64):
                if i < 16:
                    f, g = (b & c) | ((~b) & d), i
                elif i < 32:
                    f, g = (d & b) | ((~d) & c), (5 * i + 1) % 16
                elif i < 48:
                    f, g = b ^ c ^ d, (3 * i + 5) % 16
                else:
                    f, g = c ^ (b | (~d)), (7 * i) % 16
                f = (f + a + k_table[i] + words[g]) & 0xFFFFFFFF
                a, d, c = d, c, b
                b = (b + ((f << s_shifts[i]) | (f >> (32 - s_shifts[i])))) & 0xFFFFFFFF
            return (
                (state[0] + a) & 0xFFFFFFFF,
                (state[1] + b) & 0xFFFFFFFF,
                (state[2] + c) & 0xFFFFFFFF,
                (state[3] + d) & 0xFFFFFFFF,
            )

        def dxbc_checksum(payload: bytes) -> bytes:
            state = (0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476)
            n = len(payload)
            full = (n // 64) * 64
            for off in range(0, full, 64):
                state = md5_compress(state, payload[off : off + 64])
            rem = payload[full:]
            last = bytearray(64)
            last[: len(rem)] = rem
            last[len(rem)] = 0x80
            if len(rem) >= 56:
                state = md5_compress(state, bytes(last))
                last = bytearray(64)
            nbits = n * 8
            struct.pack_into("<II", last, 56, nbits & 0xFFFFFFFF, ((nbits >> 2) | 1) & 0xFFFFFFFF)
            state = md5_compress(state, bytes(last))
            return struct.pack("<4I", *state)

        src_text = FIXTURE.read_text(encoding="utf-8")
        for sym in ("k_vs_dxbc", "k_ps_dxbc"):
            m = re.search(rf"{sym}\[(\d+)\]\s*=\s*\{{(.*?)\}};", src_text, re.S)
            self.assertIsNotNone(m, msg=f"missing {sym}")
            assert m is not None
            raw = bytes(int(tok, 16) for tok in re.findall(r"0x[0-9a-fA-F]{2}", m.group(2)))
            self.assertEqual(raw[4:20], dxbc_checksum(raw[20:]), msg=f"DXBC checksum mismatch for {sym}")

    def test_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            res = run_builder("--output", str(pathlib.Path(tmp) / "minigame.exe"), env=env)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("clang not found or not executable", res.stderr)

    def test_verify_pe64_header_accepts_amd64_and_rejects_pe32_or_corrupt(self) -> None:
        def make_pe64(machine: int, opt_magic: int, subsystem: int | None = None) -> bytearray:
            buf = bytearray(0xA0 if subsystem is not None else 0x80)
            buf[0:2] = b"MZ"
            buf[0x3C:0x40] = (0x40).to_bytes(4, "little")
            buf[0x40:0x44] = b"PE\x00\x00"
            buf[0x44:0x46] = machine.to_bytes(2, "little")
            buf[0x58:0x5A] = opt_magic.to_bytes(2, "little")
            if subsystem is not None:
                buf[0x9C:0x9E] = subsystem.to_bytes(2, "little")
            return buf

        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B)))
        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B, subsystem=3)), expected_subsystem=3)
        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B, subsystem=2)), expected_subsystem=2)
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ subsystem 2, got 3"):
            MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B, subsystem=3)), expected_subsystem=2)
        with self.assertRaisesRegex(RuntimeError, "missing MZ"):
            MOD.verify_pe64_header(b"BAD")
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ AMD64 machine 0x8664"):
            MOD.verify_pe64_header(bytes(make_pe64(0x014C, 0x020B)))
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ optional magic 0x020b"):
            MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x010B)))

    def test_offline_compile_and_pe64_verification(self) -> None:
        has_tools = all(
            shutil.which(tool) is not None
            for tool in ("clang", "lld-link")
        ) and any(
            shutil.which(tool) is not None
            for tool in ("llvm-dlltool", "llvm-dlltool-18", "llvm-dlltool-22")
        )
        if not has_tools:
            self.skipTest("clang/lld-link/llvm-dlltool not available in PATH")

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            for subsystem, expected_code in (("console", 3), ("windows", 2)):
                out_exe = tmp_path / f"minigame_{subsystem}.exe"
                manifest_path = tmp_path / f"minigame_{subsystem}.json"
                res = run_builder(
                    "--output", str(out_exe),
                    "--subsystem", subsystem,
                    "--manifest-out", str(manifest_path),
                )
                self.assertEqual(res.returncode, 0, msg=res.stderr)
                self.assertTrue(out_exe.is_file())
                exe_bytes = out_exe.read_bytes()
                MOD.verify_pe64_header(exe_bytes, expected_subsystem=expected_code)
                manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                self.assertFalse(manifest["dryRun"])
                self.assertEqual(manifest["sizeBytes"], len(exe_bytes))
                self.assertIsNotNone(manifest["sha256"])
                self.assertTrue(manifest["embeddedDxbc"])
                self.assertFalse(manifest["useD3dCompile"])
                self.assertNotIn(b"d3dcompiler_47.dll", exe_bytes)
                self.assertNotIn(b"D3DCompile", exe_bytes)

            d3dcompile_exe = tmp_path / "minigame_d3dcompile.exe"
            d3dcompile_mf = tmp_path / "minigame_d3dcompile.json"
            res_dc = run_builder(
                "--output", str(d3dcompile_exe),
                "--use-d3dcompile",
                "--manifest-out", str(d3dcompile_mf),
            )
            self.assertEqual(res_dc.returncode, 0, msg=res_dc.stderr)
            dc_bytes = d3dcompile_exe.read_bytes()
            MOD.verify_pe64_header(dc_bytes, expected_subsystem=3)
            self.assertIn(b"d3dcompiler_47.dll", dc_bytes)
            self.assertIn(b"D3DCompile", dc_bytes)
            dc_manifest = json.loads(d3dcompile_mf.read_text(encoding="utf-8"))
            self.assertTrue(dc_manifest["useD3dCompile"])
            self.assertFalse(dc_manifest["embeddedDxbc"])

    def test_com_vtable_slot_indices_match_d3d11_abi(self) -> None:
        import re

        src_text = FIXTURE.read_text(encoding="utf-8")

        def parse_vtbl_slots(vtbl_name: str) -> list[str]:
            m = re.search(rf"typedef struct {vtbl_name}\s*\{{(.*?)\}}\s*{vtbl_name};", src_text, re.S)
            self.assertIsNotNone(m, msg=f"missing {vtbl_name}")
            assert m is not None
            return [ln.strip() for ln in m.group(1).splitlines() if ln.strip() and not ln.strip().startswith("/*")]

        sc_slots = parse_vtbl_slots("IDXGISwapChainVtbl")
        self.assertEqual(len(sc_slots), 10)
        self.assertIn("(*Present)", sc_slots[8])
        self.assertIn("(*GetBuffer)", sc_slots[9])

        dev_slots = parse_vtbl_slots("ID3D11DeviceVtbl")
        self.assertEqual(len(dev_slots), 23)
        self.assertIn("(*CreateBuffer)", dev_slots[3])
        self.assertIn("(*CreateTexture2D)", dev_slots[5])
        self.assertIn("(*CreateRenderTargetView)", dev_slots[9])
        self.assertIn("(*CreateInputLayout)", dev_slots[11])
        self.assertIn("(*CreateVertexShader)", dev_slots[12])
        self.assertIn("(*CreatePixelShader)", dev_slots[15])
        self.assertIn("(*CreateRasterizerState)", dev_slots[22])

        ctx_slots = parse_vtbl_slots("ID3D11DeviceContextVtbl")
        self.assertEqual(len(ctx_slots), 112)
        self.assertIn("(*PSSetShader)", ctx_slots[9])
        self.assertIn("(*VSSetShader)", ctx_slots[11])
        self.assertIn("(*Draw)", ctx_slots[13])
        self.assertIn("(*Map)", ctx_slots[14])
        self.assertIn("(*Unmap)", ctx_slots[15])
        self.assertIn("(*IASetInputLayout)", ctx_slots[17])
        self.assertIn("(*IASetVertexBuffers)", ctx_slots[18])
        self.assertIn("(*IASetPrimitiveTopology)", ctx_slots[24])
        self.assertIn("(*OMSetRenderTargets)", ctx_slots[33])
        self.assertIn("(*RSSetState)", ctx_slots[43])
        self.assertIn("(*RSSetViewports)", ctx_slots[44])
        self.assertIn("(*CopyResource)", ctx_slots[47])
        self.assertIn("(*UpdateSubresource)", ctx_slots[48])
        self.assertIn("(*ClearRenderTargetView)", ctx_slots[50])
        self.assertIn("(*Flush)", ctx_slots[111])


if __name__ == "__main__":
    unittest.main()
