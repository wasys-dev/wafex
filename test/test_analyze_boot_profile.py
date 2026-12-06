#!/usr/bin/env python3
"""Unit tests for scripts/analyze-boot-profile.py."""

from __future__ import annotations

import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts" / "analyze-boot-profile.py"

spec = importlib.util.spec_from_file_location("analyze_boot_profile", SCRIPT)
assert spec and spec.loader
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


SAMPLE_BASELINE = """\
[+  0.50s] Round 1: DXVK_XWAYLAND_READY=1 elapsed=6.85s
[+ 470.00s] Round 1: DXVK_EXPLORER_READY=1 reason=sleep2 elapsed=464s
[+ 470.10s] Round 1: WINE_READY_OK=1 reason=explorer-desktop
[+ 500.00s] Round 1: [APP] [fex-slow-sys] tid=76 ms=1000 sys=0 rip=0x1 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x10
[+ 510.00s] Round 1: [APP] [fex-slow-sys] tid=80 ms=2500 sys=262 rip=0x2 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/ntdll.so+0x20
[+ 511.00s] Round 1: [APP] [fex-spin-sys] tid=76 syscalls=50000 sys=0 rip=0x3 mod=/usr/lib/x86_64-linux-gnu/libfontconfig.so.1+0x30
[+ 512.00s] Round 1: [APP] [fex-sample] tid=76 dt_ms=2000 steps=100 cont=50 sys_cnt=50 reason=1 sys=0 rip=0x4 mod=/usr/lib/x86_64-linux-gnu/libexpat.so.1+0x40
[+ 513.00s] Round 1: [APP] [fex-sample] tid=76 dt_ms=2000 steps=100 cont=50 sys_cnt=50 reason=1 sys=0 rip=0x5 mod=/usr/lib/x86_64-linux-gnu/libexpat.so.1+0x44
[+ 514.00s] Round 1: [APP] [fex-mmap] tid=76 seq=1 sys=9 ret=0xffffffffffffffef err=-17 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/ntdll.so+0x50
[+ 515.00s] Round 1: [APP] [fex-mmap] tid=76 seq=2 sys=9 ret=0x7ffffe000000 err=0 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x60
[+ 516.00s] Round 1: [APP] [fex-mmap] tid=80 seq=3 sys=9 ret=0xffffffffffffffef err=-17 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/ntdll.so+0x50
[+ 600.00s] Round 1: [APP] DX11_CREATEWIN_OK
[+ 610.00s] Round 1: [APP] DX11_DEVICE_OK
[+ 620.00s] Round 1: [APP] DX11_FRAMES_OK
[+ 810.00s] Round 1: DXVK_APP_EXIT=0 elapsed=807s
"""

SAMPLE_OPTIMIZED = """\
Round 1: DXVK_TIMING xwayland_s=5.00 explorer_s=120.0 app_s=200.0
Round 1: [APP] [fex-slow-sys] tid=76 ms=500 sys=0 rip=0x1 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x10
Round 1: [APP] [fex-sample] tid=76 dt_ms=1000 steps=100 cont=50 sys_cnt=50 reason=1 sys=0 rip=0x4 mod=/usr/lib/x86_64-linux-gnu/libexpat.so.1+0x40
Round 1: [APP] DX11_FRAMES_OK
Round 1: DXVK_APP_EXIT=0 elapsed=200s
"""


class AnalyzeBootProfileTests(unittest.TestCase):
    def test_parse_stages_milestones_and_hotspots(self) -> None:
        report = mod.parse_boot_log_text(SAMPLE_BASELINE)
        self.assertEqual(report["stages"]["xwayland_s"], 6.85)
        self.assertEqual(report["stages"]["explorer_s"], 464.0)
        self.assertEqual(report["stages"]["wine_ready_ts_s"], 470.1)
        self.assertEqual(report["stages"]["app_s"], 807.0)
        self.assertEqual(report["stages"]["app_exit_code"], 0)
        self.assertEqual([m["name"] for m in report["milestones"]], ["DX11_CREATEWIN_OK", "DX11_DEVICE_OK", "DX11_FRAMES_OK"])

        self.assertEqual(report["slow_sys"]["total_ms"], 3500)
        self.assertEqual(report["slow_sys"]["by_sys"]["262"], 2500)
        self.assertEqual(report["slow_sys"]["by_module"]["ntdll.so"], 2500)
        self.assertEqual(report["slow_sys"]["by_module"]["libc.so.6"], 1000)

        self.assertEqual(report["spin_sys"]["total_hits"], 1)
        self.assertEqual(report["spin_sys"]["by_module"][0]["module"], "libfontconfig.so.1")
        self.assertEqual(report["spin_sys"]["by_module"][0]["syscalls"], 50000)

        self.assertEqual(report["sample"]["total_hits"], 2)
        self.assertEqual(report["sample"]["by_module"][0]["module"], "libexpat.so.1")
        self.assertEqual(report["sample"]["by_module"][0]["hits"], 2)

        self.assertEqual(report["mmap"]["total_events"], 3)
        self.assertEqual(report["mmap"]["total_eexist_retries"], 2)
        self.assertEqual(
            {(r["tid"], r["eexist_retries"]) for r in report["mmap"]["eexist_by_tid"]},
            {("76", 1), ("80", 1)},
        )

    def test_cli_json_markdown_and_compare(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base_path = Path(tmp) / "base.log"
            opt_path = Path(tmp) / "opt.log"
            base_path.write_text(SAMPLE_BASELINE, encoding="utf-8")
            opt_path.write_text(SAMPLE_OPTIMIZED, encoding="utf-8")

            res_json = subprocess.run(
                [sys.executable, str(SCRIPT), "--json", str(base_path)],
                check=True,
                capture_output=True,
                text=True,
            )
            payload = json.loads(res_json.stdout)
            self.assertEqual(payload["slow_sys"]["total_ms"], 3500)

            res_cmp = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(base_path), str(opt_path), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            cmp_payload = json.loads(res_cmp.stdout)
            rows_by_metric = {r["metric"]: r for r in cmp_payload["rows"]}
            self.assertEqual(rows_by_metric["app_s"]["speedup"], 4.035)
            self.assertEqual(rows_by_metric["slow_sys_ms"]["speedup"], 7.0)

            res_md = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(base_path), str(opt_path), "--markdown"],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("Boot Profile Comparison", res_md.stdout)
            self.assertIn("4.04x", res_md.stdout)

            res_missing = subprocess.run(
                [sys.executable, str(SCRIPT), str(Path(tmp) / "missing.log")],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_missing.returncode, 2)

    def test_compare_regression_all_metrics_and_missing_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base_path = Path(tmp) / "base.log"
            opt_path = Path(tmp) / "opt.log"
            base_path.write_text(SAMPLE_BASELINE, encoding="utf-8")
            opt_path.write_text(SAMPLE_OPTIMIZED, encoding="utf-8")

            res_cmp = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(base_path), str(opt_path), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            cmp_payload = json.loads(res_cmp.stdout)
            rows = {r["metric"]: r for r in cmp_payload["rows"]}
            self.assertEqual(rows["xwayland_s"]["baseline"], 6.85)
            self.assertEqual(rows["xwayland_s"]["optimized"], 5.0)
            self.assertEqual(rows["xwayland_s"]["speedup"], 1.37)
            self.assertEqual(rows["explorer_s"]["baseline"], 464.0)
            self.assertEqual(rows["explorer_s"]["optimized"], 120.0)
            self.assertEqual(rows["spin_sys_hits"]["baseline"], 1)
            self.assertEqual(rows["spin_sys_hits"]["optimized"], 0)
            self.assertEqual(rows["sample_hits"]["baseline"], 2)
            self.assertEqual(rows["sample_hits"]["optimized"], 1)
            self.assertEqual(rows["mmap_eexist_retries"]["baseline"], 2)
            self.assertEqual(rows["mmap_eexist_retries"]["optimized"], 0)

            res_bad_cmp = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(base_path), str(Path(tmp) / "nope.log")],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_bad_cmp.returncode, 2)

    def test_cube_milestones_and_json_out_guards(self) -> None:
        cube_log = "\n".join(
            [
                "[+  1.00s] Round 1: DXVK_TIMING xwayland_s=0.800 explorer_s=3.200 app_s=12.500",
                "[+  2.00s] Round 1: [APP] DX11_CUBE_CREATEWIN_OK",
                "[+  2.10s] Round 1: [APP] DX11_CUBE_DEVICE_OK",
                "[+  2.20s] Round 1: [APP] DX11_CUBE_SWAPCHAIN_OK",
                "[+  2.30s] Round 1: [APP] DX11_CUBE_RESOURCES_OK",
                "[+  2.40s] Round 1: [APP] DX11_CUBE_SHADERS_OK",
                "[+  2.50s] Round 1: [APP] DX11_CUBE_FRAME0_OK",
                "[+  3.00s] Round 1: [APP] DX11_CUBE_FRAMES_OK",
                "[+  3.10s] Round 1: DXVK_APP_EXIT=0 elapsed=12.500s",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            log_path = Path(tmp) / "cube.log"
            json_out = Path(tmp) / "nested" / "cube-report.json"
            log_path.write_text(cube_log, encoding="utf-8")

            res = subprocess.run(
                [sys.executable, str(SCRIPT), str(log_path), "--markdown", "--json-out", str(json_out)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("DX11_CUBE_FRAMES_OK", res.stdout)
            saved = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertEqual(saved["stages"]["xwayland_s"], 0.8)
            self.assertEqual(saved["stages"]["explorer_s"], 3.2)
            self.assertEqual(saved["stages"]["app_s"], 12.5)
            self.assertEqual(
                [m["name"] for m in saved["milestones"]],
                [
                    "DX11_CUBE_CREATEWIN_OK",
                    "DX11_CUBE_DEVICE_OK",
                    "DX11_CUBE_SWAPCHAIN_OK",
                    "DX11_CUBE_RESOURCES_OK",
                    "DX11_CUBE_SHADERS_OK",
                    "DX11_CUBE_FRAME0_OK",
                    "DX11_CUBE_FRAMES_OK",
                ],
            )

            # Rejects directory --json-out and input-file collision
            res_dir = subprocess.run(
                [sys.executable, str(SCRIPT), str(log_path), "--json-out", tmp],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_dir.returncode, 2)
            self.assertIn("--json-out points to a directory", res_dir.stderr)

            res_collide = subprocess.run(
                [sys.executable, str(SCRIPT), str(log_path), "--json-out", str(log_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_collide.returncode, 2)
            self.assertIn("--json-out must not point to input file", res_collide.stderr)

    def test_d3d9_cube_d3d11_scene_wineserver_and_code_cache_stats(self) -> None:
        mixed_log = "\n".join(
            [
                "[+  0.20s] Round 1: DXVK_XWAYLAND_READY=1 elapsed=0.20s",
                "[+  0.25s] Round 1: DXVK_WINEPREFIX_STAT dev=fe00 ino=b8 uid=0 expected=server-fe00-b8",
                "[+  0.26s] Round 1: DXVK_WINESERVER_READY=1 elapsed=0.01s",
                "[+  0.27s] Round 1: DXVK_WINESERVER_SOCK=/tmp/.wine-0/server-fe00-b8/socket",
                "[+  2.00s] Round 1: [APP] DX9_CUBE_CREATEWIN_OK",
                "[+  2.10s] Round 1: [APP] DX9_CUBE_CREATE9_OK",
                "[+  2.20s] Round 1: [APP] DX9_CUBE_DEVICE_OK",
                "[+  2.30s] Round 1: [APP] DX9_CUBE_RESOURCES_OK",
                "[+  2.40s] Round 1: [APP] DX9_CUBE_FRAME0_OK",
                "[+  2.50s] Round 1: [APP] DX9_CUBE_FRAMES_OK",
                "[+  3.00s] Round 2: [APP] DX11_SCENE_CREATEWIN_OK",
                "[+  3.10s] Round 2: [APP] DX11_SCENE_DEVICE_OK",
                "[+  3.20s] Round 2: [APP] DX11_SCENE_SWAPCHAIN_OK",
                "[+  3.30s] Round 2: [APP] DX11_SCENE_RESOURCES_OK",
                "[+  3.40s] Round 2: [APP] DX11_SCENE_SHADERS_OK",
                "[+  3.50s] Round 2: [APP] DX11_SCENE_FRAME0_OK",
                "[+  3.60s] Round 2: [APP] DX11_SCENE_FRAMES_OK",
                'CODE_CACHE_STATS: {"entries": 120, "hits": 95, "misses": 25, "stores": 25}',
                "[+  4.00s] Round 2: DXVK_APP_EXIT=0 elapsed=3.80s",
            ]
        )
        report = mod.parse_boot_log_text(mixed_log)
        self.assertEqual(
            [m["name"] for m in report["milestones"]],
            [
                "DX9_CUBE_CREATEWIN_OK",
                "DX9_CUBE_CREATE9_OK",
                "DX9_CUBE_DEVICE_OK",
                "DX9_CUBE_RESOURCES_OK",
                "DX9_CUBE_FRAME0_OK",
                "DX9_CUBE_FRAMES_OK",
                "DX11_SCENE_CREATEWIN_OK",
                "DX11_SCENE_DEVICE_OK",
                "DX11_SCENE_SWAPCHAIN_OK",
                "DX11_SCENE_RESOURCES_OK",
                "DX11_SCENE_SHADERS_OK",
                "DX11_SCENE_FRAME0_OK",
                "DX11_SCENE_FRAMES_OK",
            ],
        )
        self.assertEqual(report["wineserver"]["ready"], True)
        self.assertEqual(report["wineserver"]["elapsed_s"], 0.01)
        self.assertEqual(report["wineserver"]["sock"], "/tmp/.wine-0/server-fe00-b8/socket")
        self.assertEqual(
            report["wineserver"]["wineprefix_stat"],
            {"dev": "fe00", "ino": "b8", "uid": "0", "expected": "server-fe00-b8"},
        )
        self.assertEqual(
            report["code_cache_stats"],
            {"entries": 120, "hits": 95, "misses": 25, "stores": 25},
        )
        md = mod.format_markdown_report(report)
        self.assertIn("### Wineserver Diagnostics", md)
        self.assertIn("/tmp/.wine-0/server-fe00-b8/socket", md)
        self.assertIn("### Code Cache Stats", md)
        self.assertIn('"hits": 95', md)

    def test_slow_sys_by_nr_and_top5_markdown(self) -> None:
        log = "\n".join(
            [
                "[+  1.00s] [fex-slow-sys] tid=10 ms=100 sys=202 mod=libc.so.6+0x1",
                "[+  2.00s] [fex-slow-sys] tid=10 ms=400 sys=202 mod=ntdll.so+0x2",
                "[+  3.00s] [fex-slow-sys] tid=11 ms=900 sys=0 mod=libc.so.6+0x3",
                "[+  4.00s] [fex-slow-sys] tid=12 ms=300 sys=232 mod=libX11.so+0x4",
                "[+  5.00s] [fex-slow-sys] tid=13 ms=50 sys=1 mod=libc.so.6+0x5",
                "[+  6.00s] [fex-slow-sys] tid=14 ms=20 sys=3 mod=libc.so.6+0x6",
                "[+  7.00s] [fex-slow-sys] tid=15 ms=10 sys=257 mod=libc.so.6+0x7",
            ]
        )
        report = mod.parse_boot_log_text(log)
        by_nr = report["slow_sys_by_nr"]
        self.assertEqual([r["sys"] for r in by_nr], ["0", "202", "232", "1", "3", "257"])
        self.assertEqual(by_nr[0], {"sys": "0", "ms": 900, "count": 1, "max_ms": 900})
        self.assertEqual(by_nr[1], {"sys": "202", "ms": 500, "count": 2, "max_ms": 400})
        self.assertEqual(report["slow_sys"]["by_nr"], by_nr)

        md = mod.format_markdown_report(report)
        self.assertIn("### `[fex-slow-sys]` Top-5 Syscalls", md)
        self.assertIn("| 0 | 900 | 1 | 900 |", md)
        self.assertIn("| 202 | 500 | 2 | 400 |", md)
        self.assertIn("| 232 | 300 | 1 | 300 |", md)
        self.assertNotIn("| 257 | 10 | 1 | 10 |", md)

    def test_sample_top5_and_code_cache_idb_metrics(self) -> None:
        log = "\n".join(
            [
                "[+  1.00s] [fex-sample] tid=1 dt_ms=500 mod=/usr/lib/libc.so.6+0x1",
                "[+  2.00s] [fex-sample] tid=1 dt_ms=1200 mod=/usr/lib/ntdll.so+0x2",
                "[+  3.00s] [fex-sample] tid=1 dt_ms=800 mod=/usr/lib/libX11.so+0x3",
                "[+  4.00s] [fex-sample] tid=1 dt_ms=300 mod=/usr/lib/libexpat.so.1+0x4",
                "[+  5.00s] [fex-sample] tid=1 dt_ms=200 mod=/usr/lib/libfontconfig.so.1+0x5",
                "[+  6.00s] [fex-sample] tid=1 dt_ms=50 mod=/usr/lib/libz.so.1+0x6",
                'CODE_CACHE_STATS: {"entries": 200, "hits": 150, "misses": 50, "stores": 50, "idbTransactions": 4, "idbCommittedTransactions": 3, "bytesSaved": 524288}',
            ]
        )
        report = mod.parse_boot_log_text(log)
        self.assertEqual(report["sample"]["total_hits"], 6)
        self.assertEqual(report["sample"]["total_dt_ms"], 3050)
        self.assertEqual(
            [r["module"] for r in report["sample"]["top5"]],
            ["ntdll.so", "libX11.so", "libc.so.6", "libexpat.so.1", "libfontconfig.so.1"],
        )
        self.assertEqual(
            report["code_cache_summary"],
            {
                "hits": 150,
                "misses": 50,
                "stores": 50,
                "entries": 200,
                "idbTransactions": 4,
                "idbCommittedTransactions": 3,
                "bytesSaved": 524288,
            },
        )
        md = mod.format_markdown_report(report)
        self.assertIn("### `[fex-sample]` Top-5 Modules (by dt_ms)", md)
        self.assertIn("| `ntdll.so` | 1200 | 1 |", md)
        self.assertIn("idbTransactions=`4`, idbCommittedTransactions=`3`, bytesSaved=`524288`", md)

    def test_mmap_eexist_by_module_and_gpu_wgsl_diagnostics(self) -> None:
        log = "\n".join(
            [
                "[+  1.00s] [fex-mmap] tid=76 seq=1 sys=9 ret=0xffffffffffffffef err=-17 mod=/usr/lib/wine/x86_64-unix/ntdll.so+0x10",
                "[+  2.00s] [fex-mmap] tid=76 seq=2 sys=9 ret=0xffffffffffffffef err=-17 mod=/usr/lib/wine/x86_64-unix/ntdll.so+0x20",
                "[+  3.00s] [fex-mmap] tid=80 seq=3 sys=9 ret=0xffffffffffffffef err=-17 mod=/usr/lib/libc.so.6+0x30",
                "[+  4.00s] [vulkan-webgpu] uncapturederror: WebGPU validation error in shader",
                "[+  5.00s] [fex-gpu-worker] WGSL warning: truncated bitcast",
                "[+  6.00s] GPU_STATUS: ready=1 presents=14 backend=webgpu",
            ]
        )
        report = mod.parse_boot_log_text(log)
        self.assertEqual(report["mmap"]["total_eexist_retries"], 3)
        self.assertEqual(
            report["mmap"]["eexist_by_module"],
            [
                {"module": "ntdll.so", "eexist_retries": 2},
                {"module": "libc.so.6", "eexist_retries": 1},
            ],
        )
        self.assertEqual(
            report["gpu"],
            {"gpu_presents": 14, "uncapturederror_count": 1, "wgsl_gpu_warning_count": 2},
        )
        md = mod.format_markdown_report(report)
        self.assertIn("| `ntdll.so` | 2 |", md)
        self.assertIn("### GPU / WGSL Diagnostics", md)
        self.assertIn("gpu_presents=`14`, uncapturederror=`1`, wgsl_gpu_warnings=`2`", md)

    def test_compare_gpu_presents_and_uncapturederror_count(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=40.0 app_s=100.0",
                "[vulkan-webgpu] uncapturederror: bad bitcast",
                "[vulkan-webgpu] uncapturederror: bad shader",
                "GPU_STATUS: ready=1 presents=5",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=20.0 app_s=50.0",
                "GPU_STATUS: ready=1 presents=10",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")

            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["uncapturederror_count"]["baseline"], 2)
            self.assertEqual(rows["uncapturederror_count"]["optimized"], 0)
            self.assertEqual(rows["uncapturederror_count"]["delta"], -2)
            self.assertEqual(rows["gpu_presents"]["baseline"], 5)
            self.assertEqual(rows["gpu_presents"]["optimized"], 10)
            self.assertEqual(rows["gpu_presents"]["delta"], 5)

    def test_compare_code_cache_summary_and_wineserver_elapsed(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=40.0 app_s=100.0",
                "DXVK_WINESERVER_READY=1 elapsed=12.50s reason=wasm64",
                'CODE_CACHE_STATS: {"hits": 10, "misses": 90, "hitRate": 0.1, "bytesSaved": 1024, "idbCommittedTransactions": 1}',
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=20.0 app_s=50.0",
                "DXVK_WINESERVER_READY=1 elapsed=0.25s reason=wasm64",
                'CODE_CACHE_SUMMARY: {"hits": 90, "misses": 10, "hitRate": 0.9, "bytesSaved": 65536, "idbCommittedTransactions": 3}',
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")

            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertAlmostEqual(rows["wineserver_s"]["baseline"], 12.5)
            self.assertAlmostEqual(rows["wineserver_s"]["optimized"], 0.25)
            self.assertAlmostEqual(rows["wineserver_s"]["delta"], -12.25)
            self.assertAlmostEqual(rows["code_cache_hit_rate"]["baseline"], 0.1)
            self.assertAlmostEqual(rows["code_cache_hit_rate"]["optimized"], 0.9)
            self.assertAlmostEqual(rows["code_cache_hit_rate"]["delta"], 0.8)
            self.assertEqual(rows["code_cache_bytes_saved"]["baseline"], 1024)
            self.assertEqual(rows["code_cache_bytes_saved"]["optimized"], 65536)
            self.assertEqual(rows["code_cache_bytes_saved"]["delta"], 64512)
            self.assertEqual(rows["code_cache_idb_committed"]["baseline"], 1)
            self.assertEqual(rows["code_cache_idb_committed"]["optimized"], 3)
            self.assertEqual(rows["code_cache_idb_committed"]["delta"], 2)

    def test_host_mem_parsing_and_compare(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=40.0 app_s=100.0",
                "HOST_MEM: round=1 mem_available_mib=8000.0 swap_free_mib=4000.0 swap_used_mib=4000.0 chrome_rss_mib=1800.0 chrome_procs=8",
                "HOST_MEM: round=2 mem_available_mib=6500.0 swap_free_mib=3000.0 swap_used_mib=5000.0 chrome_rss_mib=2200.0 chrome_procs=9",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=20.0 app_s=50.0",
                "HOST_MEM: round=1 mem_available_mib=12000.0 swap_free_mib=7500.0 swap_used_mib=500.0 chrome_rss_mib=900.0 chrome_procs=6",
                "HOST_MEM: round=2 mem_available_mib=11500.0 swap_free_mib=7400.0 swap_used_mib=600.0 chrome_rss_mib=950.0 chrome_procs=6",
            ]
        )
        report = mod.parse_boot_log_text(base_log)
        self.assertEqual(len(report["host_mem"]["samples"]), 2)
        self.assertAlmostEqual(report["host_mem"]["min_mem_available_mib"], 6500.0)
        self.assertAlmostEqual(report["host_mem"]["peak_swap_used_mib"], 5000.0)
        self.assertAlmostEqual(report["host_mem"]["peak_chrome_rss_mib"], 2200.0)
        md = mod.format_markdown_report(report)
        self.assertIn("### Host Memory / Swap", md)
        self.assertIn("min_mem_available_mib=`6500.0`", md)

        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertAlmostEqual(rows["mem_available_min_mib"]["baseline"], 6500.0)
            self.assertAlmostEqual(rows["mem_available_min_mib"]["optimized"], 11500.0)
            self.assertAlmostEqual(rows["mem_available_min_mib"]["delta"], 5000.0)
            self.assertAlmostEqual(rows["swap_used_peak_mib"]["baseline"], 5000.0)
            self.assertAlmostEqual(rows["swap_used_peak_mib"]["optimized"], 600.0)
            self.assertAlmostEqual(rows["swap_used_peak_mib"]["delta"], -4400.0)
            self.assertAlmostEqual(rows["chrome_rss_peak_mib"]["baseline"], 2200.0)
            self.assertAlmostEqual(rows["chrome_rss_peak_mib"]["optimized"], 950.0)
            self.assertAlmostEqual(rows["chrome_rss_peak_mib"]["delta"], -1250.0)

    def test_idb_dropped_pending_ops_and_wineserver_mode(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=40.0 app_s=100.0",
                'CODE_CACHE_STATS: {"hits": 0, "misses": 9938, "idbTransactions": 0, "idbCommittedTransactions": 0, "idbDroppedPendingOps": 6078, "bytesSaved": 0}',
                "ACCEPTANCE_TABLE:",
                "ok=True mode=accept profile=d3d11-cube wineserver_mode=x86_64",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=20.0 app_s=50.0",
                'CODE_CACHE_STATS: {"hits": 9500, "misses": 438, "idbTransactions": 4, "idbCommittedTransactions": 4, "idbDroppedPendingOps": 0, "bytesSaved": 4194304}',
                'CODE_CACHE_SUMMARY: {"hitRate": 0.9559, "wineserver_mode": "wasm64"}',
            ]
        )
        b_rep = mod.parse_boot_log_text(base_log)
        o_rep = mod.parse_boot_log_text(opt_log)
        self.assertEqual(b_rep["wineserver_mode"], "x86_64")
        self.assertEqual(b_rep["code_cache_summary"]["idbDroppedPendingOps"], 6078)
        self.assertEqual(o_rep["wineserver_mode"], "wasm64")
        self.assertEqual(o_rep["code_cache_summary"]["idbDroppedPendingOps"], 0)
        self.assertIn("idbDroppedPendingOps=`6078`", mod.format_markdown_report(b_rep))

        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["idb_dropped_pending_ops"]["baseline"], 6078)
            self.assertEqual(rows["idb_dropped_pending_ops"]["optimized"], 0)
            self.assertEqual(rows["idb_dropped_pending_ops"]["delta"], -6078)
            self.assertEqual(comp["wineserver_mode"], {"baseline": "x86_64", "optimized": "wasm64"})
            self.assertIn("wineserver_mode: `x86_64` -> `wasm64`", mod.format_compare_markdown(comp))

    def test_round1_idb_round2_hydrated_and_chrome_low_mem(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=40.0 app_s=100.0",
                'CODE_CACHE_SUMMARY: {"hitRate": 0.1, "round1_idb_committed": 0, "round2_hydrated": 0}',
                "ACCEPTANCE_TABLE:",
                "ok=True mode=accept profile=d3d11-cube chrome_low_mem=false",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=20.0 app_s=50.0",
                'CODE_CACHE_SUMMARY: {"hitRate": 0.9, "round1_idb_committed": 166, "round2_hydrated": 2048, "chrome_low_mem": true}',
            ]
        )
        b_rep = mod.parse_boot_log_text(base_log)
        o_rep = mod.parse_boot_log_text(opt_log)
        self.assertEqual(b_rep["chrome_low_mem"], False)
        self.assertEqual(b_rep["code_cache_summary"]["round1_idb_committed"], 0)
        self.assertEqual(b_rep["code_cache_summary"]["round2_hydrated"], 0)
        self.assertEqual(o_rep["chrome_low_mem"], True)
        self.assertEqual(o_rep["code_cache_summary"]["round1_idb_committed"], 166)
        self.assertEqual(o_rep["code_cache_summary"]["round2_hydrated"], 2048)

        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["round1_idb_committed"]["baseline"], 0)
            self.assertEqual(rows["round1_idb_committed"]["optimized"], 166)
            self.assertEqual(rows["round1_idb_committed"]["delta"], 166)
            self.assertEqual(rows["round2_hydrated"]["baseline"], 0)
            self.assertEqual(rows["round2_hydrated"]["optimized"], 2048)
            self.assertEqual(rows["round2_hydrated"]["delta"], 2048)
            self.assertEqual(comp["chrome_low_mem"], {"baseline": False, "optimized": True})
            self.assertIn("chrome_low_mem: `False` -> `True`", mod.format_compare_markdown(comp))

    def test_lazy_materializations_parsing_and_compare(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=40.0 app_s=100.0",
                'CODE_CACHE_STATS: {"hits": 500, "misses": 1500, "lazyMaterializations": 0, "lazyMaterializeMs": 0.0, "bytesSaved": 1024}',
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=20.0 app_s=50.0",
                'CODE_CACHE_STATS: {"hits": 1950, "misses": 50, "lazyMaterializations": 1800, "lazyMaterializeMs": 420.5, "bytesSaved": 4194304}',
            ]
        )
        o_rep = mod.parse_boot_log_text(opt_log)
        self.assertEqual(o_rep["code_cache_summary"]["lazyMaterializations"], 1800)
        self.assertAlmostEqual(o_rep["code_cache_summary"]["lazyMaterializeMs"], 420.5)
        md = mod.format_markdown_report(o_rep)
        self.assertIn("lazyMaterializations=`1800`", md)
        self.assertIn("lazyMaterializeMs=`420.5`", md)

        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["lazy_materializations"]["baseline"], 0)
            self.assertEqual(rows["lazy_materializations"]["optimized"], 1800)
            self.assertEqual(rows["lazy_materializations"]["delta"], 1800)
            self.assertAlmostEqual(rows["lazy_materialize_ms"]["baseline"], 0.0)
            self.assertAlmostEqual(rows["lazy_materialize_ms"]["optimized"], 420.5)
            self.assertAlmostEqual(rows["lazy_materialize_ms"]["delta"], 420.5)

    def test_compare_rounds1_vs_rounds2_with_slow_sys_and_sample(self) -> None:
        r1_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=6.0 explorer_s=30.0 app_s=80.0",
                "[+  1.00s] [fex-slow-sys] tid=1 ms=200 sys=202 mod=libc.so.6+0x1",
                "[+  2.00s] [fex-sample] tid=1 dt_ms=400 mod=ntdll.so+0x2",
                'CODE_CACHE_SUMMARY: {"hitRate": 0.1, "round1_idb_committed": 10}',
            ]
        )
        r2_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=6.0 explorer_s=30.0 app_s=80.0",
                "[+  1.00s] [fex-slow-sys] tid=1 ms=50 sys=202 mod=libc.so.6+0x1",
                "[+  2.00s] [fex-sample] tid=1 dt_ms=100 mod=ntdll.so+0x2",
                "[+  3.00s] [fex-sample] tid=1 dt_ms=100 mod=libc.so.6+0x3",
                "DXVK_TIMING xwayland_s=3.0 explorer_s=12.0 app_s=25.0",
                'CODE_CACHE_SUMMARY: {"hitRate": 0.9, "round1_idb_committed": 16, "round2_hydrated": 2048}',
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "r1.log"
            op = Path(tmp) / "r2.log"
            bp.write_text(r1_log, encoding="utf-8")
            op.write_text(r2_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertAlmostEqual(rows["app_s"]["baseline"], 80.0)
            self.assertAlmostEqual(rows["app_s"]["optimized"], 25.0)
            self.assertAlmostEqual(rows["app_s"]["delta"], -55.0)
            self.assertEqual(rows["slow_sys_ms"]["baseline"], 200)
            self.assertEqual(rows["slow_sys_ms"]["optimized"], 50)
            self.assertEqual(rows["slow_sys_ms"]["delta"], -150)
            self.assertEqual(rows["sample_hits"]["baseline"], 1)
            self.assertEqual(rows["sample_hits"]["optimized"], 2)
            self.assertEqual(rows["sample_hits"]["delta"], 1)
            self.assertEqual(rows["round2_hydrated"]["baseline"], None)
            self.assertEqual(rows["round2_hydrated"]["optimized"], 2048)
            self.assertEqual(rows["round2_hydrated"]["delta"], None)
            md = mod.format_compare_markdown(comp)
            self.assertIn("| `round2_hydrated` | - | 2048entries | - | - |", md)

    def test_compare_top3_slow_sys_and_mmap_eexist_retries(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=5.0 explorer_s=200.0 app_s=600.0",
                "[+  1.00s] [fex-slow-sys] tid=1 ms=5000 sys=0 mod=libc.so.6+0x1",
                "[+  2.00s] [fex-slow-sys] tid=1 ms=3000 sys=0 mod=ntdll.so+0x2",
                "[+  3.00s] [fex-slow-sys] tid=2 ms=4000 sys=202 mod=ntdll.so+0x3",
                "[+  4.00s] [fex-slow-sys] tid=3 ms=500 sys=435 mod=libc.so.6+0x4",
                "[+  5.00s] [fex-slow-sys] tid=4 ms=100 sys=3 mod=libc.so.6+0x5",
                "[+  6.00s] [fex-mmap] tid=75 seq=1 sys=9 ret=0xffffffffffffffef err=-17 mod=libc.so.6+0x6",
                "[+  7.00s] [fex-mmap] tid=75 seq=2 sys=9 ret=0xffffffffffffffef err=-17 mod=ntdll.so+0x7",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=3.0 explorer_s=80.0 app_s=200.0",
                "[+  1.00s] [fex-slow-sys] tid=1 ms=2000 sys=0 mod=libc.so.6+0x1",
                "[+  2.00s] [fex-slow-sys] tid=2 ms=1000 sys=202 mod=ntdll.so+0x3",
                "[+  3.00s] [fex-mmap] tid=75 seq=1 sys=9 ret=0xffffffffffffffef err=-17 mod=libc.so.6+0x6",
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["slow_sys_0_ms"]["baseline"], 8000)
            self.assertEqual(rows["slow_sys_0_ms"]["optimized"], 2000)
            self.assertEqual(rows["slow_sys_0_ms"]["delta"], -6000)
            self.assertEqual(rows["slow_sys_202_ms"]["baseline"], 4000)
            self.assertEqual(rows["slow_sys_202_ms"]["optimized"], 1000)
            self.assertEqual(rows["slow_sys_435_ms"]["baseline"], 500)
            self.assertEqual(rows["slow_sys_435_ms"]["optimized"], 0)
            self.assertNotIn("slow_sys_3_ms", rows)
            self.assertEqual(rows["mmap_eexist_retries"]["baseline"], 2)
            self.assertEqual(rows["mmap_eexist_retries"]["optimized"], 1)
            self.assertEqual(rows["mmap_eexist_retries"]["delta"], -1)
            self.assertEqual(comp["mmap_eexist_retries"], {"baseline": 2, "optimized": 1, "delta": -1})
            self.assertEqual([e["sys"] for e in comp["slow_sys_top3"]], ["0", "202", "435"])
            md = mod.format_compare_markdown(comp)
            self.assertIn("### Top-3 `[fex-slow-sys]` Syscalls", md)
            self.assertIn("| `0` | 8000ms (2x) | 2000ms (1x) | -6000ms |", md)

    def test_audio_probe_and_wineserver_wasm64_telemetry(self) -> None:
        log = "\n".join(
            [
                "[+  0.05s] [DXVK] wineserver=/usr/local/bin/wineserver-wasm64 wineserver_mode=wasm64",
                "[+  0.06s] [DXVK] DXVK_WINESERVER_PID=42",
                "[+  0.08s] [DXVK] DXVK_WINESERVER_READY=1 elapsed=0.02s",
                "[+  0.09s] [DXVK] DXVK_WINESERVER_SOCK=/tmp/wine-1000/server-1-2/socket",
                "[+  1.10s] [APP] AUDIO_PROBE_OPEN_OK",
                "[+  1.20s] [APP] AUDIO_PROBE_WRITE_OK",
                "[+  1.30s] [APP] AUDIO_PROBE_WHDR_DONE=1",
                "[+  1.40s] [APP] AUDIO_PROBE_OK",
                "[+  1.45s] AUDIO_STATUS: state=running frames=256 rate=48000",
                "[+  1.50s] [DXVK] DXVK_WINESERVER_EXITED status=0 phase=app",
                "DXVK_APP_EXIT=0 elapsed=1.50s",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        ws = rep["wineserver"]
        self.assertTrue(ws["ready"])
        self.assertAlmostEqual(ws["elapsed_s"], 0.02)
        self.assertEqual(ws["mode"], "wasm64")
        self.assertTrue(ws["wasm64"])
        self.assertEqual(ws["pid"], 42)
        self.assertEqual(ws["exited"], {"status": 0, "phase": "app"})

        ap = rep["audio_probe"]
        self.assertIsNotNone(ap)
        self.assertTrue(ap["open_ok"])
        self.assertTrue(ap["write_ok"])
        self.assertTrue(ap["whdr_done"])
        self.assertTrue(ap["probe_ok"])
        self.assertEqual(ap["audio_status"], "state=running frames=256 rate=48000")
        self.assertEqual(ap["audio_status_kv"]["frames"], "256")
        self.assertEqual(ap["fail_markers"], [])
        self.assertEqual(
            [m["name"] for m in rep["milestones"]],
            ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
        )

        md = mod.format_markdown_report(rep)
        self.assertIn("### Wineserver Diagnostics", md)
        self.assertIn("pid: `42`, wasm64: `True`", md)
        self.assertIn("### Audio Probe Telemetry", md)
        self.assertIn("- open_ok: `True`, write_ok: `True`, whdr_done: `True`, probe_ok: `True`", md)
        self.assertIn("- audio_status: `state=running frames=256 rate=48000`", md)

    def test_input_probe_external_telemetry_and_compare(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=120.0 app_s=300.0",
                "[+  1.00s] [fex-slow-sys] tid=1 ms=8000 sys=0 mod=libc.so.6+0x1",
                'CODE_CACHE_STATS: {"hits": 100, "misses": 900, "lazyMaterializations": 0}',
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=4.0 explorer_s=40.0 app_s=100.0",
                "[+  1.00s] [fex-slow-sys] tid=1 ms=2000 sys=0 mod=libc.so.6+0x1",
                'CODE_CACHE_STATS: {"hits": 950, "misses": 50, "lazyMaterializations": 900}',
                "[+  2.00s] [APP] INPUT_PROBE_CREATEWIN_OK",
                "[+  2.50s] INPUT_PROBE_CDP_DISPATCHED round=1 pushCount=4 hasWayland=True",
                "[+  2.60s] [APP] INPUT_KEY_OK",
                "[+  2.70s] [APP] INPUT_MOUSE_MOVE_OK",
                "[+  2.80s] [APP] INPUT_MOUSE_CLICK_OK",
                "[+  2.90s] [APP] INPUT_PROBE_OK",
                "[+  2.95s] INPUT_STATUS: events=4 state=ok",
            ]
        )
        rep = mod.parse_boot_log_text(opt_log)
        ip = rep["input_probe"]
        self.assertIsNotNone(ip)
        self.assertTrue(ip["createwin_ok"])
        self.assertTrue(ip["cdp_dispatched"])
        self.assertEqual(ip["cdp_kv"], {"round": "1", "pushCount": "4", "hasWayland": "True"})
        self.assertTrue(ip["key_ok"])
        self.assertTrue(ip["mouse_move_ok"])
        self.assertTrue(ip["mouse_click_ok"])
        self.assertTrue(ip["probe_ok"])
        self.assertEqual(ip["input_status"], "events=4 state=ok")
        self.assertEqual(ip["input_status_kv"], {"events": "4", "state": "ok"})
        md = mod.format_markdown_report(rep)
        self.assertIn("### Input Probe Telemetry", md)
        self.assertIn("createwin_ok: `True`, cdp_dispatched: `True`, key_ok: `True`, mouse_move_ok: `True`, mouse_click_ok: `True`, probe_ok: `True`", md)
        self.assertIn("- input_status: `events=4 state=ok`", md)

        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertAlmostEqual(rows["explorer_s"]["delta"], -80.0)
            self.assertAlmostEqual(rows["app_s"]["delta"], -200.0)
            self.assertEqual(rows["lazy_materializations"]["delta"], 900)
            self.assertEqual(rows["slow_sys_ms"]["delta"], -6000)
            self.assertEqual(rows["slow_sys_0_ms"]["delta"], -6000)

    def test_compare_wineserver_gpu_presents_audio_and_input_probe_deltas(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_WINESERVER_READY=1 elapsed=0.40s",
                "wineserver_mode=x86_64",
                "GPU_STATUS: presents=4",
                "AUDIO_PROBE_OPEN_OK",
                "AUDIO_PROBE_WHDR_DONE=0",
                "INPUT_PROBE_CREATEWIN_OK",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_WINESERVER_READY=1 elapsed=0.04s",
                "wineserver_mode=wasm64",
                "GPU_STATUS: presents=12",
                "AUDIO_PROBE_OPEN_OK",
                "AUDIO_PROBE_WRITE_OK",
                "AUDIO_PROBE_WHDR_DONE=1",
                "AUDIO_PROBE_OK",
                "INPUT_PROBE_CREATEWIN_OK",
                "INPUT_PROBE_CDP_DISPATCHED round=1",
                "INPUT_PROBE_OK",
            ]
        )
        comp = mod.compare_reports(mod.parse_boot_log_text(base_log), mod.parse_boot_log_text(opt_log))
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertAlmostEqual(rows["wineserver_s"]["delta"], -0.36)
        self.assertEqual(rows["gpu_presents"]["delta"], 8)
        self.assertEqual(comp["wineserver_mode"], {"baseline": "x86_64", "optimized": "wasm64"})
        md = mod.format_compare_markdown(comp)
        self.assertIn("| `wineserver_s` | 0.4s | 0.04s | -0.36 | 10.00x |", md)
        self.assertIn("| `gpu_presents` | 4presents | 12presents | +8 | 0.33x |", md)
        self.assertIn("- audio_probe: `probe_ok=False, whdr_done=False` -> `probe_ok=True, whdr_done=True`", md)
        self.assertIn("- input_probe: `probe_ok=False, cdp_dispatched=False` -> `probe_ok=True, cdp_dispatched=True`", md)

    def test_empty_and_partial_truncated_logs_handled_gracefully(self) -> None:
        empty_rep = mod.parse_boot_log_text("")
        self.assertIsNone(empty_rep["stages"]["xwayland_s"])
        self.assertEqual(empty_rep["slow_sys"]["total_ms"], 0)
        self.assertIn("### Stage Timings", mod.format_markdown_report(empty_rep))

        partial_log = "\n".join(
            [
                "[+  7.50s] DXVK_XWAYLAND_READY=1 elapsed=7.50s",
                "[+ 12.00s] [fex-slow-sys] tid=1 ms=truncated sys=0 mod=libc.so.6",
                "[+ 13.00s] [fex-spin-sys] tid=2 syscalls=bad mod=ntdll.so",
                "[+ 14.00s] [fex-sample] tid=3 dt_ms=NaN mod=win32u.so",
            ]
        )
        partial_rep = mod.parse_boot_log_text(partial_log)
        self.assertAlmostEqual(partial_rep["stages"]["xwayland_s"], 7.5)
        self.assertEqual(partial_rep["slow_sys"]["total_ms"], 0)
        self.assertEqual(partial_rep["spin_sys"]["total_hits"], 1)
        self.assertEqual(partial_rep["sample"]["total_hits"], 1)
        comp = mod.compare_reports(empty_rep, partial_rep)
        self.assertIn("## Boot Profile Comparison:", mod.format_compare_markdown(comp))

    def test_wasm_trap_stack_extraction_and_markdown(self) -> None:
        log = "\n".join(
            [
                "[+ 50.00s] RuntimeError: memory access out of bounds",
                "    at libasound-host.so.snd_pcm_info_set_subdevice (wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3)",
                "    at libasound-host.so.fexfn_unpack_libasound_snd_pcm_info_set_subdevice(fexfn_packed_args_libasound_snd_pcm_info_set_subdevice*) (wasm://wasm/libasound-host.so-00031e2a:wasm-function[88]:0x65c9)",
                "    at wasm://wasm/daaefef6:wasm-function[1]:0x4f",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        traps = rep["wasm_traps"]
        self.assertEqual(rep["wasm_trap_count"], 1)
        self.assertEqual(len(traps), 3)
        self.assertEqual(traps[0]["func"], "libasound-host.so.snd_pcm_info_set_subdevice")
        self.assertEqual(traps[0]["location"], "wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3")
        self.assertIsNone(traps[2]["func"])
        self.assertEqual(traps[2]["location"], "wasm://wasm/daaefef6:wasm-function[1]:0x4f")
        md = mod.format_markdown_report(rep)
        self.assertIn("### WASM Trap Stack (3)", md)
        self.assertIn("- `at libasound-host.so.snd_pcm_info_set_subdevice (wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3)`", md)
        self.assertIn("- `at wasm://wasm/daaefef6:wasm-function[1]:0x4f`", md)

    def test_multi_round_dxvk_timing_round1_vs_round2_summary(self) -> None:
        log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=7.0 explorer_s=240.0 app_s=600.0",
                "DXVK_TIMING xwayland_s=5.0 explorer_s=60.0 app_s=150.0",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        r1_r2 = rep["stages"]["round1_vs_round2"]
        self.assertAlmostEqual(r1_r2["explorer_s_speedup"], 4.0)
        self.assertAlmostEqual(r1_r2["app_s_speedup"], 4.0)
        md = mod.format_markdown_report(rep)
        self.assertIn("- Round 1 -> Round 2: explorer `240.0s -> 60.0s` (4.0x), app `600.0s -> 150.0s` (4.0x)", md)

    def test_ab_compare_wasm64_wineserver_and_trap_resolution(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=280.0 app_s=620.0",
                "DXVK_WINESERVER_READY=1 elapsed=0.30s",
                "wineserver_mode=x86_64",
                "    at libasound-host.so.snd_pcm_info_set_subdevice (wasm://wasm/libasound-host.so-00031e2a:wasm-function[160]:0x7ba3)",
                "AUDIO_PROBE_OPEN_OK",
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=6.0 explorer_s=90.0 app_s=210.0",
                "DXVK_WINESERVER_READY=1 elapsed=0.03s",
                "wineserver_mode=wasm64",
                "AUDIO_PROBE_OPEN_OK",
                "AUDIO_PROBE_WRITE_OK",
                "AUDIO_PROBE_WHDR_DONE=1",
                "AUDIO_PROBE_OK",
            ]
        )
        comp = mod.compare_reports(mod.parse_boot_log_text(base_log), mod.parse_boot_log_text(opt_log))
        self.assertEqual(comp["wasm_traps"], {"baseline": 1, "optimized": 0, "delta": -1})
        md = mod.format_compare_markdown(comp)
        self.assertIn("- wineserver_mode: `x86_64` -> `wasm64`", md)
        self.assertIn("- wasm_traps: `1` -> `0` (delta `-1`)", md)

    def test_wasm_trap_count_counts_events_not_stack_frames(self) -> None:
        base_log = "DXVK_TIMING xwayland_s=7.0 explorer_s=240.0 app_s=450.0\n"
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=235.0 app_s=406.0",
                "error running user module: RuntimeError: unreachable",
                "    at wasm://wasm/0257afae:wasm-function[14434]:0x712c05",
                "    at wasm://wasm/0257afae:wasm-function[7236]:0x490f62",
                "    at wasm://wasm/0257afae:wasm-function[4851]:0x37ca71",
                "    at wasm://wasm/0257afae:wasm-function[4490]:0x354016",
                "    at wasm://wasm/0257afae:wasm-function[4437]:0x34d1a6",
                "    at wasm://wasm/0257afae:wasm-function[4438]:0x34d1c9",
                "    at wasm://wasm/0257afae:wasm-function[36]:0x231b39",
                "    at call_start (http://127.0.0.1:39791/kernel/dist/worker.js:361:9)",
                "[APP] ShellExecuteEx failed: Internal error.",
            ]
        )
        opt_rep = mod.parse_boot_log_text(opt_log)
        self.assertEqual(opt_rep["wasm_trap_count"], 1)
        self.assertEqual(len(opt_rep["wasm_traps"]), 7)
        comp = mod.compare_reports(mod.parse_boot_log_text(base_log), opt_rep)
        self.assertEqual(comp["wasm_traps"], {"baseline": 0, "optimized": 1, "delta": 1})
        self.assertIn("- wasm_traps: `0` -> `1` (delta `+1`)", mod.format_compare_markdown(comp))

    def test_host_mem_chrome_rss_trend_calculation(self) -> None:
        log = "\n".join(
            [
                "HOST_MEM: round=1 mem_available_mib=22000.0 swap_used_mib=0.0 chrome_rss_mib=4200.0",
                "HOST_MEM: round=2 mem_available_mib=18000.0 swap_used_mib=128.0 chrome_rss_mib=8809.0",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        hm = rep["host_mem"]
        self.assertAlmostEqual(hm["first_chrome_rss_mib"], 4200.0)
        self.assertAlmostEqual(hm["last_chrome_rss_mib"], 8809.0)
        self.assertAlmostEqual(hm["chrome_rss_delta_mib"], 4609.0)
        md = mod.format_markdown_report(rep)
        self.assertIn("- chrome_rss_trend: `4200.0 -> 8809.0 MiB (+4609.0 MiB)`", md)

    def test_warm_cache_hydration_timeout_detection(self) -> None:
        stats_list = [
            {"round": 1, "phase": "prewarm", "hydratedEntries": 0, "hydratedMs": 10.0},
            {"round": 1, "phase": "live", "hydratedEntries": 0, "misses": 5000},
            {"round": 1, "phase": "post-round", "hydratedEntries": 0, "hydratedMs": 0.0},
            {"round": 2, "phase": "prewarm", "hydratedEntries": 0, "hydratedMs": 25.0},
            {"round": 2, "phase": "live", "hydratedEntries": 0, "hits": 0, "misses": 6144},
            {"round": 2, "phase": "live", "hydratedEntries": 0, "hits": 0, "misses": 9935},
            {"round": 2, "phase": "post-round", "hydratedEntries": 24576, "hydratedMs": 15971.4},
        ]
        log = "CODE_CACHE_STATS: " + json.dumps(stats_list) + "\n"
        rep = mod.parse_boot_log_text(log)
        diag = rep["code_cache_diagnostics"]
        self.assertIsNotNone(diag)
        self.assertTrue(diag["hydration_timeout"])
        self.assertEqual(diag["live_workers_zero_hydrated"], 2)
        self.assertEqual(diag["post_round_hydrated_entries"], 24576)
        self.assertAlmostEqual(diag["post_round_hydrated_ms"], 15971.4)
        md = mod.format_markdown_report(rep)
        self.assertIn("- WARNING: `warm-cache hydration timeout: 2 live worker(s) had hydratedEntries=0 while post-round hydrated 24576 entries in 15971.4ms`", md)

        # Healthy Round 2 hydration should not flag timeout
        healthy_list = [
            {"round": 2, "phase": "prewarm", "hydratedEntries": 24576, "hydratedMs": 450.0},
            {"round": 2, "phase": "live", "hydratedEntries": 24576, "hits": 6000, "misses": 144},
            {"round": 2, "phase": "post-round", "hydratedEntries": 24576, "hydratedMs": 450.0},
        ]
        healthy_rep = mod.parse_boot_log_text("CODE_CACHE_STATS: " + json.dumps(healthy_list) + "\n")
        self.assertIsNone(healthy_rep["code_cache_diagnostics"])

    def test_dxvk_runner_start_marker_does_not_false_positive_probe_ok(self) -> None:
        log = "\n".join(
            [
                r"Round 1: DXVK_RUNNER_START mode=dxvk profile=audio-probe pe=C:\windows\system32\audio_probe.exe marker=AUDIO_PROBE_OK",
                "Round 1: [APP] AUDIO_PROBE_OPEN_OK",
                "RuntimeError: unreachable",
                "    at wasm://wasm/0257b66a:wasm-function[1196]:0x276ef1",
                "AUDIO_STATUS: streams=0 frames=0",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        ap = rep["audio_probe"]
        self.assertTrue(ap["open_ok"])
        self.assertFalse(ap["write_ok"])
        self.assertFalse(ap["probe_ok"])
        self.assertEqual(ap["audio_status"], "streams=0 frames=0")
        self.assertEqual([m["name"] for m in rep["milestones"]], ["AUDIO_PROBE_OPEN_OK"])

    def test_compare_wineserver_wasm64_host_mem_hydration_timeout_and_audio_gating(self) -> None:
        base_stats = [
            {"round": 2, "phase": "prewarm", "hydratedEntries": 0, "hydratedMs": 20.0},
            {"round": 2, "phase": "live", "hydratedEntries": 0, "misses": 6000},
            {"round": 2, "phase": "post-round", "hydratedEntries": 24576, "hydratedMs": 15900.0},
        ]
        opt_stats = [
            {"round": 2, "phase": "prewarm", "hydratedEntries": 24576, "hydratedMs": 420.0},
            {"round": 2, "phase": "live", "hydratedEntries": 24576, "hits": 5900, "misses": 100},
            {"round": 2, "phase": "post-round", "hydratedEntries": 24576, "hydratedMs": 420.0},
        ]
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=280.0 app_s=620.0",
                "DXVK_WINESERVER_READY=1 elapsed=0.35s",
                "wineserver_mode=x86_64",
                "HOST_MEM: round=1 mem_available_mib=18000.0 swap_used_mib=512.0 chrome_rss_mib=10200.0",
                "Round 1: DXVK_RUNNER_START mode=dxvk profile=audio-probe marker=AUDIO_PROBE_OK",
                "[APP] AUDIO_PROBE_OPEN_OK",
                "CODE_CACHE_STATS: " + json.dumps(base_stats),
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=5.0 explorer_s=90.0 app_s=200.0",
                "DXVK_WINESERVER_READY=1 elapsed=0.03s",
                "wineserver_mode=wasm64",
                "HOST_MEM: round=1 mem_available_mib=23000.0 swap_used_mib=64.0 chrome_rss_mib=6100.0",
                "Round 1: DXVK_RUNNER_START mode=dxvk profile=audio-probe marker=AUDIO_PROBE_OK",
                "[APP] AUDIO_PROBE_OPEN_OK",
                "[APP] AUDIO_PROBE_WRITE_OK",
                "[APP] AUDIO_PROBE_WHDR_DONE=1",
                "[APP] AUDIO_PROBE_OK",
                "CODE_CACHE_STATS: " + json.dumps(opt_stats),
            ]
        )
        with tempfile.TemporaryDirectory() as tmp:
            bp = Path(tmp) / "base.log"
            op = Path(tmp) / "opt.log"
            bp.write_text(base_log, encoding="utf-8")
            op.write_text(opt_log, encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(bp), str(op), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(comp["wineserver_mode"], {"baseline": "x86_64", "optimized": "wasm64"})
            self.assertAlmostEqual(rows["chrome_rss_peak_mib"]["delta"], -4100.0)
            self.assertAlmostEqual(rows["swap_used_peak_mib"]["delta"], -448.0)
            self.assertAlmostEqual(rows["mem_available_min_mib"]["delta"], 5000.0)
            self.assertFalse(comp["audio_probe"]["baseline"]["probe_ok"])
            self.assertTrue(comp["audio_probe"]["baseline"]["open_ok"])
            self.assertTrue(comp["audio_probe"]["optimized"]["probe_ok"])
            md = mod.format_compare_markdown(comp)
            self.assertIn("- wineserver_mode: `x86_64` -> `wasm64`", md)
            self.assertIn("- audio_probe: `probe_ok=False, whdr_done=None` -> `probe_ok=True, whdr_done=True`", md)

    def test_hydrated_entries_and_bytes_saved_summary_and_compare(self) -> None:
        base_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=8.0 explorer_s=200.0 app_s=500.0",
                'CODE_CACHE_STATS: {"hits": 0, "misses": 5000, "hydratedEntries": 0, "bytesSaved": 0}',
            ]
        )
        opt_log = "\n".join(
            [
                "DXVK_TIMING xwayland_s=5.0 explorer_s=70.0 app_s=150.0",
                'CODE_CACHE_STATS: {"hits": 4900, "misses": 100, "hydratedEntries": 24576, "hydratedMs": 420.5, "lazyMaterializations": 4900, "bytesSaved": 134217728}',
            ]
        )
        rep = mod.parse_boot_log_text(opt_log)
        self.assertEqual(rep["code_cache_summary"]["hydratedEntries"], 24576)
        self.assertAlmostEqual(rep["code_cache_summary"]["hydratedMs"], 420.5)
        self.assertEqual(rep["code_cache_summary"]["bytesSaved"], 134217728)
        md_single = mod.format_markdown_report(rep)
        self.assertIn("hydratedEntries=`24576`, hydratedMs=`420.5`", md_single)
        comp = mod.compare_reports(mod.parse_boot_log_text(base_log), rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["code_cache_hydrated_entries"]["delta"], 24576)
        self.assertEqual(rows["code_cache_bytes_saved"]["delta"], 134217728)

    def test_code_cache_by_round_and_per_worker_breakdown_without_double_counting(self):
        stats = [
            {"round": 1, "phase": "prewarm", "entries": 0, "hydratedEntries": 0, "hydratedMs": 0},
            {"round": 1, "phase": "live", "hits": 100, "misses": 2000, "totalCompileMs": 1200.5, "hydratedEntries": 0, "hydratedMs": 0, "lazyMaterializations": 0, "lazyMaterializeMs": 0},
            {"round": 1, "phase": "post-round", "entries": 2000, "hydratedEntries": 2000, "hydratedMs": 45.2},
            {"round": 2, "phase": "prewarm", "entries": 2000, "hydratedEntries": 2000, "hydratedMs": 50.0, "hostHydrateStats": {"requests": 2, "idbReads": 1, "sharedHits": 1, "errors": 0, "ttlEvictions": 0}},
            {"round": 2, "phase": "live", "hits": 1900, "misses": 100, "totalCompileMs": 80.0, "hydratedEntries": 2000, "hydratedMs": 51.0, "lazyMaterializations": 1900, "lazyMaterializeMs": 420.0},
            {"round": 2, "phase": "live", "hits": 500, "misses": 10, "totalCompileMs": 12.0, "hydratedEntries": 2000, "hydratedMs": 52.0, "lazyMaterializations": 500, "lazyMaterializeMs": 95.0},
            {"round": 2, "phase": "post-round", "entries": 2110, "hydratedEntries": 2110, "hydratedMs": 55.0, "hostHydrateStats": {"requests": 3, "idbReads": 1, "sharedHits": 2, "errors": 0, "ttlEvictions": 1}},
        ]
        log = f"CODE_CACHE_STATS: {json.dumps(stats)}\n"
        rep = mod.parse_boot_log_text(log)
        by_round = rep["code_cache_by_round"]
        self.assertEqual(by_round["round1"]["hits"], 100)
        self.assertEqual(by_round["round1"]["misses"], 2000)
        self.assertEqual(len(by_round["round1"]["workers"]), 1)
        self.assertEqual(by_round["round2"]["hits"], 2400)
        self.assertEqual(by_round["round2"]["misses"], 110)
        self.assertAlmostEqual(by_round["round2"]["totalCompileMs"], 92.0)
        self.assertEqual(by_round["round2"]["lazyMaterializations"], 2400)
        self.assertAlmostEqual(by_round["round2"]["lazyMaterializeMs"], 515.0)
        self.assertEqual(by_round["round2"]["hydratedEntries"], 2000)
        self.assertEqual(by_round["round2"]["hostHydrateStats"]["sharedHits"], 2)
        md = mod.format_markdown_report(rep)
        self.assertIn("### Code Cache By Round", md)
        self.assertIn("- round2: live_workers=`2`, hits=`2400`, misses=`110`", md)
        self.assertIn("worker#2 (live): hits=`500`", md)

    def test_startup_split_telemetry_and_markdown(self):
        log = "\n".join(
            [
                "[+45.000s] WINE_READY_OK=1 reason=explorer-desktop",
                "[+45.100s] SPLIT_NOOP_LAUNCH ts_ms=45100 pe=C:\\windows\\system32\\pe_noop.exe",
                "[+62.300s] [APP] SPLIT_NOOP_ENTRY",
                "[+62.500s] SPLIT_NOOP_EXIT status=0 ts_ms=62500 dt_ms=17400",
                "[+62.600s] SPLIT_WIN_LAUNCH ts_ms=62600 pe=C:\\windows\\system32\\pe_win.exe",
                "[+80.000s] [APP] SPLIT_WIN_ENTRY",
                "[+95.500s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+96.250s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                "[+96.400s] SPLIT_WIN_EXIT status=0 ts_ms=96400 dt_ms=33800",
                "[+96.410s] STARTUP_SPLIT_OK=1 ts_ms=96410 noop_ms=17400 win_ms=33800",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        sp = rep["startup_split"]
        self.assertIsNotNone(sp)
        self.assertTrue(sp["ok"])
        self.assertEqual(sp["ts_ms"], 96410)
        self.assertEqual(sp["noop_ms"], 17400)
        self.assertEqual(sp["win_ms"], 33800)
        self.assertEqual(sp["win_overhead_ms"], 16400)
        self.assertEqual(sp["noop_launch_ts_ms"], 45100)
        self.assertTrue(sp["noop_entry"])
        self.assertEqual(sp["noop_exit_status"], 0)
        self.assertEqual(sp["noop_exit_ts_ms"], 62500)
        self.assertEqual(sp["win_launch_ts_ms"], 62600)
        self.assertTrue(sp["win_entry"])
        self.assertTrue(sp["win_createwin_ok"])
        self.assertTrue(sp["win_first_msg_ok"])
        self.assertEqual(sp["win_exit_status"], 0)
        self.assertEqual(sp["win_exit_ts_ms"], 96400)
        self.assertAlmostEqual(sp["win_createwin_from_entry_s"], 15.5)
        self.assertAlmostEqual(sp["win_first_msg_from_createwin_s"], 0.75)
        self.assertEqual(sp["fail_markers"], [])

        md = mod.format_markdown_report(rep)
        self.assertIn("### Startup Split", md)
        self.assertIn("noop_ms: `17400`, win_ms: `33800`, win_overhead_ms: `16400`", md)
        self.assertIn("entry->createwin=`15.5`, createwin->first_msg=`0.75`", md)

        plain_rep = mod.parse_boot_log_text("[+10.000s] WINE_READY_OK=1 reason=explorer-desktop\n")
        self.assertIsNone(plain_rep["startup_split"])

    def test_compare_startup_split_reports_and_markdown(self):
        base_log = "\n".join(
            [
                "[+45.000s] WINE_READY_OK=1 reason=explorer-desktop",
                "[+45.100s] SPLIT_NOOP_LAUNCH ts_ms=45100",
                "[+65.100s] [APP] SPLIT_NOOP_ENTRY",
                "[+65.200s] SPLIT_NOOP_EXIT status=0 ts_ms=65200 dt_ms=20100",
                "[+65.300s] SPLIT_WIN_LAUNCH ts_ms=65300",
                "[+85.300s] [APP] SPLIT_WIN_ENTRY",
                "[+105.300s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+106.300s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                "[+106.400s] SPLIT_WIN_EXIT status=0 ts_ms=106400 dt_ms=41100",
                "[+106.410s] STARTUP_SPLIT_OK=1 ts_ms=106410 noop_ms=20100 win_ms=41100",
            ]
        )
        opt_log = "\n".join(
            [
                "[+30.000s] WINE_READY_OK=1 reason=explorer-desktop",
                "[+30.100s] SPLIT_NOOP_LAUNCH ts_ms=30100",
                "[+40.100s] [APP] SPLIT_NOOP_ENTRY",
                "[+40.200s] SPLIT_NOOP_EXIT status=0 ts_ms=40200 dt_ms=10100",
                "[+40.300s] SPLIT_WIN_LAUNCH ts_ms=40300",
                "[+50.300s] [APP] SPLIT_WIN_ENTRY",
                "[+60.300s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+60.800s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                "[+60.900s] SPLIT_WIN_EXIT status=0 ts_ms=60900 dt_ms=20600",
                "[+60.910s] STARTUP_SPLIT_OK=1 ts_ms=60910 noop_ms=10100 win_ms=20600",
            ]
        )
        comp = mod.compare_reports(mod.parse_boot_log_text(base_log), mod.parse_boot_log_text(opt_log))
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["startup_split_noop_ms"]["delta"], -10000)
        self.assertEqual(rows["startup_split_win_ms"]["delta"], -20500)
        self.assertEqual(rows["startup_split_win_overhead_ms"]["delta"], -10500)
        self.assertEqual(comp["startup_split"]["optimized"]["win_overhead_ms"], 10500)
        md = mod.format_compare_markdown(comp)
        self.assertIn("`startup_split_noop_ms`", md)
        self.assertIn("- startup_split:", md)
        self.assertIn("win_overhead_ms=10500", md)

    def test_startup_split_phase_breakdown_and_code_cache_xref(self):
        stats = [
            {"round": 1, "phase": "live", "hits": 120, "misses": 800, "totalCompileMs": 950.5, "hydratedEntries": 0, "hydratedMs": 0.0, "lazyMaterializations": 0, "lazyMaterializeMs": 0.0},
            {"round": 2, "phase": "live", "hits": 780, "misses": 20, "totalCompileMs": 45.0, "hydratedEntries": 800, "hydratedMs": 32.0, "lazyMaterializations": 780, "lazyMaterializeMs": 140.0},
        ]
        log = "\n".join(
            [
                "[+5.000s] [EXPLORER] [fex-sample] tid=10 dt_ms=1200 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/ntdll.so+0x10",
                "[+6.000s] [EXPLORER] [fex-slow-sys] tid=10 ms=3000 sys=202 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x20",
                "[+7.000s] [EXPLORER] [fex-thr] tid=10 mode=0 start_rip=0x1000 rsp=0x2000",
                "[+45.000s] WINE_READY_OK=1 reason=explorer-desktop",
                "[+45.100s] SPLIT_NOOP_LAUNCH ts_ms=45100",
                "[+50.000s] [APP] [fex-sample] tid=20 dt_ms=2500 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-windows/kernelbase.dll+0x30",
                "[+52.000s] [APP] [fex-slow-sys] tid=20 ms=4500 sys=0 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/ntdll.so+0x40",
                "[+53.000s] [APP] [fex-thr] tid=20 mode=0 start_rip=0x3000 rsp=0x4000",
                "[+53.100s] [APP] [fex-thr] tid=21 mode=0 start_rip=0x3100 rsp=0x4100",
                "[+62.300s] [APP] SPLIT_NOOP_ENTRY",
                "[+62.500s] SPLIT_NOOP_EXIT status=0 ts_ms=62500 dt_ms=17400",
                "[+62.600s] SPLIT_WIN_LAUNCH ts_ms=62600",
                "[+70.000s] [APP] [fex-sample] tid=30 dt_ms=4100 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-windows/user32.dll+0x50",
                "[+72.000s] [APP] [fex-slow-sys] tid=30 ms=6200 sys=202 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/win32u.so+0x60",
                "[+73.000s] [APP] [fex-thr] tid=30 mode=0 start_rip=0x5000 rsp=0x6000",
                "[+80.000s] [APP] SPLIT_WIN_ENTRY",
                "[+95.500s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+95.800s] [APP] [fex-sample] tid=30 dt_ms=900 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winex11.so+0x70",
                "[+96.000s] [APP] [fex-slow-sys] tid=30 ms=800 sys=47 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/winex11.so+0x80",
                "[+96.100s] [APP] [fex-thr] tid=31 mode=0 start_rip=0x7000 rsp=0x8000",
                "[+96.250s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                "[+96.400s] SPLIT_WIN_EXIT status=0 ts_ms=96400 dt_ms=33800",
                "[+96.410s] STARTUP_SPLIT_OK=1 ts_ms=96410 noop_ms=17400 win_ms=33800",
                f"CODE_CACHE_STATS: {json.dumps(stats)}",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        pb = rep["startup_split"]["phase_breakdown"]
        self.assertEqual(pb["explorer"]["sample"]["dt_ms"], 1200)
        self.assertEqual(pb["explorer"]["slow_sys"]["total_ms"], 3000)
        self.assertEqual(pb["explorer"]["thr"]["events"], 1)
        self.assertEqual(pb["pe_noop"]["sample"]["dt_ms"], 2500)
        self.assertEqual(pb["pe_noop"]["slow_sys"]["by_sys"]["0"], 4500)
        self.assertEqual(pb["pe_noop"]["thr"]["tid_count"], 2)
        self.assertEqual(pb["pe_win_pre_createwin"]["sample"]["dt_ms"], 4100)
        self.assertEqual(pb["pe_win_pre_createwin"]["slow_sys"]["by_sys"]["202"], 6200)
        self.assertEqual(pb["pe_win_post_createwin"]["sample"]["dt_ms"], 900)
        self.assertEqual(pb["pe_win_post_createwin"]["slow_sys"]["by_sys"]["47"], 800)
        self.assertEqual(pb["pe_win_post_createwin"]["thr"]["unique_tids"], ["31"])

        xref = rep["startup_split"]["code_cache_by_round"]
        self.assertAlmostEqual(xref["round1"]["totalCompileMs"], 950.5)
        self.assertAlmostEqual(xref["round2"]["lazyMaterializeMs"], 140.0)
        self.assertAlmostEqual(xref["round2"]["hydratedMs"], 32.0)

        md = mod.format_markdown_report(rep)
        self.assertIn("#### Startup Split Phase Breakdown", md)
        self.assertIn("`pe_win_pre_createwin`", md)
        self.assertIn("code_cache_xref:", md)

    def test_compare_host_hydrate_stats_and_swap_delta(self):
        base_stats = [
            {
                "round": 2,
                "phase": "post-round",
                "entries": 24576,
                "hydratedEntries": 24576,
                "hydratedMs": 2000.0,
                "hostHydrateStats": {"requests": 90, "idbReads": 1, "sharedHits": 89, "lastRowCount": 24576, "lastHydrateMs": 1850.0, "errors": 0, "ttlEvictions": 0},
            }
        ]
        opt_stats = [
            {
                "round": 2,
                "phase": "post-round",
                "entries": 24576,
                "hydratedEntries": 24576,
                "hydratedMs": 120.0,
                "hostHydrateStats": {"requests": 6, "idbReads": 1, "sharedHits": 5, "lastRowCount": 24576, "lastHydrateMs": 95.0, "errors": 0, "ttlEvictions": 0},
            }
        ]
        base_log = "\n".join(
            [
                "HOST_MEM: mem_available_mib=4000 swap_used_mib=100.0 chrome_rss_mib=2000.0",
                "HOST_MEM: mem_available_mib=1200 swap_used_mib=17691.0 chrome_rss_mib=6200.0",
                f"CODE_CACHE_STATS: {json.dumps(base_stats)}",
            ]
        )
        opt_log = "\n".join(
            [
                "HOST_MEM: mem_available_mib=4000 swap_used_mib=100.0 chrome_rss_mib=2000.0",
                "HOST_MEM: mem_available_mib=3400 swap_used_mib=300.0 chrome_rss_mib=2900.0",
                f"CODE_CACHE_STATS: {json.dumps(opt_stats)}",
            ]
        )
        b_rep = mod.parse_boot_log_text(base_log)
        o_rep = mod.parse_boot_log_text(opt_log)
        self.assertAlmostEqual(b_rep["host_mem"]["swap_used_mib_delta"], 17591.0)
        self.assertEqual(b_rep["host_hydrate_stats"]["requests"], 90)
        self.assertEqual(o_rep["host_hydrate_stats"]["lastRowCount"], 24576)

        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertAlmostEqual(rows["swap_used_delta_mib"]["delta"], -17391.0)
        self.assertEqual(rows["host_hydrate_requests"]["delta"], -84)
        self.assertAlmostEqual(rows["host_hydrate_last_ms"]["delta"], -1755.0)

        md_single = mod.format_markdown_report(b_rep)
        self.assertIn("lastRowCount=`24576`, lastHydrateMs=`1850.0`", md_single)
        self.assertIn("swap_used_trend: `100.0 -> 17691.0 MiB (+17591.0 MiB)`", md_single)

        md_comp = mod.format_compare_markdown(comp)
        self.assertIn("`swap_used_delta_mib`", md_comp)
        self.assertIn("`host_hydrate_requests`", md_comp)
        self.assertIn("- host_hydrate_stats:", md_comp)

    def test_startup_split_entry_fallback_without_launch_and_compare_guard(self):
        log = "\n".join(
            [
                "[+5.000s] [EXPLORER] [fex-sample] tid=10 dt_ms=1000 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x10",
                "[+240.000s] [APP] SPLIT_NOOP_ENTRY",
                "[+241.000s] [APP] [fex-slow-sys] tid=20 ms=2000 sys=0 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x20",
                "[+250.000s] [APP] SPLIT_WIN_ENTRY",
                "[+251.000s] [APP] [fex-sample] tid=30 dt_ms=3000 mod=/usr/lib/x86_64-linux-gnu/wine/x86_64-unix/win32u.so+0x30",
                "[+260.000s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+261.000s] [APP] [fex-slow-sys] tid=30 ms=4000 sys=0 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x40",
                "[+262.000s] [APP] SPLIT_WIN_FIRST_MSG_OK",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        pb = rep["startup_split"]["phase_breakdown"]
        self.assertEqual(pb["explorer"]["sample"]["dt_ms"], 1000)
        self.assertEqual(pb["pe_noop"]["slow_sys"]["total_ms"], 2000)
        self.assertEqual(pb["pe_win_pre_createwin"]["sample"]["dt_ms"], 3000)
        self.assertEqual(pb["pe_win_post_createwin"]["slow_sys"]["total_ms"], 4000)
        comp = mod.compare_reports(rep, mod.parse_boot_log_text("[+5.000s] DXVK_XWAYLAND_READY=1 elapsed=5.0s\n"))
        self.assertNotIn("startup_split", comp)

    def test_companion_summary_json_audio_and_input_status_compare(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            b_log = tmp_dir / "base.log"
            b_sum = tmp_dir / "base.summary.json"
            o_log = tmp_dir / "opt.log"
            o_sum = tmp_dir / "opt.summary.json"
            b_log.write_text("[+5.000s] DXVK_XWAYLAND_READY=1 elapsed=5.0s\n", encoding="utf-8")
            o_log.write_text("[+4.000s] DXVK_XWAYLAND_READY=1 elapsed=4.0s\n", encoding="utf-8")
            b_sum.write_text(
                json.dumps(
                    {
                        "audio_status": "state=suspended chunks=0 frames=0 rms=0.0",
                        "audio_summary": {"chunks": 0, "frames": 0, "rms": 0.0},
                        "input_status": "state=ready rings=40 events=0 keys=0 mouse=0",
                        "input_summary": {"rings": 40, "events": 0, "keys": 0, "mouse": 0},
                    }
                ),
                encoding="utf-8",
            )
            o_sum.write_text(
                json.dumps(
                    {
                        "audio_status": "state=running chunks=4 frames=8820 rms=0.42",
                        "audio_summary": {"chunks": 4, "frames": 8820, "rms": 0.42},
                        "input_status": "state=active rings=42 events=6 keys=2 mouse=4",
                        "input_summary": {"rings": 42, "events": 6, "keys": 2, "mouse": 4},
                    }
                ),
                encoding="utf-8",
            )
            b_rep = mod.parse_boot_log_file(b_log)
            o_rep = mod.parse_boot_log_file(o_log)
            self.assertEqual(b_rep["audio_probe"]["audio_summary"]["frames"], 0)
            self.assertEqual(o_rep["audio_probe"]["audio_summary"]["chunks"], 4)
            self.assertAlmostEqual(o_rep["audio_probe"]["audio_summary"]["rms"], 0.42)
            self.assertEqual(o_rep["input_probe"]["input_summary"]["events"], 6)
            self.assertEqual(o_rep["input_probe"]["input_summary"]["keys"], 2)
            self.assertEqual(o_rep["input_probe"]["input_summary"]["mouse"], 4)

            comp = mod.compare_reports(b_rep, o_rep)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["audio_chunks"]["delta"], 4)
            self.assertEqual(rows["audio_frames"]["delta"], 8820)
            self.assertAlmostEqual(rows["audio_rms"]["delta"], 0.42)
            self.assertEqual(rows["input_rings"]["delta"], 2)
            self.assertEqual(rows["input_events"]["delta"], 6)
            self.assertEqual(rows["input_keys"]["delta"], 2)
            self.assertEqual(rows["input_mouse"]["delta"], 4)

            md = mod.format_compare_markdown(comp)
            self.assertIn("chunks=4, frames=8820, rms=0.42", md)
            self.assertIn("rings=42, events=6, keys=2, mouse=4", md)

    def test_wow64_probe_telemetry_and_compare(self):
        fail_log = "\n".join(
            [
                "[+40.000s] WINE_READY_OK=1 reason=explorer-desktop",
                "[+50.000s] [APP] WOW64_PROBE_FAIL=ShellExecuteEx",
            ]
        )
        ok_log = "\n".join(
            [
                "[+30.000s] WINE_READY_OK=1 reason=explorer-desktop",
                "[+35.000s] [APP] WOW64_PROBE_OK",
                "[+36.000s] [APP] WOW64_GUI_PROBE_OK",
                "[+37.000s] [APP] WOW64_D3D9_OK",
                "[+38.000s] [APP] WOW64_D3D11_OK",
            ]
        )
        b_rep = mod.parse_boot_log_text(fail_log)
        o_rep = mod.parse_boot_log_text(ok_log)
        self.assertFalse(b_rep["wow64_probe"]["probe_ok"])
        self.assertEqual(b_rep["wow64_probe"]["fail_markers"], ["WOW64_PROBE_FAIL=ShellExecuteEx"])
        self.assertTrue(o_rep["wow64_probe"]["probe_ok"])
        self.assertEqual(
            o_rep["wow64_probe"]["markers"],
            ["WOW64_PROBE_OK", "WOW64_GUI_PROBE_OK", "WOW64_D3D9_OK", "WOW64_D3D11_OK"],
        )
        md_single = mod.format_markdown_report(o_rep)
        self.assertIn("### WoW64 Probe Telemetry", md_single)
        self.assertIn("WOW64_PROBE_OK, WOW64_GUI_PROBE_OK, WOW64_D3D9_OK, WOW64_D3D11_OK", md_single)
        comp = mod.compare_reports(b_rep, o_rep)
        md_comp = mod.format_compare_markdown(comp)
        self.assertIn("- wow64_probe:", md_comp)
        self.assertIn("probe_ok=True", md_comp)

    def test_hydration_regression_warning_when_host_requests_nonzero_and_live_hydrated_zero(self):
        stats = [
            {"round": 1, "phase": "live", "hits": 108, "misses": 9940, "entries": 10048, "hydratedEntries": 0, "hydratedMs": 0.0},
            {"round": 1, "phase": "live", "hits": 0, "misses": 5952, "entries": 5952, "hydratedEntries": 0, "hydratedMs": 0.0},
            {
                "round": 1,
                "phase": "post-round",
                "entries": 24576,
                "hydratedEntries": 0,
                "hydratedMs": 0.0,
                "hostHydrateStats": {"requests": 21, "idbReads": 16, "sharedHits": 5, "lastRowCount": 24576, "lastHydrateMs": 2291.0},
            },
        ]
        rep = mod.parse_boot_log_text(f"CODE_CACHE_STATS: {json.dumps(stats)}\n")
        diag = rep["code_cache_diagnostics"]
        self.assertIsNotNone(diag)
        self.assertTrue(diag["hydration_timeout"])
        self.assertEqual(diag["host_hydrate_requests"], 21)
        self.assertEqual(diag["post_round_hydrated_entries"], 24576)
        md = mod.format_markdown_report(rep)
        self.assertIn("WARNING:", md)
        self.assertIn("warm-cache hydration regression", md)

    def test_compare_markdown_includes_audio_input_wow64_and_host_hydrate_regression(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            b_log = tmp_dir / "base.log"
            b_sum = tmp_dir / "base.summary.json"
            o_log = tmp_dir / "opt.log"
            o_sum = tmp_dir / "opt.summary.json"
            b_stats = [
                {"round": 1, "phase": "live", "hits": 0, "misses": 500, "entries": 500, "hydratedEntries": 0, "hydratedMs": 0.0},
                {
                    "round": 1,
                    "phase": "post-round",
                    "entries": 24576,
                    "hydratedEntries": 0,
                    "hostHydrateStats": {"requests": 21, "idbReads": 16, "sharedHits": 5, "lastRowCount": 24576, "lastHydrateMs": 2200.0},
                },
            ]
            o_stats = [
                {"round": 1, "phase": "live", "hits": 480, "misses": 20, "entries": 500, "hydratedEntries": 24576, "hydratedMs": 120.0},
                {
                    "round": 1,
                    "phase": "post-round",
                    "entries": 24576,
                    "hydratedEntries": 24576,
                    "hostHydrateStats": {"requests": 4, "idbReads": 1, "sharedHits": 3, "lastRowCount": 24576, "lastHydrateMs": 80.0},
                },
            ]
            b_log.write_text(
                "\n".join(
                    [
                        "[+5.000s] [APP] WOW64_PROBE_FAIL=ShellExecuteEx",
                        f"CODE_CACHE_STATS: {json.dumps(b_stats)}",
                    ]
                ),
                encoding="utf-8",
            )
            o_log.write_text(
                "\n".join(
                    [
                        "[+4.000s] [APP] WOW64_PROBE_OK",
                        f"CODE_CACHE_STATS: {json.dumps(o_stats)}",
                    ]
                ),
                encoding="utf-8",
            )
            b_sum.write_text(
                json.dumps(
                    {
                        "audio_status": "state=suspended chunks=0 frames=0 rms=0.0",
                        "input_status": "state=ready rings=40 events=0 keys=0 mouse=0",
                    }
                ),
                encoding="utf-8",
            )
            o_sum.write_text(
                json.dumps(
                    {
                        "audio_status": "state=running chunks=5 frames=11025 rms=0.35",
                        "input_status": "state=active rings=42 events=8 keys=3 mouse=5",
                    }
                ),
                encoding="utf-8",
            )
            b_rep = mod.parse_boot_log_file(b_log)
            o_rep = mod.parse_boot_log_file(o_log)
            comp = mod.compare_reports(b_rep, o_rep)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["wow64_probe_ok"]["delta"], 1)
            self.assertEqual(rows["host_hydrate_regression"]["delta"], -1)
            md = mod.format_compare_markdown(comp)
            self.assertIn("`wow64_probe_ok`", md)
            self.assertIn("`host_hydrate_regression`", md)
            self.assertIn("chunks=5, frames=11025, rms=0.35", md)
            self.assertIn("rings=42, events=8, keys=3, mouse=5", md)
            self.assertIn("fail=WOW64_PROBE_FAIL=ShellExecuteEx", md)
            self.assertIn("REGRESSION(live_hyd=0)", md)

    def test_input_probe_ready_without_cdp_or_events_zero_emits_warning(self) -> None:
        stall_log = "\n".join(
            [
                "Round 1: DXVK_RUNNER_START mode=dxvk profile=input-probe pe=C:\\windows\\system32\\input_probe.exe marker=INPUT_PROBE_OK",
                "Round 1: [APP] INPUT_PROBE_READY",
                "INPUT_STATUS: state=ready rings=40 events=0 keys=0 mouse=0",
                "Round 1: [APP] INPUT_PROBE_FAIL=timeout",
            ]
        )
        rep = mod.parse_boot_log_text(stall_log)
        ip = rep["input_probe"]
        self.assertTrue(ip["ready_seen"])
        self.assertFalse(ip["cdp_dispatched"])
        self.assertTrue(ip["warning"]["input_probe_stall"])
        md = mod.format_markdown_report(rep)
        self.assertIn("- WARNING: `input-probe stall: ready_seen=True, cdp_dispatched=False, events=0`", md)

        ok_log = "\n".join(
            [
                "Round 1: DXVK_RUNNER_START mode=dxvk profile=input-probe pe=C:\\windows\\system32\\input_probe.exe marker=INPUT_PROBE_OK",
                "Round 1: [APP] INPUT_PROBE_READY",
                "INPUT_PROBE_CDP_DISPATCHED key=Space mouse=click",
                "INPUT_STATUS: state=active rings=40 events=3 keys=1 mouse=2",
                "Round 1: [APP] INPUT_PROBE_OK",
            ]
        )
        ok_rep = mod.parse_boot_log_text(ok_log)
        self.assertNotIn("warning", ok_rep["input_probe"])

        wow64_log = "\n".join(
            [
                "Round 1: DXVK_RUNNER_START mode=dxvk profile=wow64-probe pe=C:\\windows\\system32\\wow64_probe.exe marker=WOW64_PROBE_OK",
                "INPUT_STATUS: state=ready rings=40 events=0 keys=0 mouse=0",
            ]
        )
        wow64_rep = mod.parse_boot_log_text(wow64_log)
        self.assertNotIn("warning", wow64_rep["input_probe"])

    def test_code_cache_retained_bytes_summary_and_compare(self) -> None:
        b_log = "CODE_CACHE_STATS: " + json.dumps(
            {"hits": 900, "misses": 100, "hitRate": 0.9, "lazyMaterializations": 500, "retainedBytes": 166346816}
        )
        o_log = "CODE_CACHE_STATS: " + json.dumps(
            {"hits": 950, "misses": 50, "hitRate": 0.95, "lazyMaterializations": 600, "retainedBytes": 0}
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        self.assertEqual(b_rep["code_cache_summary"]["retainedBytes"], 166346816)
        self.assertEqual(o_rep["code_cache_summary"]["retainedBytes"], 0)
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["code_cache_retained_bytes"]["baseline"], 166346816)
        self.assertEqual(rows["code_cache_retained_bytes"]["optimized"], 0)
        self.assertEqual(rows["code_cache_retained_bytes"]["delta"], -166346816)
        self.assertIn("`code_cache_retained_bytes`", mod.format_compare_markdown(comp))

    def test_wayland_input_fex_wl_poll_display_events_and_compare(self) -> None:
        b_log = "\n".join(
            [
                "[APP] [fex-wl] PollDisplayEvents call #1 rc=0 sid=1",
                "[APP] [fex-wl] PollDisplayEvents call #2 rc=0 sid=1",
            ]
        )
        o_log = "\n".join(
            [
                "[APP] [fex-wl] PollDisplayEvents call #1 rc=0 sid=2",
                "[APP] [fex-wl] PollDisplayEvents call #2 rc=2 sid=2",
                "[APP] [fex-wl] PollDisplayEvents #0 type=1 sid=2 key_btn=57 state=1 x=0 y=0",
                "[APP] [fex-wl] PollDisplayEvents #1 type=3 sid=2 key_btn=1 state=1 x=120 y=80",
                "[APP] [fex-wl] ForwardKeyboardKey key=57 state=1",
                "[APP] [fex-wl] ForwardPointerMotion x=120 y=80 listener2=1",
                "[APP] [fex-wl] ForwardPointerButton button=272 state=1",
            ]
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        wl = o_rep["wayland_input"]
        self.assertEqual(wl["poll_calls"], 2)
        self.assertEqual(wl["poll_nonzero_calls"], 1)
        self.assertEqual(wl["poll_events"], 2)
        self.assertEqual(wl["poll_events_returned"], 2)
        self.assertEqual(wl["forward_key"], 1)
        self.assertEqual(wl["forward_motion"], 1)
        self.assertEqual(wl["forward_button"], 1)
        self.assertEqual(wl["sids"], [2])
        md = mod.format_markdown_report(o_rep)
        self.assertIn("### Wayland Input Diagnostics", md)
        self.assertIn("PollDisplayEvents: calls=`2`, nonzero_calls=`1`, events=`2`, events_returned=`2`", md)
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["wl_poll_events"]["delta"], 2)
        self.assertIn("- wayland_input:", mod.format_compare_markdown(comp))

    def test_x_error_badwindow_extraction_warning_and_compare(self) -> None:
        b_log = "\n".join(
            [
                "Round 1: [APP] X Error of failed request:  BadWindow (invalid Window parameter)",
                "Round 1: [APP]   Major opcode of failed request:  1 (X_CreateWindow)",
                "Round 1: [APP]   Resource id in failed request:  0x400006",
            ]
        )
        o_log = "Round 1: [APP] INPUT_PROBE_OK\n"
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        self.assertEqual(b_rep["x_error_count"], 1)
        self.assertEqual(b_rep["x_errors"][0]["error"], "BadWindow (invalid Window parameter)")
        self.assertEqual(b_rep["x_errors"][0]["major_opcode"], "1 (X_CreateWindow)")
        self.assertEqual(b_rep["x_errors"][0]["resource_id"], "0x400006")
        self.assertTrue(b_rep["x_error_warning"]["bad_window"])
        self.assertIsNone(o_rep["x_error_warning"])
        md = mod.format_markdown_report(b_rep)
        self.assertIn("### X11 Errors (1)", md)
        self.assertIn("- WARNING: `X Error detected: count=1, first=BadWindow (invalid Window parameter)", md)
        comp = mod.compare_reports(b_rep, o_rep)
        self.assertEqual(comp["x_errors"], {"baseline": 1, "optimized": 0, "delta": -1})
        self.assertIn("- x_errors: `1` -> `0` (delta `-1`)", mod.format_compare_markdown(comp))

    def test_syscall_names_and_sample_reason1_breakdown(self) -> None:
        log = "\n".join(
            [
                "[+  1.00s] [fex-slow-sys] tid=10 ms=5000 sys=202 mod=ntdll.so+0x1",
                "[+  2.00s] [fex-slow-sys] tid=10 ms=2000 sys=435 mod=libc.so.6+0x2",
                "[+  3.00s] [fex-sample] tid=10 dt_ms=2000 reason=1 sys=14 mod=libc.so.6+0x3",
                "[+  4.00s] [fex-sample] tid=10 dt_ms=2000 reason=1 sys=14 mod=libc.so.6+0x3",
                "[+  5.00s] [fex-sample] tid=10 dt_ms=2000 reason=1 sys=262 mod=libc.so.6+0x4",
                "[+  6.00s] [fex-sample] tid=10 dt_ms=2000 reason=0 sys=30 mod=ntdll.so+0x5",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        self.assertEqual(
            rep["sample"]["by_sys"],
            [
                {"sys": "14", "name": "rt_sigprocmask", "hits": 2},
                {"sys": "262", "name": "newfstatat", "hits": 1},
            ],
        )
        md = mod.format_markdown_report(rep)
        self.assertIn("- syscall_names: `202=futex, 435=clone3`", md)
        self.assertIn("### `[fex-sample]` Top-5 Syscalls (reason=1)", md)
        self.assertIn("| 14 | rt_sigprocmask | 2 |", md)
        self.assertIn("| 262 | newfstatat | 1 |", md)
        comp = mod.compare_reports(rep, mod.parse_boot_log_text(""))
        self.assertIn("- syscall_names: `202=futex, 435=clone3`", mod.format_compare_markdown(comp))

    def test_fex_jit_trap_extraction_markdown_and_compare(self) -> None:
        b_log = "\n".join(
            [
                "[+ 12.00s] [APP] [fex-jit-trap] firstSlot=1024 ord=6 funcs=12 frame=0x7ffffffedbc8 err=unreachable",
                "[+ 12.10s] [APP] [fex-jit-trap] firstSlot=2048 ord=0 funcs=4 frame=0x7ffffffedaa0 err=memory access out of bounds",
            ]
        )
        o_log = "[+ 10.00s] [APP] INPUT_PROBE_OK\n"
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        self.assertEqual(b_rep["jit_trap_count"], 2)
        self.assertEqual(b_rep["jit_traps"][0]["first_slot"], 1024)
        self.assertEqual(b_rep["jit_traps"][0]["ord"], 6)
        self.assertEqual(b_rep["jit_traps"][0]["funcs"], 12)
        self.assertEqual(b_rep["jit_traps"][0]["frame"], "0x7ffffffedbc8")
        self.assertEqual(b_rep["jit_traps"][0]["err"], "unreachable")
        self.assertEqual(b_rep["jit_traps"][1]["err"], "memory access out of bounds")
        md = mod.format_markdown_report(b_rep)
        self.assertIn("### JIT Traps (2)", md)
        self.assertIn("firstSlot=1024 ord=6 funcs=12 frame=0x7ffffffedbc8 err=unreachable", md)
        comp = mod.compare_reports(b_rep, o_rep)
        self.assertEqual(comp["jit_traps"], {"baseline": 2, "optimized": 0, "delta": -2})
        self.assertIn("- jit_traps: `2` -> `0` (delta `-2`)", mod.format_compare_markdown(comp))

    def test_input_probe_latency_metrics_and_compare(self) -> None:
        b_log = "\n".join(
            [
                "[+100.000s] [APP] INPUT_PROBE_READY",
                "[+102.500s] INPUT_PROBE_CDP_DISPATCHED key=KeyA mouse=click",
                "[+104.250s] [APP] INPUT_MOUSE_MOVE_OK",
                "[+105.000s] [APP] INPUT_MOUSE_CLICK_OK",
                "[+105.500s] [APP] INPUT_KEY_OK",
                "[+106.000s] [APP] INPUT_PROBE_OK",
            ]
        )
        o_log = "\n".join(
            [
                "[+ 90.000s] [APP] INPUT_PROBE_READY",
                "[+ 91.000s] INPUT_PROBE_CDP_DISPATCHED key=KeyA mouse=click",
                "[+ 91.500s] [APP] INPUT_MOUSE_MOVE_OK",
                "[+ 92.000s] [APP] INPUT_PROBE_OK",
            ]
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        self.assertEqual(
            b_rep["input_probe"]["latencies"],
            {
                "ready_to_cdp_s": 2.5,
                "ready_to_mouse_move_s": 4.25,
                "ready_to_mouse_click_s": 5.0,
                "ready_to_key_s": 5.5,
                "ready_to_probe_ok_s": 6.0,
                "cdp_to_probe_ok_s": 3.5,
            },
        )
        md = mod.format_markdown_report(b_rep)
        self.assertIn("- latencies: `ready_to_cdp_s=2.500s, ready_to_mouse_move_s=4.250s", md)
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["input_ready_to_mouse_move_s"]["baseline"], 4.25)
        self.assertEqual(rows["input_ready_to_mouse_move_s"]["optimized"], 1.5)
        self.assertEqual(rows["input_ready_to_probe_ok_s"]["baseline"], 6.0)
        self.assertEqual(rows["input_ready_to_probe_ok_s"]["optimized"], 2.0)

    def test_fex_wl_add_listener_seat_keyboard_pointer_counts(self) -> None:
        log = "\n".join(
            [
                "Round 1: [XWAYLAND] [fex-wl] add_listener seat px=0x1000 ver=5",
                "Round 1: [XWAYLAND] [fex-wl] add_listener keyboard handle=0x2000",
                "Round 1: [XWAYLAND] [fex-wl] add_listener pointer handle=0x3000",
                "Round 1: [XWAYLAND] [fex-wl] add_listener pointer handle=0x3004",
            ]
        )
        rep = mod.parse_boot_log_text(log)
        wl = rep["wayland_input"]
        self.assertEqual(wl["add_listener_seat"], 1)
        self.assertEqual(wl["add_listener_keyboard"], 1)
        self.assertEqual(wl["add_listener_pointer"], 2)
        md = mod.format_markdown_report(rep)
        self.assertIn("- Listeners: seat=`1`, keyboard=`1`, pointer=`2`", md)
        comp = mod.compare_reports(mod.parse_boot_log_text(""), rep)
        self.assertIn("listeners=0/0/0` -> `", mod.format_compare_markdown(comp))
        self.assertIn("listeners=1/1/2`", mod.format_compare_markdown(comp))

    def test_code_cache_gc_stats_and_compile_ms_compare(self) -> None:
        b_log = "CODE_CACHE_STATS: " + json.dumps(
            {
                "hits": 500,
                "misses": 500,
                "totalCompileMs": 1200.5,
                "lazyMaterializeMs": 450.0,
                "gcStats": {"nudges": 3, "uncollected": 40, "idleModuleDrops": 10, "released": 50, "collected": 10},
            }
        )
        o_log = "CODE_CACHE_STATS: " + json.dumps(
            {
                "hits": 950,
                "misses": 50,
                "totalCompileMs": 200.0,
                "lazyMaterializeMs": 80.0,
                "gcStats": {"nudges": 1, "uncollected": 5, "idleModuleDrops": 2, "released": 50, "collected": 45},
            }
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        self.assertIn("- gcStats: nudges=`3`, uncollected=`40`, idleModuleDrops=`10`", mod.format_markdown_report(b_rep))
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["code_cache_compile_ms"]["delta"], -1000.5)
        self.assertEqual(rows["gc_nudges"]["delta"], -2)
        self.assertEqual(rows["gc_uncollected"]["delta"], -35)
        self.assertEqual(rows["gc_idle_module_drops"]["delta"], -8)

    def test_host_hydrate_compiled_module_shares_and_packed_rebuilds_compare(self) -> None:
        b_log = "CODE_CACHE_STATS: " + json.dumps(
            [
                {
                    "round": 1,
                    "phase": "post-round",
                    "entries": 24576,
                    "hydratedEntries": 24576,
                    "hostHydrateStats": {
                        "requests": 23,
                        "idbReads": 13,
                        "sharedHits": 10,
                        "packedRebuilds": 9,
                        "compiledModuleShares": 0,
                        "compiledModuleFallbacks": 0,
                        "precompiledModules": 0,
                        "precompileMs": 0.0,
                        "lastRowCount": 24576,
                        "lastHydrateMs": 2127.0,
                    },
                }
            ]
        )
        o_log = "CODE_CACHE_STATS: " + json.dumps(
            [
                {
                    "round": 1,
                    "phase": "post-round",
                    "entries": 24576,
                    "hydratedEntries": 24576,
                    "hostHydrateStats": {
                        "requests": 23,
                        "idbReads": 1,
                        "sharedHits": 22,
                        "packedRebuilds": 1,
                        "compiledModuleShares": 1200,
                        "compiledModuleFallbacks": 2,
                        "precompiledModules": 256,
                        "precompileMs": 189.5,
                        "lastRowCount": 24576,
                        "lastHydrateMs": 450.0,
                    },
                }
            ]
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        self.assertIn(
            "compiledModuleShares=`1200`, compiledModuleFallbacks=`2`, precompiledModules=`256`, precompileMs=`189.5`",
            mod.format_markdown_report(o_rep),
        )
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["host_hydrate_shared_hits"]["delta"], 12)
        self.assertEqual(rows["host_hydrate_packed_rebuilds"]["delta"], -8)
        self.assertEqual(rows["host_hydrate_compiled_module_shares"]["delta"], 1200)
        self.assertEqual(rows["host_hydrate_compiled_module_fallbacks"]["delta"], 2)
        self.assertEqual(rows["host_hydrate_precompiled_modules"]["delta"], 256)
        self.assertEqual(rows["host_hydrate_precompile_ms"]["delta"], 189.5)
        self.assertIn("rebuilds=1, modShares=1200, modFallbacks=2, precomp=256, precompMs=189.5", mod.format_compare_markdown(comp))

    def test_wine_errors_extraction_and_markdown(self):
        extra_errs = "\n".join(f"0042:err:module:import_dll Library missing_{i}.dll" for i in range(22))
        log = "\n".join(
            [
                "ShellExecuteEx failed: File not found.",
                "ShellExecuteEx failed: File not found.",
                "0024:winediag:LdrInitializeThunk wine-9.0 (Ubuntu 9.0~repack-4build3)",
                "Application could not be started, or no application associated with the specified file.",
                extra_errs,
            ]
        )
        rep = mod.parse_boot_log_text(log)
        wes = rep["wine_errors"]
        self.assertEqual(len(wes), 20)
        self.assertEqual(wes[0], "ShellExecuteEx failed: File not found.")
        self.assertEqual(wes[1], "0024:winediag:LdrInitializeThunk wine-9.0 (Ubuntu 9.0~repack-4build3)")
        self.assertEqual(wes[19], "0042:err:module:import_dll Library missing_16.dll")
        md = mod.format_markdown_report(rep)
        self.assertIn("### Wine Errors (20)", md)
        self.assertIn("summary: count=`20`, first=`ShellExecuteEx failed: File not found.`", md)

    def test_compare_host_mem_peak_rss_and_swap_delta_summary(self):
        b_log = "\n".join(
            [
                "HOST_MEM: round=1 mem_available_mib=8000.0 swap_used_mib=100.0 chrome_rss_mib=4000.0",
                "HOST_MEM: round=2 mem_available_mib=4000.0 swap_used_mib=600.0 chrome_rss_mib=6200.0",
            ]
        )
        o_log = "\n".join(
            [
                "HOST_MEM: round=1 mem_available_mib=9000.0 swap_used_mib=50.0 chrome_rss_mib=3000.0",
                "HOST_MEM: round=2 mem_available_mib=7500.0 swap_used_mib=150.0 chrome_rss_mib=4100.0",
            ]
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertAlmostEqual(rows["chrome_rss_peak_mib"]["delta"], -2100.0)
        self.assertAlmostEqual(rows["swap_used_delta_mib"]["delta"], -400.0)
        self.assertAlmostEqual(comp["host_mem"]["peak_chrome_rss_mib_delta"], -2100.0)
        self.assertAlmostEqual(comp["host_mem"]["swap_used_mib_delta_change"], -400.0)
        md = mod.format_compare_markdown(comp)
        self.assertIn("peak_chrome_rss_mib=6200.0, swap_used_mib_delta=500.0", md)
        self.assertIn("peak_chrome_rss_mib=4100.0, swap_used_mib_delta=100.0", md)
        self.assertIn("rss_delta=-2100.0 MiB, swap_delta_change=-400.0 MiB", md)

    def test_wasm_errors_extraction_and_markdown(self):
        extra_errs = "\n".join(f"RuntimeError: table index is out of bounds #{i}" for i in range(22))
        log = "\n".join(
            [
                "[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type",
                "[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type",
                "RuntimeError: unreachable executed",
                extra_errs,
            ]
        )
        rep = mod.parse_boot_log_text(log)
        wasms = rep["wasm_errors"]
        self.assertEqual(len(wasms), 20)
        self.assertEqual(
            wasms[0],
            "[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type",
        )
        self.assertEqual(wasms[1], "RuntimeError: unreachable executed")
        self.assertEqual(wasms[19], "RuntimeError: table index is out of bounds #17")
        md = mod.format_markdown_report(rep)
        self.assertIn("### Wasm Errors (20)", md)
        self.assertIn(
            "summary: count=`20`, first=`[fex-code-arena] publish failed: CompileError WebAssembly.compile(): invalid block type`",
            md,
        )

    def test_compare_packed_rebuilds_and_shared_module_hits(self):
        b_log = "\n".join(
            [
                "CODE_CACHE_STATS: "
                + json.dumps(
                    [
                        {
                            "round": 1,
                            "phase": "live",
                            "hits": 200,
                            "misses": 10,
                            "sharedModuleHits": 12,
                            "hostHydrateStats": {"requests": 2, "packedRebuilds": 4},
                        }
                    ]
                ),
            ]
        )
        o_log = "\n".join(
            [
                "CODE_CACHE_STATS: "
                + json.dumps(
                    [
                        {
                            "round": 1,
                            "phase": "live",
                            "hits": 500,
                            "misses": 2,
                            "sharedModuleHits": 95,
                            "hostHydrateStats": {"requests": 4, "packedRebuilds": 1},
                        }
                    ]
                ),
            ]
        )
        b_rep = mod.parse_boot_log_text(b_log)
        o_rep = mod.parse_boot_log_text(o_log)
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["host_hydrate_packed_rebuilds"]["delta"], -3)
        self.assertEqual(rows["code_cache_shared_module_hits"]["baseline"], 12)
        self.assertEqual(rows["code_cache_shared_module_hits"]["optimized"], 95)
        self.assertEqual(rows["code_cache_shared_module_hits"]["delta"], 83)
        md = mod.format_compare_markdown(comp)
        self.assertIn("| `host_hydrate_packed_rebuilds` | 4rebuilds | 1rebuilds | -3 |", md)
        self.assertIn("| `code_cache_shared_module_hits` | 12hits | 95hits | +83 |", md)
        self.assertIn("rebuilds=1", md)

    def test_summary_json_native_input_and_compare(self):
        with tempfile.TemporaryDirectory() as td:
            base_p = Path(td) / "base.summary.json"
            opt_p = Path(td) / "opt.summary.json"
            base_p.write_text(
                json.dumps(
                    {
                        "profile": "d3d11-scene",
                        "rounds": [
                            {
                                "round": 1,
                                "timing": {"xwayland_s": 2.0, "explorer_s": 20.0, "app_s": 60.0},
                                "wine_errors": ["ShellExecuteEx failed: File not found."],
                                "wasm_errors": ["RuntimeError: unreachable"],
                            }
                        ],
                        "host_mem": {"peak_chrome_rss_mib": 6200.0, "swap_used_mib_delta": 500.0},
                        "codeCacheSummary": {"hits": 200, "misses": 10, "sharedModuleHits": 10},
                        "hostHydrateStats": {"requests": 2, "packedRebuilds": 4, "compiledModuleShares": 20},
                    }
                ),
                encoding="utf-8",
            )
            opt_p.write_text(
                json.dumps(
                    {
                        "profile": "d3d11-scene",
                        "rounds": [
                            {
                                "round": 1,
                                "timing": {"xwayland_s": 1.0, "explorer_s": 5.0, "app_s": 15.0},
                            }
                        ],
                        "host_mem": {"peak_chrome_rss_mib": 4100.0, "swap_used_mib_delta": 100.0},
                        "codeCacheSummary": {"hits": 500, "misses": 2, "sharedModuleHits": 95},
                        "hostHydrateStats": {"requests": 4, "packedRebuilds": 1, "compiledModuleShares": 120},
                    }
                ),
                encoding="utf-8",
            )
            b_rep = mod.parse_boot_log_file(base_p)
            self.assertEqual(b_rep["stages"]["explorer_s"], 20.0)
            self.assertEqual(b_rep["stages"]["app_s"], 60.0)
            self.assertEqual(b_rep["wine_errors"], ["ShellExecuteEx failed: File not found."])
            self.assertEqual(b_rep["wasm_errors"], ["RuntimeError: unreachable"])

            res = subprocess.run(
                [sys.executable, str(mod.__file__), "--compare", str(base_p), str(opt_p), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(res.stdout)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["explorer_s"]["speedup"], 4.0)
            self.assertEqual(rows["app_s"]["speedup"], 4.0)
            self.assertEqual(rows["chrome_rss_peak_mib"]["delta"], -2100.0)
            self.assertEqual(rows["swap_used_delta_mib"]["delta"], -400.0)
            self.assertEqual(rows["code_cache_shared_module_hits"]["delta"], 85)
            self.assertEqual(rows["host_hydrate_packed_rebuilds"]["delta"], -3)
            self.assertEqual(rows["host_hydrate_compiled_module_shares"]["delta"], 100)

    def test_summary_json_audio_summary_extraction_and_compare(self):
        with tempfile.TemporaryDirectory() as td:
            base_p = Path(td) / "base.summary.json"
            opt_p = Path(td) / "opt.summary.json"
            base_p.write_text(
                json.dumps(
                    {
                        "audio_summary": {
                            "streams": 1,
                            "chunks": 2,
                            "audio_frames": 1024,
                            "rms": 0.12,
                            "whdr_done": False,
                            "wait_ms": 500,
                        }
                    }
                ),
                encoding="utf-8",
            )
            opt_p.write_text(
                json.dumps(
                    {
                        "audio_summary": {
                            "streams": 1,
                            "chunks": 12,
                            "frames": 5292,
                            "rms": 0.45,
                            "whdr_done": True,
                            "wait_ms": 180,
                            "openCalls": 1,
                            "openFail": 0,
                            "lastOpenError": "none",
                        }
                    }
                ),
                encoding="utf-8",
            )
            b_rep = mod.parse_boot_log_file(base_p)
            o_rep = mod.parse_boot_log_file(opt_p)
            self.assertEqual(b_rep["audio_probe"]["whdr_done"], False)
            self.assertEqual(b_rep["audio_probe"]["audio_summary"]["frames"], 1024)
            self.assertEqual(b_rep["audio_probe"]["audio_summary"]["wait_ms"], 500)
            self.assertEqual(o_rep["audio_probe"]["whdr_done"], True)
            self.assertEqual(o_rep["audio_probe"]["audio_summary"]["frames"], 5292)
            self.assertEqual(o_rep["audio_probe"]["audio_summary"]["chunks"], 12)
            self.assertEqual(o_rep["audio_probe"]["audio_summary"]["wait_ms"], 180)
            self.assertEqual(o_rep["audio_probe"]["audio_summary"]["openCalls"], 1)
            self.assertEqual(o_rep["audio_probe"]["audio_summary"]["lastOpenError"], "none")

            comp = mod.compare_reports(b_rep, o_rep)
            rows = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(rows["audio_chunks"]["delta"], 10)
            self.assertEqual(rows["audio_frames"]["delta"], 4268)
            self.assertAlmostEqual(rows["audio_rms"]["delta"], 0.33)
            self.assertEqual(rows["audio_wait_ms"]["delta"], -320)
            md = mod.format_compare_markdown(comp)
            self.assertIn("chunks=12, frames=5292, rms=0.45, wait_ms=180", md)

    def test_summary_json_markers_and_compare_across_cubes_audio_wow64(self):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            d9_p = td_p / "d3d9-cube.summary.json"
            d11_p = td_p / "d3d11-cube.summary.json"
            aud_p = td_p / "audio-probe.summary.json"
            wow_p = td_p / "wow64-probe.summary.json"

            d9_p.write_text(
                json.dumps(
                    {
                        "profile": "d3d9-cube",
                        "rounds": [
                            {
                                "round": 1,
                                "timing": {"xwayland_s": 1.5, "explorer_s": 10.0, "app_s": 20.0},
                                "markers": ["DX9_CUBE_CREATEWIN_OK", "DX9_CUBE_DEVICE_OK", "DX9_CUBE_FRAMES_OK"],
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            d11_p.write_text(
                json.dumps(
                    {
                        "profile": "d3d11-cube",
                        "rounds": [
                            {
                                "round": 1,
                                "timing": {"xwayland_s": 1.0, "explorer_s": 5.0, "app_s": 10.0},
                                "markers": ["DX11_CUBE_CREATEWIN_OK", "DX11_CUBE_DEVICE_OK", "DX11_CUBE_FRAMES_OK"],
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            aud_p.write_text(
                json.dumps(
                    {
                        "profile": "audio-probe",
                        "rounds": [
                            {
                                "round": 1,
                                "markers": ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
                            }
                        ],
                        "audio_summary": {"frames": 5292, "whdr_done": True, "wait_ms": 200},
                    }
                ),
                encoding="utf-8",
            )
            wow_p.write_text(
                json.dumps(
                    {
                        "profile": "wow64-probe",
                        "rounds": [
                            {
                                "round": 1,
                                "markers": ["WOW64_D3D11_DRAW_OK"],
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )

            d9_rep = mod.parse_boot_log_file(d9_p)
            d11_rep = mod.parse_boot_log_file(d11_p)
            aud_rep = mod.parse_boot_log_file(aud_p)
            wow_rep = mod.parse_boot_log_file(wow_p)

            self.assertEqual([m["name"] for m in d9_rep["milestones"]], ["DX9_CUBE_CREATEWIN_OK", "DX9_CUBE_DEVICE_OK", "DX9_CUBE_FRAMES_OK"])
            self.assertEqual([m["name"] for m in d11_rep["milestones"]], ["DX11_CUBE_CREATEWIN_OK", "DX11_CUBE_DEVICE_OK", "DX11_CUBE_FRAMES_OK"])
            self.assertTrue(aud_rep["audio_probe"]["open_ok"])
            self.assertTrue(aud_rep["audio_probe"]["write_ok"])
            self.assertTrue(aud_rep["audio_probe"]["probe_ok"])
            self.assertTrue(wow_rep["wow64_probe"]["probe_ok"])
            self.assertEqual(wow_rep["wow64_probe"]["markers"], ["WOW64_D3D11_DRAW_OK"])

            comp = mod.compare_reports(d9_rep, d11_rep)
            self.assertEqual(comp["milestones"]["baseline"], ["DX9_CUBE_CREATEWIN_OK", "DX9_CUBE_DEVICE_OK", "DX9_CUBE_FRAMES_OK"])
            self.assertEqual(comp["milestones"]["optimized"], ["DX11_CUBE_CREATEWIN_OK", "DX11_CUBE_DEVICE_OK", "DX11_CUBE_FRAMES_OK"])

    def test_startup_split_pre_window_stage_deltas_and_optional_ok(self):
        log_text = "\n".join(
            [
                "[+10.000s] SPLIT_NOOP_LAUNCH ts_ms=10000",
                "[+14.250s] SPLIT_NOOP_ENTRY",
                "[+14.500s] SPLIT_NOOP_EXIT status=0 ts_ms=14500 dt_ms=4500",
                "[+15.000s] SPLIT_WIN_LAUNCH ts_ms=15000",
                "[+415.000s] SPLIT_WIN_ENTRY",
                "[+416.500s] SPLIT_WIN_CREATEWIN_OK",
                "[+416.750s] SPLIT_WIN_FIRST_MSG_OK",
                "[+417.000s] SPLIT_WIN_EXIT status=0 ts_ms=417000 dt_ms=402000",
                "[+417.100s] STARTUP_SPLIT_OK ts_ms=417100 noop_ms=4500 win_ms=402000",
            ]
        )
        rep = mod.parse_boot_log_text(log_text)
        sp = rep["startup_split"]
        self.assertTrue(sp["ok"])
        self.assertEqual(sp["noop_entry_from_launch_s"], 4.25)
        self.assertEqual(sp["win_entry_from_launch_s"], 400.0)
        self.assertEqual(sp["win_createwin_from_entry_s"], 1.5)
        self.assertEqual(sp["win_first_msg_from_createwin_s"], 0.25)
        self.assertEqual(sp["pre_window_s"], 401.5)
        self.assertEqual(sp["win_overhead_ms"], 397500)

    def test_per_tid_breakdown_and_compare(self):
        base_log = "\n".join(
            [
                "[fex-sample] tid=77 dt_ms=2000 reason=1 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x12a3f0",
                "[fex-sample] tid=77 dt_ms=500 reason=1 mod=/opt/wine/lib/wine/x86_64-unix/ntdll.so+0x100",
                "[fex-slow-sys] tid=83 ms=12000 sys=0 rip=0x1 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x7c008",
                "[fex-sample] tid=83 dt_ms=300 reason=1 mod=/opt/wine/lib/wine/x86_64-unix/win32u.so+0x42",
            ]
        )
        opt_log = "\n".join(
            [
                "[fex-sample] tid=77 dt_ms=800 reason=1 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x12a3f0",
                "[fex-slow-sys] tid=83 ms=4000 sys=0 rip=0x1 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x7c008",
            ]
        )
        base_rep = mod.parse_boot_log_text(base_log)
        opt_rep = mod.parse_boot_log_text(opt_log)

        by_tid = {r["tid"]: r for r in base_rep["per_tid_breakdown"]}
        self.assertEqual(by_tid["77"]["sample_hits"], 2)
        self.assertEqual(by_tid["77"]["sample_dt_ms"], 2500)
        self.assertEqual(by_tid["77"]["top_sample_module"], "libc.so.6")
        self.assertEqual(by_tid["77"]["slow_sys_hits"], 0)
        self.assertEqual(by_tid["83"]["slow_sys_hits"], 1)
        self.assertEqual(by_tid["83"]["slow_sys_ms"], 12000)
        self.assertEqual(by_tid["83"]["top_slow_sys_module"], "libc.so.6")
        self.assertEqual(by_tid["83"]["top_sample_module"], "win32u.so")

        md = mod.format_markdown_report(base_rep)
        self.assertIn("### Per-TID Breakdown", md)
        self.assertIn("| 83 | 1 | 300 | `win32u.so` | 1 | 12000 | `libc.so.6` |", md)

        comp = mod.compare_reports(base_rep, opt_rep)
        comp_by_tid = {r["tid"]: r for r in comp["per_tid_breakdown"]}
        self.assertEqual(comp_by_tid["77"]["sample_dt_ms_delta"], -1700)
        self.assertEqual(comp_by_tid["83"]["slow_sys_ms_delta"], -8000)
        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("### Per-TID Breakdown", comp_md)
        self.assertIn("12000ms -> 4000ms (-8000ms)", comp_md)

    def test_startup_split_substage_ms_and_compare_table(self):
        base_log = "\n".join(
            [
                "[+10.000s] SPLIT_NOOP_LAUNCH ts_ms=10000",
                "[+14.250s] SPLIT_NOOP_ENTRY",
                "[+14.500s] SPLIT_NOOP_EXIT status=0 ts_ms=14500 dt_ms=4500",
                "[+15.000s] SPLIT_WIN_LAUNCH ts_ms=15000",
                "[+415.000s] SPLIT_WIN_ENTRY",
                "[+416.500s] SPLIT_WIN_CREATEWIN_OK",
                "[+416.750s] SPLIT_WIN_FIRST_MSG_OK",
                "[+417.000s] SPLIT_WIN_EXIT status=0 ts_ms=417000 dt_ms=402000",
                "[+417.100s] STARTUP_SPLIT_OK ts_ms=417100 noop_ms=4500 win_ms=402000",
            ]
        )
        opt_log = "\n".join(
            [
                "[+10.000s] SPLIT_NOOP_LAUNCH ts_ms=10000",
                "[+12.000s] SPLIT_NOOP_ENTRY",
                "[+12.200s] SPLIT_NOOP_EXIT status=0 ts_ms=12200 dt_ms=2200",
                "[+13.000s] SPLIT_WIN_LAUNCH ts_ms=13000",
                "[+213.000s] SPLIT_WIN_ENTRY",
                "[+213.500s] SPLIT_WIN_CREATEWIN_OK",
                "[+213.600s] SPLIT_WIN_FIRST_MSG_OK",
                "[+213.800s] SPLIT_WIN_EXIT status=0 ts_ms=213800 dt_ms=200800",
                "[+213.900s] STARTUP_SPLIT_OK ts_ms=213900 noop_ms=2200 win_ms=200800",
            ]
        )
        base_rep = mod.parse_boot_log_text(base_log)
        opt_rep = mod.parse_boot_log_text(opt_log)
        b_sp = base_rep["startup_split"]
        self.assertEqual(b_sp["split_noop_entry_ms"], 4250)
        self.assertEqual(b_sp["split_win_pre_entry_ms"], 400000)
        self.assertEqual(b_sp["split_win_createwin_ms"], 1500)
        self.assertEqual(b_sp["split_win_first_msg_ms"], 250)

        comp = mod.compare_reports(base_rep, opt_rep)
        metrics = {m["metric"]: m for m in comp["rows"]}
        self.assertEqual(metrics["split_noop_entry_ms"]["baseline"], 4250)
        self.assertEqual(metrics["split_noop_entry_ms"]["optimized"], 2000)
        self.assertEqual(metrics["split_win_pre_entry_ms"]["baseline"], 400000)
        self.assertEqual(metrics["split_win_pre_entry_ms"]["optimized"], 200000)
        self.assertEqual(metrics["split_win_createwin_ms"]["baseline"], 1500)
        self.assertEqual(metrics["split_win_createwin_ms"]["optimized"], 500)
        self.assertEqual(metrics["split_win_first_msg_ms"]["baseline"], 250)
        self.assertEqual(metrics["split_win_first_msg_ms"]["optimized"], 100)

        md = mod.format_compare_markdown(comp)
        self.assertIn("| `split_noop_entry_ms` | 4250ms | 2000ms |", md)
        self.assertIn("| `split_win_pre_entry_ms` | 400000ms | 200000ms |", md)
        self.assertIn("| `split_win_createwin_ms` | 1500ms | 500ms |", md)
        self.assertIn("| `split_win_first_msg_ms` | 250ms | 100ms |", md)

    def test_sample_syscall_dense_windows(self):
        log_text = "\n".join(
            [
                "Round 1: [APP] [fex-sample] tid=83 dt_ms=2695 steps=8448 cont=4421 sys_cnt=4027 reason=1 sys=14 rip=0xffffffe91006 prev=0xfffffff16ab4 rsp=0x7ffffe0fea40 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x7c006",
                "Round 1: [APP] [fex-sample] tid=83 dt_ms=3617 steps=8960 cont=4421 sys_cnt=4539 reason=1 sys=14 rip=0xffffffe91006 prev=0xfffffff16ab4 rsp=0x7ffffe0fea40 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x7c006",
                "Round 1: [APP] [fex-sample] tid=83 dt_ms=2045 steps=9216 cont=4421 sys_cnt=4795 reason=1 sys=20 rip=0xfffffff16ab2 prev=0xffffffe91008 rsp=0x7ffffe0fe8e8 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x101ab2",
                "Round 1: [APP] [fex-sample] tid=83 dt_ms=2959 steps=9728 cont=4421 sys_cnt=5307 reason=1 sys=14 rip=0xffffffe91006 prev=0xffffffe91008 rsp=0x7ffffe0fea00 mod=/usr/lib/x86_64-linux-gnu/libc.so.6+0x7c006",
            ]
        )
        rep = mod.parse_boot_log_text(log_text)
        windows = rep["sample"]["syscall_dense_windows"]
        self.assertEqual(len(windows), 3)
        self.assertEqual(windows[0]["tid"], "83")
        self.assertEqual(windows[0]["sys_delta"], 512)
        self.assertEqual(windows[0]["steps_delta"], 512)
        self.assertEqual(windows[0]["sys_ratio"], 1.0)
        self.assertEqual(windows[0]["ms_per_sys"], 7.06)
        self.assertEqual(windows[0]["name"], "rt_sigprocmask")
        summary = rep["sample"]["syscall_dense_summary"]
        self.assertEqual(summary["window_count"], 3)
        self.assertEqual(summary["total_sys_delta"], 1280)
        self.assertEqual(summary["total_steps_delta"], 1280)
        self.assertEqual(summary["total_dt_ms"], 8621)
        self.assertEqual(summary["avg_ms_per_sys"], 6.74)
        md = mod.format_markdown_report(rep)
        self.assertIn("### `[fex-sample]` Syscall-Dense Windows", md)
        self.assertIn("| 83 | 14 | rt_sigprocmask | `libc.so.6` | 3617 | 512/512 | 7.06 |", md)

    def test_hydrate_debug_summary_and_markdown(self):
        hd = {
            "sharedBufferBytes": 0,
            "rowCount": 0,
            "deltaCount": 0,
            "modCount": 372,
            "skipReason": "compiled_only_no_shared_buffer",
        }
        rep = mod.parse_summary_json_data(
            {
                "mode": "accept",
                "profile": "startup-split",
                "ok": True,
                "rounds": [{"round": 1, "app_exit": 0}],
                "codeCacheSummary": {"hits": 46, "misses": 6354, "stores": 0, "entries": 372, "hydrateDebug": hd},
            }
        )
        self.assertEqual(rep["hydrate_debug"], hd)
        md = mod.format_markdown_report(rep)
        self.assertIn("hydrateDebug: sharedBufferBytes=`0`, rowCount=`0`, deltaCount=`0`, modCount=`372`, skipReason=`compiled_only_no_shared_buffer`", md)

    def test_wow64_probe_all_6_modes_summary_and_compare_markdown(self):
        base = mod.parse_summary_json_data(
            {
                "mode": "accept",
                "profile": "wow64-probe",
                "wow64_mode": "d3d9-draw",
                "ok": False,
                "rounds": [{"round": 1, "app_exit": 1, "markers": ["WOW64_D3D9_DRAW_FAIL=pixel"]}],
                "wow64_probe": {
                    "mode": "d3d9-draw",
                    "probe_ok": False,
                    "d3d9_draw_ok": False,
                    "fail_markers": ["WOW64_D3D9_DRAW_FAIL=pixel"],
                },
            }
        )
        opt = mod.parse_summary_json_data(
            {
                "mode": "accept",
                "profile": "wow64-probe",
                "wow64_mode": "d3d11-draw",
                "ok": True,
                "rounds": [{"round": 1, "app_exit": 0, "markers": ["WOW64_D3D11_DRAW_OK"]}],
                "wow64_probe": {
                    "mode": "d3d11-draw",
                    "probe_ok": True,
                    "d3d11_draw_ok": True,
                    "fail_markers": [],
                },
            }
        )
        self.assertEqual(base["wow64_probe"]["mode"], "d3d9-draw")
        self.assertEqual(opt["wow64_probe"]["mode"], "d3d11-draw")
        self.assertTrue(opt["wow64_probe"]["d3d11_draw_ok"])
        opt_md = mod.format_markdown_report(opt)
        self.assertIn("mode: `d3d11-draw`, probe_ok: `True`", opt_md)
        comp = mod.compare_reports(base, opt)
        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("mode=d3d9-draw, probe_ok=False", comp_md)
        self.assertIn("mode=d3d11-draw, probe_ok=True", comp_md)

    def test_fex_sigmask_parsing_and_compare_markdown(self):
        base = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[fex-sigmask] lazy_skipped=100 strict_applied=40 lazy_applied=10 flushes=5 uncovered_bits=0x10",
                    "[fex-sigmask] lazy_skipped=50 strict_applied=10 lazy_applied=5 flushes=2 uncovered_bits=0x200",
                ]
            )
        )
        opt = mod.parse_boot_log_text(
            "[fex-sigmask] lazy_skipped=450 strict_applied=30 lazy_applied=20 flushes=8 uncovered_bits=0x4"
        )
        self.assertEqual(base["sigmask"]["processes"], 2)
        self.assertEqual(base["sigmask"]["lazy_skipped"], 150)
        self.assertEqual(base["sigmask"]["strict_applied"], 50)
        self.assertEqual(base["sigmask"]["lazy_applied"], 15)
        self.assertEqual(base["sigmask"]["flushes"], 7)
        self.assertEqual(base["sigmask"]["uncovered_bits"], "0x210")
        self.assertAlmostEqual(base["sigmask"]["skip_rate_pct"], 69.77)

        md = mod.format_markdown_report(base)
        self.assertIn("### `[fex-sigmask]` Signal Mask Cache", md)
        self.assertIn("processes=`2`, lazy_skipped=`150`", md)
        self.assertIn("uncovered_bits=`0x210`", md)

        comp = mod.compare_reports(base, opt)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["sigmask_lazy_skipped"]["delta"], 300)
        self.assertEqual(rows["sigmask_flushes"]["delta"], 1)
        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("- sigmask: `lazy_skipped=150, strict_applied=50", comp_md)
        self.assertIn("`lazy_skipped=450, strict_applied=30", comp_md)

    def test_watchdog_proc_extraction_and_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[WATCHDOG-PROC t=42s] pid=105 ppid=83 comm=wow64_probe.exe state=S stime=17",
                    "[WATCHDOG-PROC t=42s] pid=91 ppid=1 comm=rpcss.exe state=S stime=3",
                ]
            )
        )
        self.assertEqual(len(rep["watchdog_procs"]), 2)
        self.assertEqual(
            rep["watchdog_procs"][0],
            {"t_s": 42, "pid": 105, "ppid": 83, "comm": "wow64_probe.exe", "state": "S", "stime": 17},
        )
        self.assertEqual(rep["watchdog_procs"][1]["comm"], "rpcss.exe")
        md = mod.format_markdown_report(rep)
        self.assertIn("### `[WATCHDOG-PROC]` Stall Live Processes (2)", md)
        self.assertIn("| 42 | 105 | 83 | `wow64_probe.exe` | `S` | 17 |", md)
        self.assertIn("| 42 | 91 | 1 | `rpcss.exe` | `S` | 3 |", md)

    def test_wine_diag_and_split_win_user32_loaded_ok(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                    "[+ 11.200s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 11.450s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\user32.dll\" at 7BC10000",
                    "[+ 11.500s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 12.000s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\d3d9.dll\" at 7A000000",
                    "[+ 12.100s] [APP] 0084:trace:vulkan:wine_vk_init_once init",
                    "[+ 12.200s] [APP] 0084:err:d3d:wined3d_adapter_gl_init Failed to init",
                    "[+ 12.300s] [APP] 0084:trace:seh:dispatch_exception code=c0000005",
                    "[+ 12.400s] [APP] WOW64_D3D9_FAIL=create_device",
                    "[+ 12.500s] [APP] SPLIT_WIN_CREATEWIN_OK",
                    "[+ 12.600s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                    "[+ 12.700s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=12700 dt_ms=2700",
                ]
            )
        )
        sp = rep["startup_split"]
        self.assertTrue(sp["win_user32_loaded"])
        self.assertAlmostEqual(sp["win_user32_loaded_from_entry_s"], 0.3)
        self.assertEqual(sp["split_win_user32_loaded_ms"], 300)

        wd = rep["wine_diag"]
        self.assertEqual(wd["loaded_dlls"], ["user32.dll", "d3d9.dll"])
        self.assertEqual(wd["loaded_dll_count"], 2)
        self.assertEqual(wd["error_count"], 1)
        self.assertEqual(wd["seh_count"], 1)
        self.assertEqual(wd["vulkan_count"], 1)
        self.assertEqual(wd["fail_markers"], ["WOW64_D3D9_FAIL=create_device"])
        self.assertIn("err:d3d:wined3d_adapter_gl_init", wd["first_error"])
        self.assertIn("trace:seh:dispatch_exception", wd["last_trace"])

        md = mod.format_markdown_report(rep)
        self.assertIn("entry->user32=`0.3`", md)
        self.assertIn("### Wine / `[APP]` Diagnostics", md)
        self.assertIn("loaded_dlls (2): `user32.dll, d3d9.dll`", md)
        self.assertIn("fail_markers: `WOW64_D3D9_FAIL=create_device`", md)

    def test_d3d11_minigame_wow64_stages_and_startup_split_user32_compare(self):
        base_log = "\n".join(
            [
                "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                "[+ 12.000s] [APP] SPLIT_WIN_ENTRY",
                "[+ 13.500s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                "[+ 14.000s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+ 14.250s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                "[+ 14.500s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=14500 dt_ms=4500",
                "[+ 15.000s] [APP] WOW64_D3D9_STAGE=loadlib",
                "[+ 15.200s] [APP] WOW64_D3D11_STAGE=createdev",
                "[+ 16.000s] [APP] MINIGAME_READY_OK",
                "[+ 16.400s] [APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                "[+ 16.900s] [APP] MINIGAME_EXIT_OK",
            ]
        )
        opt_log = "\n".join(
            [
                "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                "[+ 11.500s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                "[+ 11.800s] [APP] SPLIT_WIN_CREATEWIN_OK",
                "[+ 11.900s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                "[+ 12.000s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=12000 dt_ms=2000",
            ]
        )
        b_rep = mod.parse_boot_log_text(base_log)
        o_rep = mod.parse_boot_log_text(opt_log)

        mg = b_rep["d3d11_minigame"]
        self.assertTrue(mg["ok"])
        self.assertTrue(mg["ready_ok"])
        self.assertTrue(mg["input_changed_frame_ok"])
        self.assertTrue(mg["exit_ok"])
        self.assertAlmostEqual(mg["ready_to_input_changed_s"], 0.4)
        self.assertAlmostEqual(mg["ready_to_exit_s"], 0.9)

        wp = b_rep["wow64_probe"]
        self.assertEqual(wp["stages"], ["WOW64_D3D9_STAGE=loadlib", "WOW64_D3D11_STAGE=createdev"])

        self.assertAlmostEqual(b_rep["startup_split"]["win_createwin_from_user32_s"], 0.5)
        self.assertAlmostEqual(o_rep["startup_split"]["win_createwin_from_user32_s"], 0.3)

        b_md = mod.format_markdown_report(b_rep)
        self.assertIn("### D3D11 Minigame Telemetry", b_md)
        self.assertIn("ready->input_changed=`0.4`, ready->exit=`0.9`", b_md)
        self.assertIn("stages: `WOW64_D3D9_STAGE=loadlib, WOW64_D3D11_STAGE=createdev`", b_md)

        comp = mod.compare_reports(b_rep, o_rep)
        cmp_md = mod.format_compare_markdown(comp)
        self.assertIn(
            "startup_split_phases_s: `launch->entry=2.0, entry->user32=1.5, user32->createwin=0.5, createwin->first_msg=0.25` -> "
            "`launch->entry=1.0, entry->user32=0.5, user32->createwin=0.3, createwin->first_msg=0.1`",
            cmp_md,
        )

    def test_app_phase_intervals_top10_user32_scope_and_markdown(self):
        lines = [
            "[+ 9.500s] [APP] SPLIT_NOOP_LAUNCH ts_ms=9500",
            "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
            "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
            "[+ 11.100s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\gdi32.dll\" at 7B000000",
            "[+ 11.150s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\advapi32.dll\" at 7B100000",
            "[+ 11.180s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\rpcrt4.dll\" at 7B200000",
            "[+ 11.200s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\sechost.dll\" at 7B300000",
            "[+ 11.220s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\ole32.dll\" at 7B400000",
            "[+ 11.250s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\imm32.dll\" at 7B500000",
            "[+ 11.550s] [APP] 0084:trace:font:init_fontconfig init",
            "[+ 12.250s] [APP] 0084:trace:font:load_system_fonts done",
            "[+ 12.400s] [APP] 0084:trace:x11drv:process_attach init",
            "[+ 13.600s] [APP] 0084:trace:x11drv:x11drv_init_thread_data display",
            "[+ 13.800s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\user32.dll\" at 7BC10000",
            "[+ 13.850s] [APP] SPLIT_WIN_USER32_LOADED_OK",
            "[+ 20.000s] [APP] 0084:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\syswow64\\\\d3d11.dll\" at 7A000000",
            "[+ 20.100s] [APP] SPLIT_WIN_CREATEWIN_OK",
        ]
        rep = mod.parse_boot_log_text("\n".join(lines))
        api = rep["app_phase_intervals"]
        self.assertIsNotNone(api)
        self.assertEqual(api["scope"], "user32_load")
        self.assertEqual(api["event_count"], 13)
        self.assertEqual(api["interval_count"], 12)
        self.assertEqual(api["total_dt_ms"], 2850)
        self.assertEqual(len(api["top10"]), 10)
        self.assertEqual(api["top10"][0]["dt_ms"], 1200)
        self.assertEqual(api["top10"][0]["from_event"], "x11drv:process_attach")
        self.assertEqual(api["top10"][0]["to_event"], "x11drv:x11drv_init_thread_data")
        self.assertEqual(api["top10"][1]["dt_ms"], 700)
        self.assertEqual(api["top10"][1]["from_event"], "font:init_fontconfig")
        self.assertEqual(api["top10"][1]["to_event"], "font:load_system_fonts")
        # Ensure post-user32 d3d11.dll / SPLIT_WIN_CREATEWIN_OK interval (6150ms) is excluded
        self.assertTrue(all(iv["to_event"] != "loaddll:d3d11.dll" for iv in api["top10"]))

        md = mod.format_markdown_report(rep)
        self.assertIn("### `[APP]` Phase Intervals (user32_load, top 10 of 12, total `2850ms`)", md)
        self.assertIn("| 1 | 1200 | 1.2 | 12.4 | 13.6 | `x11drv:process_attach` -> `x11drv:x11drv_init_thread_data` |", md)

    def test_wine_font_init_stats_and_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 11.100s] [APP] 0084:trace:font:init_fontconfig init",
                    '[+ 11.200s] [APP] 0084:trace:font:unix_face_create Testing font file "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"',
                    '[+ 11.250s] [APP] 0084:trace:font:unix_face_create Testing font file "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"',
                    '[+ 11.300s] [APP] 0084:trace:font:unix_face_create Testing font file "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"',
                    '[+ 11.350s] [APP] 0084:trace:font:add_unix_face added "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"',
                    "[+ 11.400s] [APP] 0084:trace:font:ft_face_get_glyph_metrics glyph 65",
                    "[+ 11.450s] [APP] 0084:trace:font:ft_face_get_glyph_metrics glyph 66",
                ]
            )
        )
        fs = rep["wine_diag"]["font_stats"]
        self.assertIsNotNone(fs)
        self.assertEqual(fs["trace_font_lines"], 7)
        self.assertEqual(fs["unix_face_create_total"], 3)
        self.assertEqual(fs["unix_face_create_unique"], 2)
        self.assertEqual(fs["add_unix_face_count"], 1)
        self.assertEqual(fs["glyph_metrics_count"], 2)
        self.assertEqual(
            fs["top_font_dirs"],
            [
                {"dir": "/usr/share/fonts/truetype/dejavu", "count": 3},
                {"dir": "/usr/share/fonts/truetype/liberation", "count": 1},
            ],
        )

        md = mod.format_markdown_report(rep)
        self.assertIn("#### Wine Font Init Stats", md)
        self.assertIn(
            "trace_font_lines=`7`, unix_face_create_total=`3`, unix_face_create_unique=`2`, add_unix_face_count=`1`, glyph_metrics_count=`2`",
            md,
        )
        self.assertIn("| `/usr/share/fonts/truetype/dejavu` | 3 |", md)
        self.assertIn("| `/usr/share/fonts/truetype/liberation` | 1 |", md)

    def test_minigame_frame_state_input_delta_pixel_change_and_minigame_ok(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 15.900s] [APP] DXVK_RUNNER_START profile=d3d11-minigame marker=MINIGAME_FRAME_STATE=ignored",
                    "[+ 16.000s] [APP] MINIGAME_READY_OK",
                    "[+ 16.010s] [APP] MINIGAME_FRAME_STATE=px:-0.35,py:-0.55,score:0",
                    "[+ 16.400s] [APP] MINIGAME_FRAME_STATE=px:-0.23,py:-0.55,score:0",
                    "[+ 16.401s] [APP] MINIGAME_INPUT_DELTA=dx:0.12,dy:0.00,dscore:0",
                    "[+ 16.402s] [APP] MINIGAME_PIXEL_CHANGE=1",
                    "[+ 16.403s] [APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                    "[+ 16.900s] [APP] MINIGAME_OK",
                    "[+ 16.901s] [APP] MINIGAME_EXIT_OK",
                ]
            )
        )
        mg = rep["minigame"]
        self.assertIsNotNone(mg)
        self.assertEqual(mg, rep["d3d11_minigame"])
        self.assertTrue(mg["ok"])
        self.assertTrue(mg["minigame_ok"])
        self.assertEqual(mg["frame_states"], ["px:-0.35,py:-0.55,score:0", "px:-0.23,py:-0.55,score:0"])
        self.assertEqual(mg["distinct_frame_states"], 2)
        self.assertEqual(mg["input_deltas"], ["dx:0.12,dy:0.00,dscore:0"])
        self.assertEqual(mg["pixel_changes"], [1])
        self.assertTrue(mg["pixel_change"])

        md = mod.format_markdown_report(rep)
        self.assertIn("### D3D11 Minigame Telemetry", md)
        self.assertIn("minigame_ok: `True`", md)
        self.assertIn("frame_states (2 distinct): `px:-0.35,py:-0.55,score:0, px:-0.23,py:-0.55,score:0`", md)
        self.assertIn("input_deltas: `dx:0.12,dy:0.00,dscore:0`", md)
        self.assertIn("pixel_change: `True` (samples: `1`)", md)

    def test_startup_split_phase_breakdown_includes_pe_win_user32_load(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                    "[+ 10.500s] [fex-sample] tid=10 hits=3 dt_ms=300 mod=ntdll.dll",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 11.500s] [fex-sample] tid=10 hits=12 dt_ms=1400 mod=user32.dll",
                    "[+ 11.700s] [fex-slow-sys] tid=10 sys=202 ms=950 mod=win32u.dll",
                    "[+ 12.200s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 12.400s] [fex-sample] tid=10 hits=4 dt_ms=450 mod=gdi32.dll",
                    "[+ 12.500s] [fex-slow-sys] tid=10 sys=47 ms=320 mod=user32.dll",
                    "[+ 12.800s] [APP] SPLIT_WIN_CREATEWIN_OK",
                    "[+ 13.000s] [fex-sample] tid=10 hits=2 dt_ms=200 mod=win32u.dll",
                    "[+ 13.200s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=13200 dt_ms=3200",
                ]
            )
        )
        pb = rep["startup_split"]["phase_breakdown"]
        self.assertEqual(pb["pe_win_pre_createwin"]["sample"]["dt_ms"], 300)
        self.assertEqual(pb["pe_win_user32_load"]["sample"]["dt_ms"], 1400)
        self.assertEqual(pb["pe_win_user32_load"]["slow_sys"]["total_ms"], 950)
        self.assertEqual(pb["pe_win_user32_load"]["slow_sys"]["by_sys"]["202"], 950)
        self.assertEqual(pb["pe_win_post_user32"]["sample"]["dt_ms"], 450)
        self.assertEqual(pb["pe_win_post_user32"]["slow_sys"]["total_ms"], 320)
        self.assertEqual(pb["pe_win_post_createwin"]["sample"]["dt_ms"], 200)

        md = mod.format_markdown_report(rep)
        self.assertIn("| `pe_win_user32_load` | 1 / 1400ms | 1 / 950ms |", md)
        self.assertIn("| `pe_win_window_create` | 1 / 450ms | 1 / 320ms |", md)

    def test_startup_split_post_round_explorer_dump_tid_fallback(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 5.000s] DXVK_EXPLORER_PID=42",
                    "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 12.000s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 12.500s] [APP] SPLIT_WIN_CREATEWIN_OK",
                    "[+ 12.800s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=12800 dt_ms=2800",
                    "[+ 13.000s] [EXPLORER] [fex-sample] tid=42 hits=1 dt_ms=600 mod=explorer.exe",
                    "[+ 13.001s] [EXPLORER] [fex-slow-sys] tid=42 sys=14 ms=250 mod=libwine.so.1",
                    "[+ 13.002s] [EXPLORER] [fex-sample] tid=105 hits=1 dt_ms=1500 mod=user32.dll",
                    "[+ 13.003s] [EXPLORER] [fex-slow-sys] tid=105 sys=202 ms=800 mod=win32u.dll",
                ]
            )
        )
        sp = rep["startup_split"]
        pb = sp["phase_breakdown"]
        self.assertEqual(pb["explorer"]["sample"]["dt_ms"], 600)
        self.assertEqual(pb["explorer"]["slow_sys"]["total_ms"], 250)
        self.assertEqual(pb["pe_win_pre_createwin"]["sample"]["dt_ms"], 1500)
        self.assertEqual(pb["pe_win_pre_createwin"]["slow_sys"]["total_ms"], 800)

        tb = sp["tid_breakdown"]
        self.assertEqual(tb["explorer_pid"], "42")
        self.assertEqual(tb["attribution_source"], "tid_fallback")
        self.assertEqual(tb["explorer"]["tids"], ["42"])
        self.assertEqual(tb["explorer"]["sample_dt_ms"], 600)
        self.assertEqual(tb["child"]["tids"], ["105"])
        self.assertEqual(tb["child"]["sample_dt_ms"], 1500)
        self.assertEqual(tb["child"]["slow_sys_ms"], 800)

        md = mod.format_markdown_report(rep)
        self.assertIn("tid_breakdown (source=`tid_fallback`, explorer_pid=`42`)", md)
        self.assertIn("explorer=`1 hits/600ms sample, 1 cnt/250ms slow_sys`", md)
        self.assertIn("child=`1 hits/1500ms sample, 1 cnt/800ms slow_sys`", md)

    def test_minigame_pixel_readback_and_wow64_stage_timings_table(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [APP] WOW64_D3D9_STAGE=loadlib dt_ms=120",
                    "[+ 10.500s] [APP] WOW64_D3D9_STAGE=create9 dt_ms=620",
                    "[+ 11.000s] [APP] WOW64_D3D11_STAGE=createdev dt_ms=980",
                    "[+ 12.000s] [APP] MINIGAME_READY_OK",
                    "[+ 12.100s] [APP] MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff20d060,changed:0",
                    "[+ 12.400s] [APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                    "[+ 12.401s] [APP] MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff20d060,changed:1",
                ]
            )
        )
        rbs = rep["minigame"]["pixel_readbacks"]
        self.assertEqual(len(rbs), 2)
        self.assertEqual(rbs[0], {"raw": "bg:0xff102040,player:0xff20d060,changed:0", "bg": "0xff102040", "player": "0xff20d060", "changed": 0})
        self.assertEqual(rbs[1]["changed"], 1)

        ws = rep["wow64_stages"]
        self.assertEqual(len(ws), 3)
        self.assertEqual(ws[0], {"api": "d3d9", "marker": "WOW64_D3D9_STAGE", "stage": "loadlib", "dt_ms": 120, "delta_ms": 120, "ts_s": 10.0})
        self.assertEqual(ws[1]["dt_ms"], 620)
        self.assertEqual(ws[1]["delta_ms"], 500)
        self.assertEqual(ws[2], {"api": "d3d11", "marker": "WOW64_D3D11_STAGE", "stage": "createdev", "dt_ms": 980, "delta_ms": 980, "ts_s": 11.0})

        md = mod.format_markdown_report(rep)
        self.assertIn("### WoW64 D3D Stage Timings", md)
        self.assertIn("| `d3d9` | `loadlib` | 120 | 120 | 10.0 |", md)
        self.assertIn("| `d3d11` | `createdev` | 980 | 980 | 11.0 |", md)
        self.assertIn("pixel_readbacks: `bg:0xff102040,player:0xff20d060,changed:0, bg:0xff102040,player:0xff20d060,changed:1`", md)

    def test_xwayland_fatal_errors_and_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 5.000s] (EE) Caught signal 11 (Segmentation fault). Server aborting",
                    "[+ 5.001s] (EE) Fatal server error:",
                    "[+ 5.002s] X connection to :0 broken (explicit kill or server shutdown).",
                ]
            )
        )
        self.assertEqual(len(rep["xwayland_errors"]), 3)
        self.assertIn("Segmentation fault", rep["xwayland_errors"][0])
        self.assertIn("Fatal server error", rep["xwayland_errors"][1])
        self.assertIn("X connection to :0 broken", rep["xwayland_errors"][2])

        md = mod.format_markdown_report(rep)
        self.assertIn("### Xwayland Fatal Errors (3)", md)
        self.assertIn("Segmentation fault", md)
        self.assertIn("X connection to :0 broken", md)

    def test_canvas_live_samples_and_readback_all_zero_flag(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    '[+ 12.000s] [APP] MINIGAME_READY_OK',
                    '[+ 12.050s] [APP] MINIGAME_PIXEL_READBACK=bg:0x00000000,player:0x00000000,changed:0',
                    '[+ 12.100s] DXVK_CANVAS_LIVE phase=ready round=1: {"w":640,"h":480,"nonZero":0,"uniq":1,"presents":3,"gs":"present"}',
                    '[+ 12.500s] DXVK_CANVAS_LIVE phase=input_changed round=1: {"w":640,"h":480,"nonZero":1200,"uniq":4,"presents":4,"gs":"present"}',
                ]
            )
        )
        self.assertTrue(rep["minigame"]["readback_all_zero"])
        cls = rep["canvas_live_samples"]
        self.assertEqual(len(cls), 2)
        self.assertEqual(cls[0]["phase"], "ready")
        self.assertEqual(cls[0]["round"], 1)
        self.assertEqual(cls[0]["w"], 640)
        self.assertEqual(cls[0]["nonZero"], 0)
        self.assertEqual(cls[1]["phase"], "input_changed")
        self.assertEqual(cls[1]["nonZero"], 1200)

        md = mod.format_markdown_report(rep)
        self.assertIn("WARNING: `MINIGAME_PIXEL_READBACK all-zero (bg=0x00000000, player=0x00000000)`", md)
        self.assertIn("### Live Canvas Samples", md)
        self.assertIn("| 1 | `ready` | 640x480 | 0 | 1 | 3 | `present` |", md)
        self.assertIn("| 1 | `input_changed` | 640x480 | 1200 | 4 | 4 | `present` |", md)

    def test_launcher_overhead_start_and_conhost_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [TID] pid=75 comm=start.exe stime=5",
                    "[WATCHDOG-PROC t=40s] pid=75 ppid=1 comm=start.exe state=S stime=330",
                    "[WATCHDOG-PROC t=42s] pid=82 ppid=75 comm=conhost.exe state=S stime=140",
                    "[+ 50.500s] [TID] pid=82 comm=conhost.exe stime=185",
                ]
            )
        )
        lo = rep["launcher_overhead"]
        self.assertIsNotNone(lo)
        self.assertEqual(lo["total_max_stime"], 515)
        self.assertAlmostEqual(lo["max_elapsed_s"], 30.0)
        self.assertEqual(lo["start.exe"]["pids"], [75])
        self.assertEqual(lo["start.exe"]["max_stime"], 330)
        self.assertAlmostEqual(lo["start.exe"]["elapsed_s"], 30.0)
        self.assertEqual(lo["conhost.exe"]["pids"], [82])
        self.assertEqual(lo["conhost.exe"]["max_stime"], 185)
        self.assertAlmostEqual(lo["conhost.exe"]["elapsed_s"], 8.5)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Launcher Overhead (start.exe / conhost.exe)", md)
        self.assertIn("| `start.exe` | `75` | 2 | 330 | 30.0 | 10.0 | 40.0 |", md)
        self.assertIn("| `conhost.exe` | `82` | 2 | 185 | 8.5 | 42.0 | 50.5 |", md)

    def test_gpu_errors_and_minigame_stages_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [fex-gpu-error] Texture usage missing COPY_SRC",
                    "[+ 10.100s] [fex-gpu-service] uncapturederror: copyTextureToBuffer validation error",
                    "[+ 10.200s] [fex-gpu-error] Texture usage missing COPY_SRC",
                    "[+ 11.000s] [APP] MINIGAME_STAGE=createwin",
                    "[+ 11.250s] [APP] MINIGAME_STAGE=device",
                    "[+ 11.750s] [APP] MINIGAME_STAGE=warmup_present",
                ]
            )
        )
        ge = rep["gpu_errors"]
        self.assertIsNotNone(ge)
        self.assertEqual(ge["total_count"], 3)
        self.assertEqual(ge["unique_count"], 2)
        self.assertEqual(ge["errors"][0], {"message": "Texture usage missing COPY_SRC", "count": 2})

        stages = rep["minigame"]["stages"]
        self.assertEqual(len(stages), 3)
        self.assertEqual(stages[0]["stage"], "createwin")
        self.assertIsNone(stages[0]["delta_ms"])
        self.assertEqual(stages[1]["delta_ms"], 250)
        self.assertEqual(stages[2]["delta_ms"], 500)

        md = mod.format_markdown_report(rep)
        self.assertIn("### GPU Errors (total=3, unique=2)", md)
        self.assertIn("| 2 | `Texture usage missing COPY_SRC` |", md)
        self.assertIn("#### D3D11 Minigame Stage Timings", md)
        self.assertIn("| `device` | - | 250 | 11.25 |", md)
        self.assertIn("| `warmup_present` | - | 500 | 11.75 |", md)

    def test_code_cache_rehydration_gpu_error_live_and_minigame_frame_diff(self):
        cc_stats = [
            {
                "workerId": "w1",
                "round": 1,
                "hits": 200,
                "misses": 1800,
                "rehydrateAttempts": 2,
                "rehydrateHits": 1,
                "lazyMaterializations": 50,
                "lazyMaterializeMs": 120.5,
                "sharedModuleHits": 15,
            },
            {
                "workerId": "w2",
                "round": 1,
                "hits": 4000,
                "misses": 500,
                "rehydrateAttempts": 1,
                "rehydrateHits": 1,
                "lazyMaterializations": 10,
                "lazyMaterializeMs": 20.0,
                "sharedModuleHits": 300,
            },
        ]
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    f"[+ 8.000s] CODE_CACHE_STATS: {json.dumps(cc_stats)}",
                    "[+ 9.000s] GPU_ERROR_LIVE: webgpu validation error on copyTextureToBuffer",
                    '[+ 10.000s] ACCEPTANCE_SUMMARY: {"minigame_frame_diff": {"ok": true, "differingPixels": 320, "readyNonZero": 400, "inputChangedNonZero": 450}}',
                ]
            )
        )
        reh = rep["code_cache_rehydration"]
        self.assertEqual(reh["process_count"], 2)
        self.assertEqual(reh["rehydrateAttempts"], 3)
        self.assertEqual(reh["rehydrateHits"], 2)
        self.assertEqual(reh["lazyMaterializations"], 60)
        self.assertAlmostEqual(reh["lazyMaterializeMs"], 140.5)
        self.assertEqual(reh["sharedModuleHits"], 315)
        self.assertEqual(reh["low_hit_rate_count"], 1)
        self.assertEqual(reh["flagged_processes"][0]["worker"], "w1")

        self.assertEqual(rep["gpu_errors"]["total_count"], 1)
        self.assertEqual(rep["gpu_errors"]["errors"][0]["message"], "webgpu validation error on copyTextureToBuffer")
        self.assertEqual(rep["minigame"]["frame_diff"]["differingPixels"], 320)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Code Cache Rehydration", md)
        self.assertIn("| `w1` | 200 | 1800 | 0.1 | 2 | 1 | 50 | 120.5 | 15 | LOW_HIT_RATE |", md)
        self.assertIn("frame_diff: ok=`True`, differingPixels=`320`, readyNonZero=`400`, inputChangedNonZero=`450`", md)
        self.assertIn("webgpu validation error on copyTextureToBuffer", md)

    def test_gpu_trace_summary_and_src_zero_warning_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [fex-gpu-trace] clearColor img=7",
                    "[+ 10.001s] [fex-gpu-trace] beginRenderPass rp=1",
                    "[+ 10.002s] [fex-gpu-trace] draw vtx=6",
                    "[+ 10.003s] [fex-gpu-trace] copyImageToBuffer src=7",
                    "[+ 10.004s] [fex-gpu-trace] present sc=1 slot=0 scImg=7 dirty=false src=0",
                    "[+ 10.005s] [fex-gpu-trace] present sc=1 slot=1 scImg=8 dirty=true src=8",
                ]
            )
        )
        gts = rep["gpu_trace_summary"]
        self.assertIsNotNone(gts)
        self.assertEqual(gts["total_entries"], 6)
        self.assertEqual(gts["presents"], 2)
        self.assertEqual(gts["src_zero_presents"], 1)
        self.assertEqual(gts["dirty_false_presents"], 1)
        self.assertEqual(gts["begin_render_pass"], 1)
        self.assertEqual(gts["draws"], 1)
        self.assertEqual(gts["copy_image_to_buffer"], 1)
        self.assertEqual(gts["clear_color"], 1)
        self.assertEqual(gts["warning"], "WARNING: VK_QUEUE_PRESENT with src=0 (count=1)")

        md = mod.format_markdown_report(rep)
        self.assertIn("### GPU Trace Summary", md)
        self.assertIn("presents=`2`, src_zero_presents=`1`, dirty_false_presents=`1`", md)
        self.assertIn("WARNING: VK_QUEUE_PRESENT with src=0 (count=1)", md)

    def test_gpu_trace_live_acceptance_table_minigame_diff_and_gpu_backend(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] GPU_STATUS: gpu=webgpu:swiftshader+WebKit WebGL shader=naga presents=4 (640x480)",
                    "[+ 10.100s] GPU_TRACE_LIVE: draw vtx=6",
                    "[+ 10.200s] GPU_TRACE_LIVE: present sc=1 slot=0 scImg=7 dirty=true src=7",
                    "[+ 12.000s] ACCEPTANCE_TABLE: profile=d3d11-minigame ok=true minigame_diff=480 gpu_errors=0",
                ]
            )
        )
        self.assertEqual(rep["gpu_backend"], "webgpu:swiftshader+WebKit WebGL")
        self.assertEqual(rep["gpu_trace_summary"]["total_entries"], 2)
        self.assertEqual(rep["gpu_trace_summary"]["draws"], 1)
        self.assertEqual(rep["gpu_trace_summary"]["presents"], 1)
        self.assertEqual(rep["minigame"]["frame_diff"], {"differingPixels": 480, "ok": True})

        md = mod.format_markdown_report(rep)
        self.assertIn("- GPU Backend: `webgpu:swiftshader+WebKit WebGL`", md)
        self.assertIn("### GPU Trace Summary", md)
        self.assertIn("frame_diff: ok=`True`, differingPixels=`480`", md)

    def test_explorer_app_separation_warning_wow64_child_and_gpu_present_px(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 11.200s] [EXPLORER] [fex-sample] tid=42 hits=1 dt_ms=500 mod=explorer.exe",
                    "[+ 11.300s] [EXPLORER] [fex-slow-sys] tid=42 sys=14 ms=200 mod=libwine.so.1",
                    "[+ 12.000s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 12.500s] [APP] SPLIT_WIN_CREATEWIN_OK",
                    "[WOW64-CHILD t=30s] pid=105 tid=105 st=R comm=wow64_probe.exe stime=120 d_stime=45",
                    '[+ 13.000s] [fex-gpu-present-px] {"present": 1, "w": 640, "h": 480, "nonZero": 1200, "centerRgba": [32, 208, 96, 255]}',
                ]
            )
        )
        sp = rep["startup_split"]
        self.assertEqual(sp["phase_breakdown"]["pe_win_user32_load"]["sample"]["dt_ms"], 0)
        self.assertEqual(sp["phase_breakdown"]["explorer"]["sample"]["dt_ms"], 500)
        self.assertEqual(sp["phase_breakdown"]["explorer"]["slow_sys"]["total_ms"], 200)
        self.assertEqual(sp["app_sample_warning"], "WARNING: 0 [APP] samples collected (explorer had 1 samples)")

        self.assertEqual(
            rep["wow64_child_liveness"],
            [{"t_s": 30, "pid": 105, "tid": 105, "st": "R", "comm": "wow64_probe.exe", "stime": 120, "d_stime": 45}],
        )
        self.assertEqual(rep["gpu_present_pixel_samples"][0]["nonZero"], 1200)

        md = mod.format_markdown_report(rep)
        self.assertIn("WARNING: 0 [APP] samples collected (explorer had 1 samples)", md)
        self.assertIn("### `[WOW64-CHILD]` Liveness (1)", md)
        self.assertIn("| 30 | 105 | 105 | `R` | `wow64_probe.exe` | 120 | 45 |", md)
        self.assertIn("### GPU Present Pixel Samples (1)", md)
        self.assertIn("| 1 | 640x480 | 1200 | `[32, 208, 96, 255]` |", md)

    def test_user32_load_vs_window_create_comparison_table(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 11.200s] [APP] [fex-sample] tid=10 hits=1 dt_ms=1200 mod=fontconfig.so",
                    "[+ 11.300s] [APP] [fex-slow-sys] tid=10 sys=257 ms=700 mod=libc.so.6",
                    "[+ 11.400s] [APP] [fex-slow-sys] tid=10 sys=35 ms=300 mod=win32u.dll",
                    "[+ 12.200s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 12.400s] [APP] [fex-sample] tid=10 hits=1 dt_ms=650 mod=winex11.drv",
                    "[+ 12.500s] [APP] [fex-slow-sys] tid=10 sys=232 ms=410 mod=winex11.drv",
                    "[+ 12.800s] [APP] SPLIT_WIN_CREATEWIN_OK",
                ]
            )
        )
        uvc = rep["startup_split"]["user32_vs_window_create"]
        self.assertIsNotNone(uvc)
        u_d = uvc["pe_win_user32_load"]
        w_d = uvc["pe_win_window_create"]
        self.assertEqual(u_d["total_sample_dt_ms"], 1200)
        self.assertEqual(u_d["top_modules"][0]["module"], "fontconfig.so")
        self.assertEqual(u_d["top_slow_syscalls"][0], {"sys": "257", "name": "openat", "ms": 700})
        self.assertEqual(u_d["top_slow_syscalls"][1], {"sys": "35", "name": "nanosleep", "ms": 300})
        self.assertEqual(w_d["total_sample_dt_ms"], 650)
        self.assertEqual(w_d["top_modules"][0]["module"], "winex11.drv")
        self.assertEqual(w_d["top_slow_syscalls"][0], {"sys": "232", "name": "epoll_wait", "ms": 410})

        md = mod.format_markdown_report(rep)
        self.assertIn("#### `pe_win_user32_load` vs `pe_win_window_create`", md)
        self.assertIn("| total_sample_dt_ms | 1200ms (1 hits) | 650ms (1 hits) |", md)
        self.assertIn("sys=257(openat):700ms, sys=35(nanosleep):300ms", md)
        self.assertIn("sys=232(epoll_wait):410ms", md)

    def test_slow_sys_by_tid_sys_mod_and_black_frame_diagnosis(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=10000",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 11.200s] [APP] [fex-slow-sys] tid=10 sys=202 ms=400 rip=0x1000 mod=win32u.dll",
                    "[+ 11.300s] [APP] [fex-slow-sys] tid=10 sys=202 ms=900 rip=0x1004 mod=win32u.dll",
                    "[+ 12.000s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 12.200s] [APP] [fex-slow-sys] tid=10 sys=47 ms=350 rip=0x2000 mod=user32.dll",
                    "[+ 12.500s] [APP] SPLIT_WIN_CREATEWIN_OK",
                    "[+ 12.600s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                    "[+ 12.700s] [APP] [fex-slow-sys] tid=10 sys=7 ms=150 rip=0x3000 mod=winex11.drv",
                    "[+ 13.000s] GPU_STATUS: gpu=webgpu:swiftshader+WebKit WebGL shader=naga presents=3 (640x480)",
                    "[+ 13.100s] [fex-gpu-trace] present sc=1 slot=0 scImg=7 dirty=false src=0",
                    '[+ 13.200s] [fex-gpu-present-px] {"present": 1, "w": 640, "h": 480, "nonZero": 0, "centerRgba": [0, 0, 0, 255]}',
                    '[+ 13.300s] ACCEPTANCE_SUMMARY: {"canvas_non_zero": 0}',
                ]
            )
        )
        by_tsm = rep["slow_sys"]["by_tid_sys_mod"]
        self.assertEqual(len(by_tsm), 3)
        self.assertEqual(by_tsm[0], {
            "tid": "10", "sys": "202", "sys_name": "futex", "module": "win32u.dll",
            "stage": "pe_win_user32_load", "count": 2, "total_ms": 1300, "max_ms": 900,
        })
        self.assertEqual(by_tsm[1]["stage"], "pe_win_window_create")
        self.assertEqual(by_tsm[2]["stage"], "post_msg")

        bfd = rep["black_frame_diagnosis"]
        self.assertIsNotNone(bfd)
        self.assertTrue(bfd["is_black_frame"])
        self.assertEqual(bfd["canvas_non_zero"], 0)
        self.assertEqual(bfd["src_zero_presents"], 1)
        self.assertIn("vk_queue_present_src_zero=1", bfd["causes"])

        md = mod.format_markdown_report(rep)
        self.assertIn("### `[fex-slow-sys]` By `(tid, sys_name, mod)`", md)
        self.assertIn("| 10 | `futex` | `win32u.dll` | `pe_win_user32_load` | 2 | 1300 | 900 |", md)
        self.assertIn("### Black Frame Diagnosis", md)
        self.assertIn("status=BLACK_FRAME", md)

    def test_paired_gpu_dedup_enriched_present_fields_backend_and_split_proc(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 5.000s] GPU_BACKEND_LIVE: webgpu:swiftshader",
                    "[+ 5.100s] [fex-gpu-error] validation fail",
                    "[+ 5.101s] GPU_ERROR_LIVE: validation fail",
                    "[+ 5.200s] [fex-gpu-trace] present#1 backend=webgpu:swiftshader presentPath=copyTextureToTexture srcFmt=bgra8unorm canvasFmt=bgra8unorm bitmapValid=false",
                    "[+ 5.201s] GPU_TRACE_LIVE: present#1 backend=webgpu:swiftshader presentPath=copyTextureToTexture srcFmt=bgra8unorm canvasFmt=bgra8unorm bitmapValid=false",
                    '[+ 5.300s] [fex-gpu-present-px] {"present": 1, "w": 640, "h": 480, "nonZero": 0, "centerRgba": [0,0,0,255]}',
                    '[+ 5.301s] GPU_PRESENT_PX_LIVE: {"present": 1, "w": 640, "h": 480, "nonZero": 0, "centerRgba": [0,0,0,255]}',
                    "[+ 6.000s] [SPLIT-PROC] pid=85 comm=pe_win.exe wchan=pipe_read fd0=pipe:[12345]",
                ]
            )
        )
        self.assertEqual(rep["gpu_backend"], "webgpu:swiftshader")
        self.assertEqual(rep["gpu_errors"]["total_count"], 1)
        self.assertEqual(rep["gpu_trace_summary"]["total_entries"], 1)
        self.assertEqual(rep["gpu_trace_summary"]["presents"], 1)
        self.assertEqual(rep["gpu_trace_summary"]["present_paths"], {"copyTextureToTexture": 1})
        self.assertEqual(rep["gpu_trace_summary"]["src_formats"], {"bgra8unorm": 1})
        self.assertEqual(rep["gpu_trace_summary"]["canvas_formats"], {"bgra8unorm": 1})
        self.assertEqual(rep["gpu_trace_summary"]["bitmap_invalid_presents"], 1)
        self.assertEqual(len(rep["gpu_present_pixel_samples"]), 1)
        self.assertIn("bitmap_invalid_presents=1", rep["black_frame_diagnosis"]["causes"])
        self.assertEqual(rep["split_proc_samples"][0]["comm"], "pe_win.exe")
        self.assertEqual(rep["split_proc_samples"][0]["wchan"], "pipe_read")

        md = mod.format_markdown_report(rep)
        self.assertIn("### `[SPLIT-PROC]` Samples (1)", md)
        self.assertIn("| 6.0 | 85 | `pe_win.exe` | `pipe_read` | `pipe:[12345]` |", md)

    def test_vulkan_readback_present_mode_and_wow64_child_classification(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 5.000s] VK_READBACK_COHERENT_OK bytes=16",
                    "[+ 6.000s] [fex-gpu-trace] present#1 backend=webgpu:swiftshader presentMode=swiftshader-readback srcFmt=rgba8unorm canvasFmt=rgba8unorm bitmapValid=true",
                    "[WOW64-CHILD t=30s] pid=105 tid=105 st=R comm=wow64_probe.exe stime=120 d_stime=45",
                    "[WOW64-CHILD t=60s] pid=105 tid=105 st=R comm=wow64_probe.exe stime=190 d_stime=70",
                    "[WOW64-CHILD t=90s] pid=105 tid=105 st=S comm=wow64_probe.exe stime=190 d_stime=0",
                ]
            )
        )
        self.assertEqual(rep["vulkan_readback"]["ok"], True)
        self.assertEqual(rep["vulkan_readback"]["coherent_ok"], True)
        self.assertEqual(rep["vulkan_readback"]["mismatch"], False)
        self.assertEqual(rep["gpu_trace_summary"]["present_modes"], {"swiftshader-readback": 1})
        self.assertEqual(rep["black_frame_diagnosis"]["present_modes"], {"swiftshader-readback": 1})

        wcs = rep["wow64_child_summary"]
        self.assertEqual(wcs["sample_count"], 3)
        self.assertEqual(wcs["total_d_stime"], 115)
        self.assertEqual(wcs["cpu_bound_count"], 2)
        self.assertEqual(wcs["blocked_count"], 1)
        self.assertEqual(wcs["classification"], "CPU_BOUND")

        md = mod.format_markdown_report(rep)
        self.assertIn("### Vulkan Readback", md)
        self.assertIn("ok: `True`, coherent_ok: `True`, mismatch: `False`", md)
        self.assertIn("classification=`CPU_BOUND`, total_d_stime=`115`, CPU_BOUND=`2`, BLOCKED=`1`", md)
        self.assertIn("| 90 | 105 | 105 | `S` | `wow64_probe.exe` | 190 | 0 | `BLOCKED` |", md)

    def test_gpu_present_px_live_wrapped_dedup_and_startup_split_wineserver_mode_row(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    '[fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":307200,"centerRgba":[15,28,56,255]}',
                    'GPU_PRESENT_PX_LIVE: [fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":307200,"centerRgba":[15,28,56,255]}',
                    '[fex-gpu-present-px] {"present":2,"w":640,"h":480,"nonZero":307200,"centerRgba":[15,28,56,255]}',
                    'GPU_PRESENT_PX_LIVE: [fex-gpu-present-px] {"present":2,"w":640,"h":480,"nonZero":307200,"centerRgba":[15,28,56,255]}',
                ]
            )
        )
        self.assertEqual(len(rep["gpu_present_pixel_samples"]), 2)

        b_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_WINESERVER_READY=1 elapsed=2.0s wineserver_mode=x86_64",
                    "[+ 10.000s] [APP] SPLIT_NOOP_LAUNCH ts_ms=10000",
                    "[+ 11.000s] [APP] SPLIT_NOOP_EXIT status=0 ts_ms=11000 dt_ms=1000",
                    "[+ 12.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=12000",
                    "[+ 15.000s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=15000 dt_ms=3000",
                ]
            )
        )
        o_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_WINESERVER_READY=1 elapsed=0.5s wineserver_mode=wasm64",
                    "[+ 10.000s] [APP] SPLIT_NOOP_LAUNCH ts_ms=10000",
                    "[+ 10.500s] [APP] SPLIT_NOOP_EXIT status=0 ts_ms=10500 dt_ms=500",
                    "[+ 11.000s] [APP] SPLIT_WIN_LAUNCH ts_ms=11000",
                    "[+ 12.500s] [APP] SPLIT_WIN_EXIT status=0 ts_ms=12500 dt_ms=1500",
                ]
            )
        )
        comp = mod.compare_reports(b_rep, o_rep)
        cmp_md = mod.format_compare_markdown(comp)
        self.assertIn("| `wineserver_mode` | `x86_64` | `wasm64` | - | - |", cmp_md)

    def test_gpu_trace_begin_rendering_clear_img_and_buffer_readback(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 5.000s] [fex-gpu-trace] clear img=1 rgba=0.60,0.40,0.20,1.00",
                    "[+ 5.001s] GPU_TRACE_LIVE: [fex-gpu-trace] clear img=1 rgba=0.60,0.40,0.20,1.00",
                    "[+ 5.100s] [fex-gpu-trace] beginRendering rp=256x256 load=clear depth=true clr=0.06,0.13,0.25",
                    "[+ 5.200s] [fex-gpu-trace] buffer_readback buf=3 off=0 size=64 bytes=64 dstAddr=0x1000",
                    "[+ 5.300s] [APP] VK_READBACK_MISMATCH px=0 got=5a5a5a5a",
                    "[+ 5.301s] [APP] VK_READBACK_MISMATCH px=0 got=5a5a5a5a",
                ]
            )
        )
        gts = rep["gpu_trace_summary"]
        self.assertEqual(gts["total_entries"], 3)
        self.assertEqual(gts["clear_color"], 1)
        self.assertEqual(gts["begin_render_pass"], 1)
        self.assertEqual(gts["buffer_readback"], 1)
        self.assertEqual(len(rep["vulkan_readback"]["lines"]), 1)

        md = mod.format_markdown_report(rep)
        self.assertIn("buffer_readback=`1`", md)

    def test_double_prefix_fex_gpu_trace_dedup_with_gpu_trace_live(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[fex-gpu-trace] [fex-gpu-trace] buffer_readback#1 buf=2 off=0 size=64 bytes=64 dstAddr=11096512",
                    "GPU_TRACE_LIVE: [fex-gpu-trace] [fex-gpu-trace] buffer_readback#1 buf=2 off=0 size=64 bytes=64 dstAddr=11096512",
                    "[APP] VK_READBACK_COHERENT_OK",
                ]
            )
        )
        self.assertEqual(rep["gpu_trace_summary"]["total_entries"], 1)
        self.assertEqual(rep["gpu_trace_summary"]["buffer_readback"], 1)
        self.assertTrue(rep["vulkan_readback"]["ok"])

    def test_code_cache_rehydration_all_early_keys_anomaly_flag(self):
        cc_stats = [
            {
                "workerId": "w_stuck",
                "round": 1,
                "hits": 7,
                "misses": 993,
                "rehydrateAttempts": 8,
                "rehydrateHits": 0,
                "lazyMaterializations": 0,
                "lazyMaterializeMs": 0.0,
                "sharedModuleHits": 0,
                "hydrateDebug": {"rowCount": 128, "deltaCount": 256, "modCount": 400, "skipReason": "all_early_keys"},
            }
        ]
        rep = mod.parse_boot_log_text(f"[+ 8.000s] CODE_CACHE_STATS: {json.dumps(cc_stats)}")
        reh = rep["code_cache_rehydration"]
        self.assertEqual(reh["anomaly_count"], 1)
        self.assertEqual(reh["anomaly_processes"][0]["worker"], "w_stuck")
        self.assertTrue(reh["processes"][0]["rehydration_anomaly"])

        md = mod.format_markdown_report(rep)
        self.assertIn("anomalies=`1`", md)
        self.assertIn("ALL_EARLY_KEYS_ANOMALY", md)
        self.assertIn("WARNING: `code_cache_rehydration anomaly: 1 worker(s) stuck on skipReason=all_early_keys with hitRate < 0.1`", md)

    def test_round_prefixed_and_replayed_wow64_and_minigame_dedup(self):
        wow_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_window dt_ms=100",
                    "Round 1: [APP] WOW64_D3D11_STAGE=loadlib dt_ms=250",
                    "[WOW64-CHILD t=30s] pid=84 tid=84 st=R comm=wow64_probe.exe stime=1000 d_stime=500",
                    "[APP] WOW64_D3D11_STAGE=create_window dt_ms=100",
                    "[APP] WOW64_D3D11_STAGE=loadlib dt_ms=250",
                ]
            )
        )
        self.assertEqual(len(wow_rep["wow64_stages"]), 2)
        self.assertEqual([s["delta_ms"] for s in wow_rep["wow64_stages"]], [100, 150])
        self.assertEqual(wow_rep["wow64_child_summary"]["classification"], "CPU_BOUND")

        mg_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] MINIGAME_STAGE=createwin",
                    "Round 1: [APP] MINIGAME_STAGE=warmup_present",
                    "Round 1: [APP] MINIGAME_PIXEL_READBACK=bg:0xff0f1c38,player:0xff26ebf2,changed:0",
                    "Round 1: [APP] MINIGAME_READY_OK",
                    "Round 1: [APP] MINIGAME_FRAME_STATE=px:-0.35,py:-0.55,score:0",
                    "Round 1: [APP] MINIGAME_PIXEL_READBACK=bg:0xff0f1c38,player:0xff26ebf2,changed:1",
                    "Round 1: [APP] MINIGAME_FRAME_STATE=px:0.61,py:-0.55,score:8",
                    "Round 1: [APP] MINIGAME_INPUT_DELTA=dx:0.96,dy:0.00,dscore:8",
                    "Round 1: [APP] MINIGAME_PIXEL_CHANGE=1",
                    "Round 1: [APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                    "Round 1: [APP] MINIGAME_EXIT_OK",
                    "[APP] MINIGAME_STAGE=createwin",
                    "[APP] MINIGAME_STAGE=warmup_present",
                    "[APP] MINIGAME_PIXEL_READBACK=bg:0xff0f1c38,player:0xff26ebf2,changed:0",
                    "[APP] MINIGAME_READY_OK",
                    "[APP] MINIGAME_FRAME_STATE=px:-0.35,py:-0.55,score:0",
                    "[APP] MINIGAME_PIXEL_READBACK=bg:0xff0f1c38,player:0xff26ebf2,changed:1",
                    "[APP] MINIGAME_FRAME_STATE=px:0.61,py:-0.55,score:8",
                    "[APP] MINIGAME_INPUT_DELTA=dx:0.96,dy:0.00,dscore:8",
                    "[APP] MINIGAME_PIXEL_CHANGE=1",
                    "[APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                    "[APP] MINIGAME_EXIT_OK",
                ]
            )
        )
        mg = mg_rep["minigame"]
        self.assertTrue(mg["ok"])
        self.assertEqual(len(mg["stages"]), 2)
        self.assertEqual(len(mg["frame_states"]), 2)
        self.assertEqual(len(mg["input_deltas"]), 1)
        self.assertEqual(mg["pixel_changes"], [1])
        self.assertEqual(len(mg["pixel_readbacks"]), 2)
        self.assertFalse(mg["readback_all_zero"])

    def test_wow64_d3d11_draw_seh_fail_extraction(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_RUNNER_START mode=dxvk profile=wow64-probe pe=C:\\windows\\system32\\wow64_probe.exe marker=WOW64_PROBE_OK",
                    "Round 1: [+ 12.500s] [APP] WOW64_D3D11_STAGE=calling_create_device dt_ms=10000",
                    "Round 1: [+ 12.600s] [APP] WOW64_D3D11_DRAW_FAIL=seh code=0xc0000005 addr=0x00401234",
                    "[+ 12.600s] [APP] WOW64_D3D11_DRAW_FAIL=seh code=0xc0000005 addr=0x00401234",
                ]
            )
        )
        wp = rep["wow64_probe"]
        self.assertFalse(wp["probe_ok"])
        self.assertIn("WOW64_D3D11_DRAW_FAIL=seh", wp["fail_markers"])
        self.assertEqual(len(wp["seh_failures"]), 1)
        self.assertEqual(wp["seh_fail"]["marker"], "WOW64_D3D11_DRAW_FAIL")
        self.assertEqual(wp["seh_fail"]["code"], "0xc0000005")
        self.assertEqual(wp["seh_fail"]["addr"], "0x00401234")
        self.assertEqual(wp["seh_fail"]["ts_s"], 12.6)

        md = mod.format_markdown_report(rep)
        self.assertIn("seh_failures: `WOW64_D3D11_DRAW_FAIL code=0xc0000005 addr=0x00401234`", md)

    def test_split_proc_per_process_latency_attribution(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] SPLIT_WIN_LAUNCH ts_ms=10000 pe=C:\\windows\\system32\\pe_win.exe",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 12.000s] [SPLIT-PROC] pid=85 comm=pe_win.exe wchan=0 fd0=/dev/null",
                    "[+ 15.000s] [SPLIT-PROC] pid=85 comm=pe_win.exe wchan=pipe_read fd0=pipe:[101]",
                    "[+ 18.000s] [SPLIT-PROC] pid=64 comm=wineserver wchan=ep_poll fd0=socket:[202]",
                    "[+ 21.000s] [SPLIT-PROC] pid=85 comm=pe_win.exe wchan=0 fd0=/dev/null",
                    "[+ 21.000s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                    "[+ 22.000s] [APP] SPLIT_WIN_CREATEWIN_OK",
                    "[+ 23.000s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                    "[+ 24.000s] [SPLIT-PROC] pid=65 comm=explorer.exe wchan=ep_poll fd0=pipe:[303]",
                    "[+ 27.000s] [SPLIT-PROC] pid=65 comm=explorer.exe wchan=ep_poll fd0=pipe:[303]",
                    "[+ 30.000s] [SPLIT-PROC] pid=64 comm=wineserver wchan=futex_wait_queue fd0=socket:[202]",
                    "[+ 33.000s] SPLIT_WIN_EXIT status=0 ts_ms=33000 dt_ms=23000",
                ]
            )
        )
        spa = rep["split_proc_attribution"]
        self.assertIsNotNone(spa)
        self.assertEqual(spa["total_samples"], 7)
        self.assertEqual(spa["dominant_process"], "pe_win.exe")
        self.assertEqual(spa["user32_load_dominant"], "pe_win.exe")
        self.assertEqual(spa["teardown_dominant"], "explorer.exe")

        u32 = spa["by_phase"]["user32_load"]
        self.assertEqual(u32["duration_ms"], 10000)
        self.assertEqual(u32["by_process"]["pe_win.exe"]["sample_count"], 3)
        self.assertEqual(u32["by_process"]["pe_win.exe"]["share_pct"], 75.0)
        self.assertEqual(u32["by_process"]["pe_win.exe"]["estimated_ms"], 7500)
        self.assertEqual(u32["by_process"]["wineserver"]["estimated_ms"], 2500)

        td = spa["by_phase"]["teardown"]
        self.assertEqual(td["duration_ms"], 10000)
        self.assertEqual(td["by_process"]["explorer.exe"]["sample_count"], 2)
        self.assertEqual(td["by_process"]["explorer.exe"]["estimated_ms"], 6667)
        self.assertEqual(td["by_process"]["wineserver"]["estimated_ms"], 3333)

        md = mod.format_markdown_report(rep)
        self.assertIn("#### `[SPLIT-PROC]` Per-Process Latency Attribution", md)
        self.assertIn("user32_load=`pe_win.exe`, teardown=`explorer.exe`", md)
        self.assertIn("| `user32_load` | `pe_win.exe` | 3 | 75.0% | 7500 |", md)
        self.assertIn("| `teardown` | `explorer.exe` | 2 | 66.7% | 6667 |", md)

    def test_compare_logs_and_json_user32_teardown_and_code_cache_summary(self):
        with tempfile.TemporaryDirectory() as tmp:
            base_json = Path(tmp) / "base.json"
            opt_log = Path(tmp) / "opt.log"
            base_json.write_text(
                json.dumps(
                    {
                        "timing": {"xwayland_s": 7.2, "explorer_s": 144.3, "app_s": 392.9},
                        "startup_split": {
                            "ok": True,
                            "noop_ms": 67226,
                            "win_ms": 325698,
                            "win_overhead_ms": 258472,
                            "user32_load_ms": 264400,
                            "teardown_ms": 60400,
                        },
                        "codeCacheSummary": {
                            "hits": 41,
                            "misses": 6999,
                            "hydratedEntries": 401,
                            "hitRate": 0.0058,
                            "hydrateDebug": {"skipReason": "all_early_keys"},
                        },
                    }
                ),
                encoding="utf-8",
            )
            opt_log.write_text(
                "\n".join(
                    [
                        "[+ 5.000s] DXVK_TIMING xwayland_s=5.000 explorer_s=50.000 app_s=120.000",
                        "[+ 10.000s] SPLIT_WIN_LAUNCH ts_ms=10000 pe=C:\\windows\\system32\\pe_win.exe",
                        "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                        "[+ 41.000s] [APP] SPLIT_WIN_USER32_LOADED_OK",
                        "[+ 42.000s] [APP] SPLIT_WIN_CREATEWIN_OK",
                        "[+ 43.000s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                        "[+ 48.000s] [SPLIT-PROC] pid=65 comm=explorer.exe wchan=ep_poll fd0=pipe:[1]",
                        "[+ 53.000s] SPLIT_WIN_EXIT status=0 ts_ms=53000 dt_ms=43000",
                        "[+ 54.000s] STARTUP_SPLIT_OK=1 ts_ms=54000 noop_ms=10000 win_ms=43000",
                        "[+ 55.000s] CODE_CACHE_SUMMARY: "
                        + json.dumps({"hits": 850, "misses": 150, "hydratedEntries": 2400, "hitRate": 0.85}),
                    ]
                ),
                encoding="utf-8",
            )

            proc_json = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(base_json), str(opt_log), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp = json.loads(proc_json.stdout)
            by_metric = {r["metric"]: r for r in comp["rows"]}
            self.assertEqual(by_metric["explorer_s"]["baseline"], 144.3)
            self.assertEqual(by_metric["explorer_s"]["optimized"], 50.0)
            self.assertEqual(by_metric["app_s"]["baseline"], 392.9)
            self.assertEqual(by_metric["app_s"]["optimized"], 120.0)
            self.assertEqual(by_metric["startup_split_win_ms"]["baseline"], 325698)
            self.assertEqual(by_metric["startup_split_win_ms"]["optimized"], 43000)
            self.assertEqual(by_metric["user32_load_ms"]["baseline"], 264400)
            self.assertEqual(by_metric["user32_load_ms"]["optimized"], 30000)
            self.assertEqual(by_metric["teardown_ms"]["baseline"], 60400)
            self.assertEqual(by_metric["teardown_ms"]["optimized"], 10000)
            self.assertEqual(by_metric["code_cache_hit_rate"]["baseline"], 0.0058)
            self.assertEqual(by_metric["code_cache_hit_rate"]["optimized"], 0.85)
            self.assertEqual(by_metric["code_cache_hydrated_entries"]["baseline"], 401)
            self.assertEqual(by_metric["code_cache_hydrated_entries"]["optimized"], 2400)
            self.assertEqual(by_metric["code_cache_misses"]["baseline"], 6999)
            self.assertEqual(by_metric["code_cache_misses"]["optimized"], 150)

            ccs = comp["codeCacheSummary"]
            self.assertEqual(ccs["baseline"]["skipReason"], "all_early_keys")
            self.assertIsNone(ccs["optimized"]["skipReason"])

            proc_md = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(base_json), str(opt_log), "--markdown"],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("| `user32_load_ms` | 264400ms | 30000ms | -234400 | 8.81x |", proc_md.stdout)
            self.assertIn("| `teardown_ms` | 60400ms | 10000ms | -50400 | 6.04x |", proc_md.stdout)
            self.assertIn("skipReason=all_early_keys", proc_md.stdout)

    def test_split_win_teardown_ms_and_wow64_veh_and_precall_stages(self):
        rep_sp = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] SPLIT_WIN_LAUNCH ts_ms=10000 pe=C:\\windows\\system32\\pe_win.exe",
                    "[+ 11.000s] [APP] SPLIT_WIN_ENTRY",
                    "[+ 20.000s] [APP] SPLIT_WIN_FIRST_MSG_OK",
                    "[+ 25.000s] SPLIT_WIN_EXIT status=0 ts_ms=25000 dt_ms=15000",
                    "[+ 25.001s] SPLIT_WIN_TEARDOWN_MS=5000",
                ]
            )
        )
        self.assertEqual(rep_sp["startup_split"]["split_win_teardown_ms"], 5000)
        self.assertEqual(rep_sp["startup_split"]["teardown_ms"], 5000)
        md_sp = mod.format_markdown_report(rep_sp)
        self.assertIn("teardown_ms=`5000`", md_sp)

        rep_w = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_RUNNER_START mode=dxvk profile=wow64-probe pe=C:\\windows\\system32\\wow64_probe.exe marker=WOW64_PROBE_OK",
                    "Round 1: [+ 8.000s] [APP] WOW64_D3D11_STAGE=load_dxgi ok=1 err=0x00000000",
                    "Round 1: [+ 8.100s] [APP] WOW64_D3D11_STAGE=load_winevulkan ok=0 err=0x0000007e",
                    "Round 1: [+ 8.200s] [APP] WOW64_D3D11_STAGE=dxgi_factory ok=1 hr=0x00000000 adapters=1",
                    "Round 1: [+ 8.300s] [APP] WOW64_D3D11_DRAW_VEH=code=0xc0000005 addr=0x00401234",
                    "[+ 8.300s] [APP] WOW64_D3D11_DRAW_VEH=code=0xc0000005 addr=0x00401234",
                ]
            )
        )
        wp = rep_w["wow64_probe"]
        self.assertEqual(len(wp["veh_events"]), 1)
        self.assertEqual(wp["veh_event"]["code"], "0xc0000005")
        self.assertEqual(wp["veh_event"]["addr"], "0x00401234")
        pc = wp["d3d11_pre_call_stages"]
        self.assertTrue(pc["load_dxgi"]["ok"])
        self.assertEqual(pc["load_dxgi"]["err"], "0x00000000")
        self.assertFalse(pc["load_winevulkan"]["ok"])
        self.assertEqual(pc["load_winevulkan"]["err"], "0x0000007e")
        self.assertTrue(pc["dxgi_factory"]["ok"])
        self.assertEqual(pc["dxgi_factory"]["hr"], "0x00000000")
        self.assertEqual(pc["dxgi_factory"]["adapters"], 1)

        md_w = mod.format_markdown_report(rep_w)
        self.assertIn("veh_events: `WOW64_D3D11_DRAW_VEH code=0xc0000005 addr=0x00401234`", md_w)
        self.assertIn("d3d11_pre_call: `load_dxgi(ok=True, err=0x00000000), load_winevulkan(ok=False, err=0x0000007e), dxgi_factory(ok=True, hr=0x00000000, adapters=1)`", md_w)

    def test_compare_wow64_probe_and_d3d11_minigame_runs(self):
        with tempfile.TemporaryDirectory() as tmp:
            w_base = Path(tmp) / "w266a.log"
            w_opt = Path(tmp) / "w267a.log"
            w_base.write_text(
                "\n".join(
                    [
                        "Round 1: DXVK_RUNNER_START mode=dxvk profile=wow64-probe pe=C:\\windows\\system32\\wow64_probe.exe marker=WOW64_PROBE_OK",
                        "Round 1: DXVK_TIMING xwayland_s=4.305 explorer_s=112.880 app_s=1510.445",
                        "Round 1: [APP] WOW64_D3D11_STAGE=create_window dt_ms=595534",
                        "Round 1: [APP] WOW64_D3D11_STAGE=loadlib dt_ms=670547",
                        "Round 1: [APP] WOW64_D3D11_STAGE=calling_create_device dt_ms=670547",
                    ]
                ),
                encoding="utf-8",
            )
            w_opt.write_text(
                "\n".join(
                    [
                        "Round 1: DXVK_RUNNER_START mode=dxvk profile=wow64-probe pe=C:\\windows\\system32\\wow64_probe.exe marker=WOW64_PROBE_OK",
                        "Round 1: DXVK_TIMING xwayland_s=5.977 explorer_s=151.672 app_s=509.982",
                        "Round 1: [APP] WOW64_D3D11_STAGE=create_window dt_ms=99974",
                        "Round 1: [APP] WOW64_D3D11_STAGE=loadlib dt_ms=105835",
                        "Round 1: [APP] WOW64_D3D11_STAGE=load_dxgi ok=1 err=0x00000000",
                        "Round 1: [APP] WOW64_D3D11_STAGE=dxgi_factory ok=1 hr=0x00000000 adapters=1",
                        "Round 1: [APP] WOW64_D3D11_STAGE=calling_create_device dt_ms=118605",
                        "error running user module: RuntimeError: unreachable",
                    ]
                ),
                encoding="utf-8",
            )
            opt_parsed = mod.parse_boot_log_file(w_opt)
            ccd_entry = [s for s in opt_parsed["wow64_stages"] if s["stage"] == "calling_create_device"][0]
            self.assertEqual(ccd_entry["delta_ms"], 12770)

            res_w = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(w_base), str(w_opt), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp_w = json.loads(res_w.stdout)
            rows_w = {r["metric"]: r for r in comp_w["rows"]}
            self.assertEqual(rows_w["wow64_create_window_ms"]["baseline"], 595534)
            self.assertEqual(rows_w["wow64_create_window_ms"]["optimized"], 99974)
            self.assertEqual(rows_w["wow64_loadlib_ms"]["baseline"], 670547)
            self.assertEqual(rows_w["wow64_loadlib_ms"]["optimized"], 105835)
            self.assertEqual(rows_w["wow64_calling_create_device_ms"]["baseline"], 670547)
            self.assertEqual(rows_w["wow64_calling_create_device_ms"]["optimized"], 118605)
            self.assertEqual(rows_w["wasm_errors"]["baseline"], 0)
            self.assertEqual(rows_w["wasm_errors"]["optimized"], 1)
            self.assertEqual(comp_w["wasm_errors"]["delta"], 1)

            md_w = mod.format_compare_markdown(comp_w)
            self.assertIn("- wow64_stages: `create_window=595534ms, loadlib=670547ms, calling_create_device=670547ms` -> `create_window=99974ms, loadlib=105835ms, calling_create_device=118605ms`", md_w)
            self.assertIn("- wasm_errors: `0` -> `1` (delta `+1`)", md_w)

            m_base = Path(tmp) / "m_base.log"
            m_opt = Path(tmp) / "m_opt.log"
            m_base.write_text(
                "\n".join(
                    [
                        "[+ 100.000s] DXVK_TIMING xwayland_s=6.0 explorer_s=90.0 app_s=450.0",
                        "[+ 120.000s] [APP] MINIGAME_READY_OK",
                        "[+ 120.100s] [APP] MINIGAME_FRAME_STATE=px:-0.35,py:-0.55,score:0",
                        "[+ 130.000s] [APP] MINIGAME_FRAME_STATE=px:0.61,py:-0.55,score:8",
                        "[+ 130.100s] [APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                        "[+ 131.000s] [APP] MINIGAME_EXIT_OK",
                        'MINIGAME_FRAME_DIFF: {"ok": false, "differingPixels": 0}',
                    ]
                ),
                encoding="utf-8",
            )
            m_opt.write_text(
                "\n".join(
                    [
                        "[+ 80.000s] DXVK_TIMING xwayland_s=5.0 explorer_s=70.0 app_s=250.0",
                        "[+ 90.000s] [APP] MINIGAME_READY_OK",
                        "[+ 90.100s] [APP] MINIGAME_FRAME_STATE=px:-0.35,py:-0.55,score:0",
                        "[+ 93.000s] [APP] MINIGAME_FRAME_STATE=px:0.61,py:-0.55,score:8",
                        "[+ 93.000s] [APP] MINIGAME_INPUT_CHANGED_FRAME_OK",
                        "[+ 93.500s] [APP] MINIGAME_EXIT_OK",
                        'MINIGAME_FRAME_DIFF: {"ok": true, "differingPixels": 5120}',
                    ]
                ),
                encoding="utf-8",
            )
            res_m = subprocess.run(
                [sys.executable, str(SCRIPT), "--compare", str(m_base), str(m_opt), "--json"],
                check=True,
                capture_output=True,
                text=True,
            )
            comp_m = json.loads(res_m.stdout)
            rows_m = {r["metric"]: r for r in comp_m["rows"]}
            self.assertEqual(rows_m["minigame_ok"]["baseline"], 1)
            self.assertEqual(rows_m["minigame_ok"]["optimized"], 1)
            self.assertEqual(rows_m["minigame_ready_to_input_changed_s"]["baseline"], 10.1)
            self.assertEqual(rows_m["minigame_ready_to_input_changed_s"]["optimized"], 3.0)
            self.assertEqual(rows_m["minigame_differing_pixels"]["baseline"], 0)
            self.assertEqual(rows_m["minigame_differing_pixels"]["optimized"], 5120)
            md_m = mod.format_compare_markdown(comp_m)
            self.assertIn("- minigame: `ok=True, ready_to_input_s=10.1, diff_px=0, readback_all_zero=False` -> `ok=True, ready_to_input_s=3.0, diff_px=5120, readback_all_zero=False`", md_m)

    def test_split_win_stage_extraction_and_comparison(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] SPLIT_WIN_STAGE=load_user32 dt_ms=0 total_ms=0",
                    "Round 1: [APP] SPLIT_WIN_STAGE=register_class dt_ms=237 total_ms=237",
                    "Round 1: [APP] SPLIT_WIN_STAGE=create_window dt_ms=58352 total_ms=58589",
                    "Round 1: [APP] SPLIT_WIN_STAGE=first_msg dt_ms=1069 total_ms=59658",
                    "Round 1: [APP] SPLIT_WIN_STAGE=before_exit dt_ms=9090 total_ms=68748",
                    "[APP] SPLIT_WIN_STAGE=load_user32 dt_ms=0 total_ms=0",
                    "[APP] SPLIT_WIN_STAGE=register_class dt_ms=237 total_ms=237",
                    "[APP] SPLIT_WIN_STAGE=create_window dt_ms=58352 total_ms=58589",
                    "[APP] SPLIT_WIN_STAGE=first_msg dt_ms=1069 total_ms=59658",
                    "[APP] SPLIT_WIN_STAGE=before_exit dt_ms=9090 total_ms=68748",
                    "Round 1: SPLIT_WIN_TEARDOWN_MS=9678",
                ]
            )
        )
        ws = base_rep["startup_split"]["win_stages"]
        self.assertEqual(len(ws), 5)
        self.assertEqual(
            [s["stage"] for s in ws],
            ["load_user32", "register_class", "create_window", "first_msg", "before_exit"],
        )
        self.assertEqual(
            base_rep["startup_split"]["win_stages_dt_ms"],
            {
                "load_user32": 0,
                "register_class": 237,
                "create_window": 58352,
                "first_msg": 1069,
                "before_exit": 9090,
            },
        )
        md_single = mod.format_markdown_report(base_rep)
        self.assertIn("win_stages_ms: `load_user32=0ms(total=0ms), register_class=237ms(total=237ms)", md_single)

        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] SPLIT_WIN_STAGE=load_user32 dt_ms=0 total_ms=0",
                    "Round 1: [APP] SPLIT_WIN_STAGE=register_class dt_ms=100 total_ms=100",
                    "Round 1: [APP] SPLIT_WIN_STAGE=create_window dt_ms=12000 total_ms=12100",
                    "Round 1: [APP] SPLIT_WIN_STAGE=first_msg dt_ms=500 total_ms=12600",
                    "Round 1: [APP] SPLIT_WIN_STAGE=before_exit dt_ms=1000 total_ms=13600",
                    "Round 1: SPLIT_WIN_TEARDOWN_MS=1200",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["split_win_stage_create_window_ms"]["baseline"], 58352)
        self.assertEqual(rows["split_win_stage_create_window_ms"]["optimized"], 12000)
        self.assertEqual(rows["split_win_stage_before_exit_ms"]["baseline"], 9090)
        self.assertEqual(rows["split_win_stage_before_exit_ms"]["optimized"], 1000)
        md_comp = mod.format_compare_markdown(comp)
        self.assertIn("| `split_win_stage_create_window_ms` | 58352ms | 12000ms | -46352 | 4.86x |", md_comp)
        self.assertIn("- split_win_stages: `load_user32=0ms, register_class=237ms, create_window=58352ms, first_msg=1069ms, before_exit=9090ms` -> `load_user32=0ms, register_class=100ms, create_window=12000ms, first_msg=500ms, before_exit=1000ms`", md_comp)

    def test_guest_oom_and_signal_kill_classification(self):
        rep_oom = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 10.000s] MemTotal:        2097152 kB",
                    "[+ 10.001s] MemAvailable:    102400 kB",
                    "[+ 50.000s] MemAvailable:    4096 kB",
                    "[+ 50.100s] Out of memory: Killed process 86 (wow64_probe.exe) total-vm:1800000kB, anon-rss:1700000kB",
                    "[+ 50.101s] Killed process 86 (wow64_probe.exe) total-vm:1800000kB",
                    "DXVK_APP_EXIT=-9 elapsed=50s",
                ]
            )
        )
        goom = rep_oom["guest_oom"]
        self.assertEqual(goom["classification"], "OOM_SIGKILL")
        self.assertEqual(goom["signal"], 9)
        self.assertTrue(goom["oom_detected"])
        self.assertFalse(goom["runner_timeout"])
        self.assertEqual(goom["mem_total_kb"], 2097152)
        self.assertEqual(goom["min_mem_available_kb"], 4096)
        self.assertEqual(goom["last_mem_available_kb"], 4096)
        self.assertEqual(goom["killed_processes"][0]["pid"], 86)
        self.assertEqual(goom["killed_processes"][0]["comm"], "wow64_probe.exe")
        md_oom = mod.format_markdown_report(rep_oom)
        self.assertIn("### Guest OOM / Signal-Kill Diagnostics", md_oom)
        self.assertIn("classification: `OOM_SIGKILL`", md_oom)
        self.assertIn("min_MemAvailable=`4096`", md_oom)
        self.assertIn("pid=86(wow64_probe.exe)", md_oom)

        rep_to = mod.parse_boot_log_text("DXVK_RUNNER_TIMEOUT\nDXVK_APP_EXIT=-9 elapsed=1200s\n")
        self.assertEqual(rep_to["guest_oom"]["classification"], "TIMEOUT_SIGKILL")
        self.assertTrue(rep_to["guest_oom"]["runner_timeout"])

        rep_no_to = mod.parse_boot_log_text("DXVK_APP_EXIT=-9 elapsed=513s\n")
        self.assertEqual(rep_no_to["guest_oom"]["classification"], "SIGKILL_NO_TIMEOUT")
        self.assertFalse(rep_no_to["guest_oom"]["oom_detected"])

    def test_guest_meminfo_baseline_delta_and_kmsg_oom_compare(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_MEMINFO_BASELINE MemTotal=2097152kB MemAvailable=1800000kB",
                    "DXVK_MEMINFO MemTotal=2097152kB MemAvailable=12000kB",
                    "DXVK_KMSG_OOM 3,42,50100000,-;Out of memory: Killed process 86 (wow64_probe.exe) total-vm:1800000kB",
                    "DXVK_APP_EXIT=-9 elapsed=513s",
                ]
            )
        )
        bg = base_rep["guest_oom"]
        self.assertEqual(bg["classification"], "OOM_SIGKILL")
        self.assertEqual(bg["baseline_mem_available_kb"], 1800000)
        self.assertEqual(bg["exit_mem_available_kb"], 12000)
        self.assertEqual(bg["mem_available_delta_kb"], -1788000)
        self.assertEqual(len(bg["kmsg_oom_lines"]), 1)
        self.assertEqual(bg["killed_processes"][0]["pid"], 86)
        md_b = mod.format_markdown_report(base_rep)
        self.assertIn("baseline_MemAvailable=`1800000`", md_b)
        self.assertIn("exit_MemAvailable=`12000`", md_b)
        self.assertIn("delta=`-1788000`", md_b)
        self.assertIn("kmsg_oom_lines:", md_b)

        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_MEMINFO_BASELINE MemTotal=2097152kB MemAvailable=1800000kB",
                    "DXVK_MEMINFO MemTotal=2097152kB MemAvailable=1200000kB",
                    "DXVK_APP_EXIT=0 elapsed=120s",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["guest_baseline_mem_available_kb"]["baseline"], 1800000)
        self.assertEqual(rows["guest_exit_mem_available_kb"]["baseline"], 12000)
        self.assertEqual(rows["guest_exit_mem_available_kb"]["optimized"], 1200000)
        self.assertEqual(rows["guest_mem_available_delta_kb"]["baseline"], -1788000)
        self.assertEqual(rows["guest_mem_available_delta_kb"]["optimized"], -600000)
        md_c = mod.format_compare_markdown(comp)
        self.assertIn("- guest_oom: `cls=OOM_SIGKILL, base_avail=1800000kB, exit_avail=12000kB, delta=-1788000kB, kmsg_oom=1` -> `cls=MEMINFO_ONLY, base_avail=1800000kB, exit_avail=1200000kB, delta=-600000kB, kmsg_oom=0`", md_c)

    def test_dxvk_and_wine_seh_process_vulkan_trace_extraction(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] info:  Game: wow64_probe.exe",
                    "Round 1: [APP] info:  D3D11CreateDevice: Creating D3D11 device",
                    "Round 1: [APP] err:   DxvkInstance: Failed to create instance",
                    "Round 1: [APP] 0086:trace:vulkan:wine_vkCreateDevice Calling vkCreateDevice(0x1234)",
                    "Round 1: [APP] 0086:trace:seh:dispatch_exception code=c0000005 addr=0x00401234",
                    "Round 1: [APP] 0086:trace:process:NtTerminateProcess (0xffffffff, c0000005)",
                    "[APP] 0086:trace:seh:dispatch_exception code=c0000005 addr=0x00401234",
                ]
            )
        )
        wd = rep["wine_diag"]
        self.assertEqual(wd["dxvk_info_count"], 2)
        self.assertEqual(wd["dxvk_err_count"], 1)
        self.assertEqual(wd["dxvk_d3d11_lines"], ["info:  D3D11CreateDevice: Creating D3D11 device"])
        self.assertEqual(wd["dxvk_err_lines"], ["err:   DxvkInstance: Failed to create instance"])
        self.assertEqual(wd["vulkan_count"], 1)
        self.assertEqual(wd["seh_count"], 2)
        self.assertEqual(wd["process_count"], 1)
        self.assertEqual(len(wd["seh_lines"]), 1)
        self.assertEqual(len(wd["vulkan_lines"]), 1)
        self.assertEqual(len(wd["process_lines"]), 1)
        self.assertEqual(len(wd["vk_create_device_lines"]), 1)
        self.assertEqual(len(wd["nt_terminate_process_lines"]), 1)

        md = mod.format_markdown_report(rep)
        self.assertIn("process=`1`, dxvk_info=`2`, dxvk_err=`1`", md)
        self.assertIn("- dxvk_d3d11 (1): `info:  D3D11CreateDevice: Creating D3D11 device`", md)
        self.assertIn("- dxvk_errors (1): `err:   DxvkInstance: Failed to create instance`", md)
        self.assertIn("- vkCreateDevice (1):", md)
        self.assertIn("- NtTerminateProcess (1):", md)
        self.assertIn("- wine_seh_traces (1):", md)
        self.assertIn("- wine_vulkan_traces (1):", md)

    def test_handle_syscall_fault_structured_extraction(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] 005c:trace:seh:handle_syscall_fault code=c0000005 flags=0 addr=0xffffffe8b68c ip=ffffffe8b68c tid=005c",
                    "Round 1: [APP] 005c:trace:seh:handle_syscall_fault  info[0]=0000000000000000",
                    "Round 1: [APP] 005c:trace:seh:handle_syscall_fault  info[1]=0000000000000318",
                    "Round 1: [APP] 005c:trace:seh:handle_syscall_fault returning to user mode ip=0000000000000000 ret=c0000005",
                    "[APP] 005c:trace:seh:handle_syscall_fault code=c0000005 flags=0 addr=0xffffffe8b68c ip=ffffffe8b68c tid=005c",
                    "[APP] 005c:trace:seh:handle_syscall_fault  info[0]=0000000000000000",
                    "[APP] 005c:trace:seh:handle_syscall_fault  info[1]=0000000000000318",
                    "[APP] 005c:trace:seh:handle_syscall_fault returning to user mode ip=0000000000000000 ret=c0000005",
                ]
            )
        )
        wd = rep["wine_diag"]
        self.assertEqual(len(wd["handle_syscall_faults"]), 1)
        hsf = wd["handle_syscall_fault"]
        self.assertEqual(hsf["tid"], "005c")
        self.assertEqual(hsf["code"], "c0000005")
        self.assertEqual(hsf["ip"], "ffffffe8b68c")
        self.assertEqual(hsf["addr"], "0xffffffe8b68c")
        self.assertEqual(hsf["info0"], "0000000000000000")
        self.assertEqual(hsf["info1"], "0000000000000318")
        self.assertEqual(hsf["ret_ip"], "0000000000000000")
        self.assertEqual(hsf["ret"], "c0000005")

        md = mod.format_markdown_report(rep)
        self.assertIn("- handle_syscall_faults (1): `tid=005c code=c0000005 ip=ffffffe8b68c addr=0xffffffe8b68c info1=0000000000000318 ret=c0000005`", md)

    def test_explorer_startup_stage_breakdown(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 6.000s] DXVK_XWAYLAND_READY=1 elapsed=6.00s",
                    "[+ 6.500s] DXVK_WINESERVER_READY=1 elapsed=0.50s",
                    "[+ 40.000s] [EXPLORER] 0024:trace:explorer:start_rpcss",
                    "[+ 160.000s] [EXPLORER] 0024:trace:explorer:initialize_display_settings",
                    "[+ 205.000s] [EXPLORER] 0024:trace:explorer:manage_desktop desktop message loop starting",
                    "[+ 206.500s] DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=200.00s",
                ]
            )
        )
        es = base_rep["explorer_stages"]
        self.assertEqual(es["xwayland_s"], 6.0)
        self.assertEqual(es["wineserver_s"], 0.5)
        self.assertEqual(es["explorer_s"], 200.0)
        self.assertEqual(es["explorer_reason"], "desktop-loop")
        self.assertEqual(es["deltas_s"]["xwayland_to_wineserver"], 0.5)
        self.assertEqual(es["deltas_s"]["wineserver_to_rpcss"], 33.5)
        self.assertEqual(es["deltas_s"]["rpcss_to_display_settings"], 120.0)
        self.assertEqual(es["deltas_s"]["display_settings_to_desktop_loop"], 45.0)
        self.assertEqual(es["deltas_s"]["desktop_loop_to_explorer_ready"], 1.5)
        self.assertEqual(es["deltas_s"]["wineserver_to_explorer_ready"], 200.0)

        md = mod.format_markdown_report(base_rep)
        self.assertIn("### Explorer Startup Stage Breakdown", md)
        self.assertIn("wineserver->rpcss=`33.5`, rpcss->display_settings=`120.0`, display_settings->desktop_loop=`45.0`", md)

        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[+ 5.000s] DXVK_XWAYLAND_READY=1 elapsed=5.00s",
                    "[+ 5.200s] DXVK_WINESERVER_READY=1 elapsed=0.20s",
                    "[+ 20.200s] [EXPLORER] 0024:trace:explorer:start_rpcss",
                    "[+ 60.200s] [EXPLORER] 0024:trace:explorer:initialize_display_settings",
                    "[+ 80.200s] [EXPLORER] 0024:trace:explorer:manage_desktop desktop message loop starting",
                    "[+ 80.500s] DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=75.30s",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_rpcss_s"]["baseline"], 33.5)
        self.assertEqual(rows["explorer_rpcss_s"]["optimized"], 15.0)
        self.assertEqual(rows["explorer_display_settings_s"]["baseline"], 120.0)
        self.assertEqual(rows["explorer_display_settings_s"]["optimized"], 40.0)
        self.assertEqual(rows["explorer_desktop_loop_s"]["baseline"], 45.0)
        self.assertEqual(rows["explorer_desktop_loop_s"]["optimized"], 20.0)

    def test_vk_map_32bit_overflow_classification_and_compare(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] [fex-vk] vkMapMemory mem=0x100 ptr=0x400001000 size=65536",
                    "Round 1: [APP] 005c:err:vulkan:wine_vkMapMemory Allocation 0x400001000 does not fit 32-bit pointer",
                    "Round 1: [APP] err:   DxvkMemoryAllocator: Mapping memory failed with VK_ERROR_OUT_OF_HOST_MEMORY",
                    "[APP] err:   DxvkMemoryAllocator: Mapping memory failed with VK_ERROR_OUT_OF_HOST_MEMORY",
                ]
            )
        )
        self.assertTrue(base_rep["vk_map_32bit_overflow"])
        vmd = base_rep["vk_map_diag"]
        self.assertEqual(vmd["classification"], "vk_map_32bit_overflow")
        self.assertTrue(vmd["vk_map_32bit_overflow"])
        self.assertEqual(vmd["dxvk_map_fail_count"], 1)
        self.assertEqual(vmd["ptr32_overflow_count"], 1)
        self.assertEqual(vmd["fex_vk_map_count"], 1)
        md_b = mod.format_markdown_report(base_rep)
        self.assertIn("### Vulkan `vkMapMemory` / 32-bit Pointer Diagnostics", md_b)
        self.assertIn("classification: `vk_map_32bit_overflow`", md_b)

        opt_rep = mod.parse_boot_log_text(
            "[APP] [fex-vk] vkMapMemory mem=0x100 ptr=0xef000000 size=65536\n"
        )
        self.assertFalse(opt_rep["vk_map_32bit_overflow"])
        self.assertEqual(opt_rep["vk_map_diag"]["classification"], "ok")
        self.assertEqual(opt_rep["vk_map_diag"]["fex_vk_map_count"], 1)

        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["vk_map_32bit_overflow"]["baseline"], 1)
        self.assertEqual(rows["vk_map_32bit_overflow"]["optimized"], 0)
        self.assertEqual(rows["dxvk_map_fail_count"]["baseline"], 1)
        self.assertEqual(rows["dxvk_map_fail_count"]["optimized"], 0)
        md_c = mod.format_compare_markdown(comp)
        self.assertIn("- vk_map_diag: `overflow=True, map_fail=1, ptr32_overflow=1` -> `overflow=False, map_fail=0, ptr32_overflow=0`", md_c)

    def test_code_cache_saturation_and_compare(self):
        base_rep = mod.parse_boot_log_text(
            "CODE_CACHE_STATS: "
            + json.dumps(
                [
                    {"workerId": "w1", "round": 1, "entries": 24576, "maxEntries": 24576, "evictions": 500, "hits": 900, "misses": 100},
                    {"workerId": "w2", "round": 1, "entries": 12000, "maxEntries": 24576, "evictions": 39, "hits": 400, "misses": 50},
                ]
            )
        )
        sat_b = base_rep["code_cache_saturation"]
        self.assertEqual(sat_b["entries"], 24576)
        self.assertEqual(sat_b["maxEntries"], 24576)
        self.assertEqual(sat_b["evictions"], 539)
        self.assertEqual(sat_b["utilization_pct"], 100.0)
        md_b = mod.format_markdown_report(base_rep)
        self.assertIn("- saturation: entries=`24576`, maxEntries=`24576`, evictions=`539`, utilization_pct=`100.0`", md_b)

        opt_rep = mod.parse_boot_log_text(
            "CODE_CACHE_SUMMARY: "
            + json.dumps(
                {"entries": 24576, "maxEntries": 32768, "evictions": 0, "hits": 1400, "misses": 50, "hitRate": 0.9655}
            )
        )
        sat_o = opt_rep["code_cache_saturation"]
        self.assertEqual(sat_o["entries"], 24576)
        self.assertEqual(sat_o["maxEntries"], 32768)
        self.assertEqual(sat_o["evictions"], 0)
        self.assertEqual(sat_o["utilization_pct"], 75.0)

        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["code_cache_max_entries"]["baseline"], 24576)
        self.assertEqual(rows["code_cache_max_entries"]["optimized"], 32768)
        self.assertEqual(rows["code_cache_evictions"]["baseline"], 539)
        self.assertEqual(rows["code_cache_evictions"]["optimized"], 0)
        self.assertEqual(rows["code_cache_utilization_pct"]["baseline"], 100.0)
        self.assertEqual(rows["code_cache_utilization_pct"]["optimized"], 75.0)
        md_c = mod.format_compare_markdown(comp)
        self.assertIn("- code_cache_saturation: `entries=24576/24576, evictions=539, util=100.0%` -> `entries=24576/32768, evictions=0, util=75.0%`", md_c)

    def test_explorer_stage_dt_ms_non_debug_and_compare(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_XWAYLAND_READY=1 elapsed=6.00s",
                    "DXVK_WINESERVER_READY=1 elapsed=0.00s",
                    "EXPLORER_STAGE=rpcss dt_ms=42000",
                    "EXPLORER_STAGE=display_settings dt_ms=142000",
                    "EXPLORER_STAGE=work_area dt_ms=172000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=180000",
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=180.50s",
                ]
            )
        )
        es_b = base_rep["explorer_stages"]
        self.assertEqual(
            es_b["stage_dt_ms"],
            {"rpcss": 42000, "display_settings": 142000, "work_area": 172000, "desktop_loop": 180000},
        )
        self.assertEqual(es_b["timestamps_s"]["explorer_rpcss"], 42.0)
        self.assertEqual(es_b["timestamps_s"]["work_area"], 172.0)
        self.assertEqual(es_b["deltas_s"]["wineserver_to_rpcss"], 42.0)
        self.assertEqual(es_b["deltas_s"]["rpcss_to_display_settings"], 100.0)
        self.assertEqual(es_b["deltas_s"]["display_settings_to_work_area"], 30.0)
        self.assertEqual(es_b["deltas_s"]["work_area_to_desktop_loop"], 8.0)
        self.assertEqual(es_b["deltas_s"]["desktop_loop_to_explorer_ready"], 0.5)
        md_b = mod.format_markdown_report(base_rep)
        self.assertIn("- stage_dt_ms: `rpcss=42000ms, display_settings=142000ms, work_area=172000ms, desktop_loop=180000ms`", md_b)

        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_XWAYLAND_READY=1 elapsed=5.00s",
                    "DXVK_WINESERVER_READY=1 elapsed=0.00s",
                    "EXPLORER_STAGE=rpcss dt_ms=15000",
                    "EXPLORER_STAGE=display_settings dt_ms=55000",
                    "EXPLORER_STAGE=work_area dt_ms=65000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=68000",
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=68.20s",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_rpcss_s"]["baseline"], 42.0)
        self.assertEqual(rows["explorer_rpcss_s"]["optimized"], 15.0)
        self.assertEqual(rows["explorer_work_area_s"]["baseline"], 30.0)
        self.assertEqual(rows["explorer_work_area_s"]["optimized"], 10.0)
        self.assertEqual(rows["explorer_stage_rpcss_ms"]["baseline"], 42000)
        self.assertEqual(rows["explorer_stage_rpcss_ms"]["optimized"], 15000)
        self.assertEqual(rows["explorer_stage_desktop_loop_ms"]["baseline"], 180000)
        self.assertEqual(rows["explorer_stage_desktop_loop_ms"]["optimized"], 68000)

    def test_round1_to_round2_warm_cache_speedup_breakdown(self):
        cc_stats = [
            {"workerId": "w1", "round": 1, "phase": "live", "hits": 100, "misses": 900, "hydratedEntries": 400, "hitRate": 0.1},
            {"workerId": "w1", "round": 2, "phase": "live", "hits": 950, "misses": 50, "hydratedEntries": 24000, "hitRate": 0.95},
        ]
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_TIMING xwayland_s=6.0 explorer_s=200.0 app_s=400.0",
                    "Round 1: STARTUP_SPLIT_OK=1 ts_ms=400000 noop_ms=60000 win_ms=300000",
                    "Round 2: DXVK_TIMING xwayland_s=3.0 explorer_s=40.0 app_s=80.0",
                    "Round 2: STARTUP_SPLIT_OK=1 ts_ms=80000 noop_ms=12000 win_ms=50000",
                    f"CODE_CACHE_STATS: {json.dumps(cc_stats)}",
                ]
            )
        )
        sp = rep["round1_to_round2_speedup"]
        self.assertEqual(sp["explorer_s"]["r1"], 200.0)
        self.assertEqual(sp["explorer_s"]["r2"], 40.0)
        self.assertEqual(sp["explorer_s"]["speedup"], 5.0)
        self.assertEqual(sp["app_s"]["speedup"], 5.0)
        self.assertEqual(sp["noop_ms"]["r1"], 60000)
        self.assertEqual(sp["noop_ms"]["r2"], 12000)
        self.assertEqual(sp["noop_ms"]["speedup"], 5.0)
        self.assertEqual(sp["win_ms"]["r1"], 300000)
        self.assertEqual(sp["win_ms"]["r2"], 50000)
        self.assertEqual(sp["win_ms"]["speedup"], 6.0)
        self.assertEqual(sp["hit_rate"]["r1"], 0.1)
        self.assertEqual(sp["hit_rate"]["r2"], 0.95)
        self.assertEqual(sp["hydrated_entries"]["r1"], 400)
        self.assertEqual(sp["hydrated_entries"]["r2"], 24000)
        self.assertEqual(sp["misses"]["r1"], 900)
        self.assertEqual(sp["misses"]["r2"], 50)
        self.assertEqual(sp["misses"]["speedup"], 18.0)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Round 1 -> Round 2 Warm-Cache Speedup", md)
        self.assertIn("| `explorer_s` | 200.0s | 40.0s | -160.0000 | 5.0x |", md)
        self.assertIn("| `win_ms` | 300000ms | 50000ms | -250000 | 6.0x |", md)
        self.assertIn("| `hydrated_entries` | 400 | 24000 | +23600 | - |", md)

    def test_explorer_stage_ready_and_wow64_d3d_stage_draw(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=rpcss dt_ms=40000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=150000",
                    "EXPLORER_STAGE=ready dt_ms=150500",
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=150.50s",
                    "Round 1: [APP] WOW64_D3D9_STAGE=create_window dt_ms=10000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=draw dt_ms=25000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=calling_create_device dt_ms=50000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=80000",
                ]
            )
        )
        es = base_rep["explorer_stages"]
        self.assertEqual(es["stage_dt_ms"]["ready"], 150500)
        self.assertEqual(es["timestamps_s"]["explorer_ready"], 150.5)
        self.assertEqual(es["deltas_s"]["desktop_loop_to_explorer_ready"], 0.5)
        self.assertEqual(es["deltas_s"]["wineserver_to_explorer_ready"], 150.5)

        wds = base_rep["wow64_d3d_stage"]
        self.assertEqual(wds["d3d9"]["draw"]["dt_ms"], 25000)
        self.assertEqual(wds["d3d9"]["draw"]["delta_ms"], 15000)
        self.assertEqual(wds["d3d11"]["draw"]["dt_ms"], 80000)
        self.assertEqual(wds["d3d11"]["draw"]["delta_ms"], 30000)

        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=rpcss dt_ms=10000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=40000",
                    "EXPLORER_STAGE=ready dt_ms=40200",
                    "Round 1: [APP] WOW64_D3D11_STAGE=calling_create_device dt_ms=20000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=30000",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_ready_ms"]["baseline"], 150500)
        self.assertEqual(rows["explorer_stage_ready_ms"]["optimized"], 40200)
        self.assertEqual(rows["wow64_draw_ms"]["baseline"], 80000)
        self.assertEqual(rows["wow64_draw_ms"]["optimized"], 30000)

    def test_round1_to_round2_evictions_and_lazy_materialize_ms(self):
        cc_stats = [
            {"workerId": "w1", "round": 1, "phase": "live", "hits": 100, "misses": 900, "hydratedEntries": 400, "evictions": 500, "lazyMaterializeMs": 8000.0},
            {"workerId": "w1", "round": 2, "phase": "live", "hits": 950, "misses": 50, "hydratedEntries": 24000, "evictions": 25, "lazyMaterializeMs": 1000.0},
        ]
        rep = mod.parse_boot_log_text(f"CODE_CACHE_STATS: {json.dumps(cc_stats)}")
        sp = rep["round1_to_round2_speedup"]
        self.assertEqual(sp["code_cache_evictions"]["r1"], 500)
        self.assertEqual(sp["code_cache_evictions"]["r2"], 25)
        self.assertEqual(sp["code_cache_evictions"]["delta"], -475)
        self.assertEqual(sp["code_cache_evictions"]["speedup"], 20.0)
        self.assertEqual(sp["lazy_materialize_ms"]["r1"], 8000.0)
        self.assertEqual(sp["lazy_materialize_ms"]["r2"], 1000.0)
        self.assertEqual(sp["lazy_materialize_ms"]["delta"], -7000.0)
        self.assertEqual(sp["lazy_materialize_ms"]["speedup"], 8.0)

        md = mod.format_markdown_report(rep)
        self.assertIn("| `code_cache_evictions` | 500 | 25 | -475 | 20.0x |", md)
        self.assertIn("| `lazy_materialize_ms` | 8000.0ms | 1000.0ms | -7000.0000 | 8.0x |", md)

    def test_wow64_d3d_stage_draw_deltas_and_d3d9_d3d11_tables(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D9_STAGE=create_swapchain dt_ms=10000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=draw dt_ms=15000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=present dt_ms=18500",
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=20000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=27000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=31000",
                ]
            )
        )
        wds = rep["wow64_d3d_stage"]
        self.assertEqual(wds["d3d9"]["draw"]["create_swapchain_to_draw_ms"], 5000)
        self.assertEqual(wds["d3d9"]["present"]["draw_to_present_ms"], 3500)
        self.assertEqual(wds["d3d11"]["draw"]["create_swapchain_to_draw_ms"], 7000)
        self.assertEqual(wds["d3d11"]["present"]["draw_to_present_ms"], 4000)

        md = mod.format_markdown_report(rep)
        self.assertIn("#### WoW64 d3d9 Stage Timings", md)
        self.assertIn("- d3d9_draw_deltas_ms: create_swapchain->draw=`5000`, draw->present=`3500`", md)
        self.assertIn("#### WoW64 d3d11 Stage Timings", md)
        self.assertIn("- d3d11_draw_deltas_ms: create_swapchain->draw=`7000`, draw->present=`4000`", md)
        self.assertIn("| `draw` | 15000 | 5000 | - |", md)
        self.assertIn("| `present` | 31000 | 4000 | - |", md)

    def test_compare_wow64_d3d_stage_d3d9_and_d3d11_draw_present(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D9_STAGE=create_swapchain dt_ms=10000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=draw dt_ms=15000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=present dt_ms=18500",
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=20000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=27000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=31000",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D9_STAGE=create_swapchain dt_ms=4000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=draw dt_ms=6000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=present dt_ms=7000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=8000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=11000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=12500",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["wow64_draw_ms"]["baseline"], 27000)
        self.assertEqual(rows["wow64_draw_ms"]["optimized"], 11000)
        self.assertEqual(rows["wow64_present_ms"]["baseline"], 31000)
        self.assertEqual(rows["wow64_present_ms"]["optimized"], 12500)
        self.assertEqual(rows["wow64_d3d9_draw_ms"]["baseline"], 15000)
        self.assertEqual(rows["wow64_d3d9_draw_ms"]["optimized"], 6000)
        self.assertEqual(rows["wow64_d3d9_present_ms"]["baseline"], 18500)
        self.assertEqual(rows["wow64_d3d9_present_ms"]["optimized"], 7000)
        self.assertEqual(rows["wow64_d3d11_draw_ms"]["baseline"], 27000)
        self.assertEqual(rows["wow64_d3d11_draw_ms"]["optimized"], 11000)
        self.assertEqual(rows["wow64_d3d11_present_ms"]["baseline"], 31000)
        self.assertEqual(rows["wow64_d3d11_present_ms"]["optimized"], 12500)

        md = mod.format_compare_markdown(comp)
        self.assertIn("- wow64_d3d_stage: `d3d9(create_swapchain=10000ms, draw=15000ms, present=18500ms); d3d11(create_swapchain=20000ms, draw=27000ms, present=31000ms)` -> `d3d9(create_swapchain=4000ms, draw=6000ms, present=7000ms); d3d11(create_swapchain=8000ms, draw=11000ms, present=12500ms)`", md)

    def test_sample_hotspots_and_slow_sys_top5_pct_share_columns(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[fex-slow-sys] tid=10 sys=0 ms=750 mod=libc.so.6",
                    "[fex-slow-sys] tid=10 sys=202 ms=250 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=1000 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=1000 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=1000 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=1000 mod=win32u.so",
                ]
            )
        )
        md = mod.format_markdown_report(rep)
        self.assertIn("| sys | ms | count | max_ms | pct% |", md)
        self.assertIn("| 0 | 750 | 1 | 750 | 75.0% |", md)
        self.assertIn("| 202 | 250 | 1 | 250 | 25.0% |", md)
        self.assertIn("| module | hits | dt_ms | pct% |", md)
        self.assertIn("| `ntdll.so` | 3 | 3000 | 75.0% |", md)
        self.assertIn("| `win32u.so` | 1 | 1000 | 25.0% |", md)

        empty_md = mod.format_markdown_report(mod.parse_boot_log_text(""))
        self.assertIn("| - | 0 | 0 | 0 | 0.0% |", empty_md)
        self.assertIn("| (none) | 0 | 0 | 0.0% |", empty_md)
        self.assertNotIn("### Profile Bottlenecks", empty_md)

    def test_profile_bottlenecks_summary_section(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_XWAYLAND_READY=1 elapsed=2.00s",
                    "DXVK_WINESERVER_READY=1 elapsed=0.50s",
                    "EXPLORER_STAGE=rpcss dt_ms=4500",
                    "EXPLORER_STAGE=desktop_loop dt_ms=7000",
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=8.50s",
                    "[fex-slow-sys] tid=10 sys=0 ms=500 mod=libc.so.6",
                    "[fex-slow-sys] tid=10 sys=202 ms=300 mod=ntdll.so",
                    "[fex-slow-sys] tid=10 sys=1 ms=150 mod=libc.so.6",
                    "[fex-slow-sys] tid=10 sys=999 ms=50 mod=win32u.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=400 mod=win32u.so",
                    "[fex-sample] tid=10 dt_ms=400 mod=win32u.so",
                    "[fex-sample] tid=10 dt_ms=400 mod=win32u.so",
                    "[fex-sample] tid=10 dt_ms=300 mod=kernel32.dll",
                    "[fex-sample] tid=10 dt_ms=300 mod=kernel32.dll",
                    "[fex-sample] tid=10 dt_ms=100 mod=gdi32.dll",
                ]
            )
        )
        pb = rep["profile_bottlenecks"]
        self.assertEqual([h["module"] for h in pb["top_sample_hotspots"]], ["ntdll.so", "win32u.so", "kernel32.dll"])
        self.assertEqual([h["pct"] for h in pb["top_sample_hotspots"]], [40.0, 30.0, 20.0])
        self.assertEqual([s["sys"] for s in pb["top_slow_syscalls"]], ["0", "202", "1"])
        self.assertEqual([s["pct"] for s in pb["top_slow_syscalls"]], [50.0, 30.0, 15.0])
        self.assertIsNotNone(pb["explorer_stages_deltas_s"])
        self.assertEqual(pb["explorer_stages_deltas_s"]["desktop_loop_to_explorer_ready"], 1.5)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Profile Bottlenecks", md)
        self.assertIn(
            "- top_sample_hotspots: `ntdll.so` (4 hits, 2000ms, 40.0%), `win32u.so` (3 hits, 1200ms, 30.0%), `kernel32.dll` (2 hits, 600ms, 20.0%)",
            md,
        )
        self.assertNotIn("`gdi32.dll` (1 hits", md)
        self.assertIn(
            "- top_slow_syscalls: `0(read)` (500ms, 1x, 50.0%), `202(futex)` (300ms, 1x, 30.0%), `1(write)` (150ms, 1x, 15.0%)",
            md,
        )
        self.assertNotIn("`999` (50ms", md)
        self.assertIn("- explorer_stages_deltas_s:", md)
        self.assertIn("desktop_loop_to_explorer_ready=`1.5s`", md)

        no_es_rep = mod.parse_boot_log_text("[fex-sample] tid=10 dt_ms=100 mod=ntdll.so\n")
        no_es_md = mod.format_markdown_report(no_es_rep)
        self.assertIn("### Profile Bottlenecks", no_es_md)
        self.assertNotIn("- explorer_stages_deltas_s:", no_es_md)

    def test_compare_startup_split_and_profile_bottlenecks(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=12.50s",
                    "STARTUP_SPLIT_OK=1 ts_ms=18000 noop_ms=1200 win_ms=4200",
                    "[fex-slow-sys] tid=10 sys=0 ms=600 mod=libc.so.6",
                    "[fex-slow-sys] tid=10 sys=202 ms=400 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=500 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=200 mod=win32u.so",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=6.25s",
                    "STARTUP_SPLIT_OK=1 ts_ms=9000 noop_ms=800 win_ms=2000",
                    "[fex-slow-sys] tid=10 sys=202 ms=250 mod=ntdll.so",
                    "[fex-sample] tid=10 dt_ms=300 mod=win32u.so",
                    "[fex-sample] tid=10 dt_ms=300 mod=win32u.so",
                    "[fex-sample] tid=10 dt_ms=100 mod=ntdll.so",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["startup_split_explorer_s"]["baseline"], 12.5)
        self.assertEqual(rows["startup_split_explorer_s"]["optimized"], 6.25)
        self.assertEqual(rows["startup_split_pe_win_ms"]["baseline"], 3000)
        self.assertEqual(rows["startup_split_pe_win_ms"]["optimized"], 1200)
        self.assertEqual(rows["startup_split_pe_win_ms"]["delta"], -1800)

        pb_c = comp["profile_bottlenecks"]
        self.assertEqual(pb_c["baseline"]["top_sample_hotspot"]["module"], "ntdll.so")
        self.assertEqual(pb_c["baseline"]["top_sample_hotspot"]["pct"], 75.0)
        self.assertEqual(pb_c["optimized"]["top_sample_hotspot"]["module"], "win32u.so")
        self.assertEqual(pb_c["optimized"]["top_sample_hotspot"]["pct"], 66.7)
        self.assertEqual(pb_c["baseline"]["slow_sys_total_ms"], 1000)
        self.assertEqual(pb_c["optimized"]["slow_sys_total_ms"], 250)
        self.assertEqual(pb_c["slow_sys_total_ms_delta"], -750)

        md = mod.format_compare_markdown(comp)
        self.assertIn("explorer_s=12.5, noop_ms=1200, win_ms=4200, pe_win_ms=3000", md)
        self.assertIn("explorer_s=6.25, noop_ms=800, win_ms=2000, pe_win_ms=1200", md)
        self.assertIn("### Profile Bottlenecks", md)
        self.assertIn("- top_sample_hotspot: `ntdll.so` (3 hits, 1500ms, 75.0%) -> `win32u.so` (2 hits, 600ms, 66.7%)", md)
        self.assertIn("- slow_sys_total_ms: `1000ms` -> `250ms` (delta `-750ms`)", md)

    def test_profile_bottlenecks_syscall_dense_and_eexist_retries(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "[fex-sample] tid=81 dt_ms=100 mod=libc.so.6 reason=0 steps=1000 sys_cnt=100",
                    "[fex-sample] tid=81 dt_ms=500 mod=libc.so.6 reason=1 sys=14 steps=1400 sys_cnt=465",
                    "[fex-sample] tid=85 dt_ms=200 mod=ntdll.so reason=0 steps=2000 sys_cnt=200",
                    "[fex-sample] tid=85 dt_ms=250 mod=ntdll.so reason=1 sys=202 steps=2200 sys_cnt=350",
                    "[fex-mmap] tid=81 err=-17 mod=libc.so.6",
                    "[fex-mmap] tid=85 err=-17 mod=ntdll.so",
                ]
            )
        )
        pb = rep["profile_bottlenecks"]
        self.assertEqual(pb["eexist_retries_total"], 2)
        self.assertEqual(pb["top_syscall_dense"]["tid"], "81")
        self.assertEqual(pb["top_syscall_dense"]["sys"], "14")
        self.assertEqual(pb["top_syscall_dense"]["name"], "rt_sigprocmask")
        self.assertEqual(pb["top_syscall_dense"]["dt_ms"], 500)
        self.assertEqual(pb["top_syscall_dense"]["sys_delta"], 365)
        self.assertEqual(pb["top_syscall_dense"]["ms_per_sys"], round(500 / 365, 2))

        md = mod.format_markdown_report(rep)
        self.assertIn("### Profile Bottlenecks", md)
        self.assertIn(
            f"- top_syscall_dense: tid=81 `14(rt_sigprocmask)` mod=`libc.so.6` (dt_ms=500ms, sys_delta=365, ms_per_sys={round(500 / 365, 2)})",
            md,
        )
        self.assertIn("- eexist_retries_total: `2`", md)

        zero_rep = mod.parse_boot_log_text("[fex-sample] tid=10 dt_ms=50 mod=ntdll.so\n")
        self.assertIsNone(zero_rep["profile_bottlenecks"]["top_syscall_dense"])
        self.assertEqual(zero_rep["profile_bottlenecks"]["eexist_retries_total"], 0)
        zero_md = mod.format_markdown_report(zero_rep)
        self.assertNotIn("- top_syscall_dense:", zero_md)
        self.assertNotIn("- eexist_retries_total:", zero_md)

    def test_startup_split_multi_round_win_stages_delta_and_speedup(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: STARTUP_SPLIT_OK=1 ts_ms=10000 noop_ms=1000 win_ms=4000",
                    "Round 1: SPLIT_WIN_STAGE=load_user32 dt_ms=1200 total_ms=1200",
                    "Round 1: SPLIT_WIN_STAGE=register_class dt_ms=100 total_ms=1300",
                    "Round 1: SPLIT_WIN_STAGE=create_window dt_ms=800 total_ms=2100",
                    "Round 1: SPLIT_WIN_STAGE=first_msg dt_ms=400 total_ms=2500",
                    "Round 1: SPLIT_WIN_STAGE=before_exit dt_ms=50 total_ms=2550",
                    "Round 2: STARTUP_SPLIT_OK=1 ts_ms=20000 noop_ms=500 win_ms=1500",
                    "Round 2: SPLIT_WIN_STAGE=load_user32 dt_ms=300 total_ms=300",
                    "Round 2: SPLIT_WIN_STAGE=register_class dt_ms=50 total_ms=350",
                    "Round 2: SPLIT_WIN_STAGE=create_window dt_ms=400 total_ms=750",
                    "Round 2: SPLIT_WIN_STAGE=first_msg dt_ms=100 total_ms=850",
                    "Round 2: SPLIT_WIN_STAGE=before_exit dt_ms=25 total_ms=875",
                ]
            )
        )
        sp = rep["startup_split"]
        self.assertEqual(sp["win_stages_by_round"]["1"]["load_user32"]["dt_ms"], 1200)
        self.assertEqual(sp["win_stages_by_round"]["2"]["load_user32"]["dt_ms"], 300)
        r12 = {r["stage"]: r for r in sp["win_stages_r1_vs_r2"]}
        self.assertEqual(r12["load_user32"]["delta_ms"], -900)
        self.assertEqual(r12["load_user32"]["speedup"], 4.0)
        self.assertEqual(r12["create_window"]["delta_ms"], -400)
        self.assertEqual(r12["create_window"]["speedup"], 2.0)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Startup Split", md)
        self.assertIn("#### Startup Split `win_stages` (Round 1 -> Round 2)", md)
        self.assertIn("| `load_user32` | 1200ms | 300ms | -900ms | 4.0x |", md)
        self.assertIn("| `register_class` | 100ms | 50ms | -50ms | 2.0x |", md)
        self.assertIn("| `create_window` | 800ms | 400ms | -400ms | 2.0x |", md)
        self.assertIn("| `first_msg` | 400ms | 100ms | -300ms | 4.0x |", md)
        self.assertIn("| `before_exit` | 50ms | 25ms | -25ms | 2.0x |", md)

        single_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "STARTUP_SPLIT_OK=1 ts_ms=10000 noop_ms=1000 win_ms=4000",
                    "SPLIT_WIN_STAGE=load_user32 dt_ms=1200 total_ms=1200",
                ]
            )
        )
        self.assertIsNone(single_rep["startup_split"]["win_stages_r1_vs_r2"])
        self.assertNotIn("#### Startup Split `win_stages` (Round 1 -> Round 2)", mod.format_markdown_report(single_rep))

    def test_compare_multi_round_win_stages_r1_vs_r2_and_r1_to_r2(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_EXPLORER_READY=1 elapsed=20.00s",
                    "Round 1: STARTUP_SPLIT_OK=1 ts_ms=25000 noop_ms=1000 win_ms=4000",
                    "Round 1: SPLIT_WIN_STAGE=create_window dt_ms=800 total_ms=2000",
                    "Round 1: SPLIT_WIN_STAGE=first_msg dt_ms=400 total_ms=2400",
                    "Round 1: SPLIT_WIN_STAGE=before_exit dt_ms=100 total_ms=2500",
                    "Round 2: DXVK_EXPLORER_READY=1 elapsed=10.00s",
                    "Round 2: STARTUP_SPLIT_OK=1 ts_ms=40000 noop_ms=500 win_ms=2000",
                    "Round 2: SPLIT_WIN_STAGE=create_window dt_ms=400 total_ms=1000",
                    "Round 2: SPLIT_WIN_STAGE=first_msg dt_ms=200 total_ms=1200",
                    "Round 2: SPLIT_WIN_STAGE=before_exit dt_ms=50 total_ms=1250",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_EXPLORER_READY=1 elapsed=12.00s",
                    "Round 1: STARTUP_SPLIT_OK=1 ts_ms=15000 noop_ms=800 win_ms=3000",
                    "Round 1: SPLIT_WIN_STAGE=create_window dt_ms=600 total_ms=1500",
                    "Round 1: SPLIT_WIN_STAGE=first_msg dt_ms=300 total_ms=1800",
                    "Round 1: SPLIT_WIN_STAGE=before_exit dt_ms=60 total_ms=1860",
                    "Round 2: DXVK_EXPLORER_READY=1 elapsed=4.00s",
                    "Round 2: STARTUP_SPLIT_OK=1 ts_ms=25000 noop_ms=400 win_ms=1000",
                    "Round 2: SPLIT_WIN_STAGE=create_window dt_ms=200 total_ms=600",
                    "Round 2: SPLIT_WIN_STAGE=first_msg dt_ms=100 total_ms=700",
                    "Round 2: SPLIT_WIN_STAGE=before_exit dt_ms=20 total_ms=720",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["win_stage_r2_create_window_ms"]["delta"], -200)
        self.assertEqual(rows["win_stage_r2_first_msg_ms"]["delta"], -100)
        self.assertEqual(rows["win_stage_r2_before_exit_ms"]["delta"], -30)

        ws_comp = {r["stage"]: r for r in comp["win_stages_r1_vs_r2"]}
        self.assertEqual(ws_comp["create_window"]["baseline_speedup"], 2.0)
        self.assertEqual(ws_comp["create_window"]["optimized_speedup"], 3.0)
        self.assertEqual(ws_comp["create_window"]["r2_delta_ms"], -200)

        r12 = comp["r1_to_r2"]
        self.assertEqual(r12["noop_ms"]["baseline_speedup"], 2.0)
        self.assertEqual(r12["noop_ms"]["optimized_speedup"], 2.0)
        self.assertEqual(r12["win_ms"]["baseline_speedup"], 2.0)
        self.assertEqual(r12["win_ms"]["optimized_speedup"], 3.0)

        md = mod.format_compare_markdown(comp)
        self.assertIn("### `win_stages` Round 1 -> Round 2 Comparison", md)
        self.assertIn("| `create_window` | 800ms -> 400ms (2.0x) | 600ms -> 200ms (3.0x) | -200ms |", md)
        self.assertIn("| `first_msg` | 400ms -> 200ms (2.0x) | 300ms -> 100ms (3.0x) | -100ms |", md)
        self.assertIn("| `before_exit` | 100ms -> 50ms (2.0x) | 60ms -> 20ms (3.0x) | -30ms |", md)
        self.assertIn("### Round 1 -> Round 2 Speedup Comparison", md)
        self.assertIn("| `win_ms` | 4000ms -> 2000ms (2.0x) | 3000ms -> 1000ms (3.0x) |", md)

    def test_explorer_stage_round_prefixed_deltas_and_markdown(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_XWAYLAND_READY=1 elapsed=2.00s",
                    "Round 1: DXVK_WINESERVER_READY=1 elapsed=0.50s",
                    "Round 1: EXPLORER_STAGE=rpcss dt_ms=4500",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=6000",
                    "Round 1: EXPLORER_STAGE=work_area dt_ms=6500",
                    "Round 1: EXPLORER_STAGE=desktop_loop dt_ms=7000",
                    "Round 1: DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=8.50s",
                    "Round 2: DXVK_XWAYLAND_READY=1 elapsed=1.00s",
                    "Round 2: DXVK_WINESERVER_READY=1 elapsed=0.20s",
                    "Round 2: EXPLORER_STAGE=rpcss dt_ms=1500",
                    "Round 2: EXPLORER_STAGE=display_settings dt_ms=2000",
                    "Round 2: EXPLORER_STAGE=work_area dt_ms=2200",
                    "Round 2: EXPLORER_STAGE=desktop_loop dt_ms=2500",
                    "Round 2: DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=3.00s",
                ]
            )
        )
        es = rep["explorer_stages"]
        self.assertEqual(es["deltas_s"]["wineserver_to_rpcss"], 4.5)
        self.assertEqual(es["deltas_s"]["rpcss_to_display_settings"], 1.5)
        self.assertEqual(es["deltas_s"]["display_settings_to_work_area"], 0.5)
        self.assertEqual(es["deltas_s"]["work_area_to_desktop_loop"], 0.5)
        self.assertEqual(es["deltas_s"]["desktop_loop_to_explorer_ready"], 1.5)
        self.assertEqual(es["stage_dt_ms_by_round"]["1"]["rpcss"], 4500)
        self.assertEqual(es["stage_dt_ms_by_round"]["2"]["rpcss"], 1500)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Profile Bottlenecks", md)
        self.assertIn("- explorer_stages_deltas_s:", md)
        self.assertIn("desktop_loop_to_explorer_ready=`1.5s`", md)
        self.assertIn("### Explorer Startup Stage Breakdown", md)
        self.assertIn("desktop_loop->ready=`1.5`", md)
        self.assertIn("- stage_dt_ms_by_round: `Round 1(rpcss=4500ms, display_settings=6000ms, work_area=6500ms, desktop_loop=7000ms); Round 2(rpcss=1500ms, display_settings=2000ms, work_area=2200ms, desktop_loop=2500ms)`", md)

    def test_compare_wow64_d3d11_pre_call_and_d3d_stage_deltas(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D11_STAGE=load_dxgi ok=1",
                    "Round 1: [APP] WOW64_D3D11_STAGE=load_winevulkan ok=0 err=126",
                    "Round 1: [APP] WOW64_D3D11_STAGE=dxgi_factory ok=0 hr=0x887a0004 adapters=0",
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=10000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=17000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=21000",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D11_STAGE=load_dxgi ok=1",
                    "Round 1: [APP] WOW64_D3D11_STAGE=load_winevulkan ok=1",
                    "Round 1: [APP] WOW64_D3D11_STAGE=dxgi_factory ok=1 hr=0x0 adapters=1",
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=4000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=6500",
                    "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=8000",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["wow64_d3d11_create_swapchain_to_draw_ms"]["baseline"], 7000)
        self.assertEqual(rows["wow64_d3d11_create_swapchain_to_draw_ms"]["optimized"], 2500)
        self.assertEqual(rows["wow64_d3d11_create_swapchain_to_draw_ms"]["delta"], -4500)
        self.assertEqual(rows["wow64_d3d11_draw_to_present_ms"]["baseline"], 4000)
        self.assertEqual(rows["wow64_d3d11_draw_to_present_ms"]["optimized"], 1500)
        self.assertEqual(rows["wow64_d3d11_draw_to_present_ms"]["delta"], -2500)

        pc_c = comp["wow64_d3d11_pre_call"]["stages"]
        self.assertTrue(pc_c["load_dxgi"]["baseline_ok"])
        self.assertFalse(pc_c["load_winevulkan"]["baseline_ok"])
        self.assertTrue(pc_c["load_winevulkan"]["optimized_ok"])
        self.assertEqual(pc_c["dxgi_factory"]["baseline_adapters"], 0)
        self.assertEqual(pc_c["dxgi_factory"]["optimized_adapters"], 1)

        md = mod.format_compare_markdown(comp)
        self.assertIn(
            "- wow64_d3d_stage_deltas: `d3d11(create_swapchain->draw=7000ms, draw->present=4000ms)` -> `d3d11(create_swapchain->draw=2500ms, draw->present=1500ms)`",
            md,
        )
        self.assertIn(
            "- wow64_d3d11_pre_call: `load_dxgi=ok, load_winevulkan=FAIL(err=126), dxgi_factory=FAIL(hr=0x887a0004,adapters=0)` -> `load_dxgi=ok, load_winevulkan=ok, dxgi_factory=ok(hr=0x0,adapters=1)`",
            md,
        )

    def test_explorer_stages_r1_vs_r2_table_and_compare_reports(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: EXPLORER_STAGE=rpcss dt_ms=4500",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=6000",
                    "Round 1: EXPLORER_STAGE=work_area dt_ms=6500",
                    "Round 1: EXPLORER_STAGE=desktop_loop dt_ms=7000",
                    "Round 1: EXPLORER_STAGE=ready dt_ms=8000",
                    "Round 2: EXPLORER_STAGE=rpcss dt_ms=1500",
                    "Round 2: EXPLORER_STAGE=display_settings dt_ms=2000",
                    "Round 2: EXPLORER_STAGE=work_area dt_ms=2500",
                    "Round 2: EXPLORER_STAGE=desktop_loop dt_ms=2800",
                    "Round 2: EXPLORER_STAGE=ready dt_ms=3200",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: EXPLORER_STAGE=rpcss dt_ms=3000",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=4000",
                    "Round 1: EXPLORER_STAGE=work_area dt_ms=4200",
                    "Round 1: EXPLORER_STAGE=desktop_loop dt_ms=4500",
                    "Round 1: EXPLORER_STAGE=ready dt_ms=5000",
                    "Round 2: EXPLORER_STAGE=rpcss dt_ms=1000",
                    "Round 2: EXPLORER_STAGE=display_settings dt_ms=1200",
                    "Round 2: EXPLORER_STAGE=work_area dt_ms=1250",
                    "Round 2: EXPLORER_STAGE=desktop_loop dt_ms=1400",
                    "Round 2: EXPLORER_STAGE=ready dt_ms=1600",
                ]
            )
        )
        r12_single = {r["stage"]: r for r in base_rep["explorer_stages"]["r1_vs_r2"]}
        self.assertEqual(r12_single["rpcss"]["delta_ms"], -3000)
        self.assertEqual(r12_single["rpcss"]["speedup"], 3.0)
        self.assertEqual(r12_single["ready"]["delta_ms"], -4800)
        self.assertEqual(r12_single["ready"]["speedup"], 2.5)

        single_md = mod.format_markdown_report(base_rep)
        self.assertIn("#### Explorer Stages (Round 1 -> Round 2)", single_md)
        self.assertIn("| `rpcss` | 4500ms | 1500ms | -3000ms | 3.0x |", single_md)
        self.assertIn("| `ready` | 8000ms | 3200ms | -4800ms | 2.5x |", single_md)

        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_r2_rpcss_ms"]["delta"], -500)
        self.assertEqual(rows["explorer_stage_r2_ready_ms"]["delta"], -1600)

        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("- explorer_stage_dt_ms:", comp_md)
        self.assertIn("### Explorer Stages Round 1 -> Round 2 Comparison", comp_md)
        self.assertIn("| `rpcss` | 4500ms -> 1500ms (3.0x) | 3000ms -> 1000ms (3.0x) | -500ms |", comp_md)
        self.assertIn("| `ready` | 8000ms -> 3200ms (2.5x) | 5000ms -> 1600ms (3.12x) | -1600ms |", comp_md)

    def test_incomplete_multi_round_partial_explorer_and_win_stages(self):
        r1_only = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: EXPLORER_STAGE=rpcss dt_ms=4000",
                    "Round 1: STARTUP_SPLIT_OK=1 ts_ms=9000 noop_ms=1000 win_ms=3000",
                    "Round 1: SPLIT_WIN_STAGE=create_window dt_ms=700 total_ms=1500",
                ]
            )
        )
        self.assertIsNone(r1_only["explorer_stages"]["r1_vs_r2"])
        self.assertIsNone(r1_only["startup_split"]["win_stages_r1_vs_r2"])

        partial_r2 = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: EXPLORER_STAGE=rpcss dt_ms=4000",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=5500",
                    "Round 1: EXPLORER_STAGE=ready dt_ms=7000",
                    "Round 1: SPLIT_WIN_STAGE=load_user32 dt_ms=1200 total_ms=1200",
                    "Round 1: SPLIT_WIN_STAGE=create_window dt_ms=800 total_ms=2000",
                    "Round 2: EXPLORER_STAGE=rpcss dt_ms=1000",
                    "Round 2: EXPLORER_STAGE=ready dt_ms=0",
                    "Round 2: SPLIT_WIN_STAGE=create_window dt_ms=0 total_ms=500",
                ]
            )
        )
        es_r12 = {r["stage"]: r for r in partial_r2["explorer_stages"]["r1_vs_r2"]}
        self.assertEqual(es_r12["rpcss"]["speedup"], 4.0)
        self.assertIsNone(es_r12["display_settings"]["r2_ms"])
        self.assertIsNone(es_r12["display_settings"]["delta_ms"])
        self.assertIsNone(es_r12["display_settings"]["speedup"])
        self.assertEqual(es_r12["ready"]["r2_ms"], 0)
        self.assertEqual(es_r12["ready"]["delta_ms"], -7000)
        self.assertIsNone(es_r12["ready"]["speedup"])

        ws_r12 = {r["stage"]: r for r in partial_r2["startup_split"]["win_stages_r1_vs_r2"]}
        self.assertIsNone(ws_r12["load_user32"]["r2_ms"])
        self.assertIsNone(ws_r12["load_user32"]["speedup"])
        self.assertEqual(ws_r12["create_window"]["r2_ms"], 0)
        self.assertEqual(ws_r12["create_window"]["delta_ms"], -800)
        self.assertIsNone(ws_r12["create_window"]["speedup"])

        partial_md = mod.format_markdown_report(partial_r2)
        self.assertIn("| `display_settings` | 5500ms | - | - | - |", partial_md)
        self.assertIn("| `ready` | 7000ms | 0ms | -7000ms | - |", partial_md)
        self.assertIn("| `load_user32` | 1200ms | - | - | - |", partial_md)
        self.assertIn("| `create_window` | 800ms | 0ms | -800ms | - |", partial_md)

        comp = mod.compare_reports(partial_r2, r1_only)
        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("| `display_settings` | 5500ms -> - | - | - |", comp_md)
        self.assertIn("| `create_window` | 800ms -> 0ms | - | - |", comp_md)

    def test_compare_d3d9_vs_d3d11_draw_and_minigame_telemetry(self):
        d3d9_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D9_STAGE=create_swapchain dt_ms=5000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=draw dt_ms=8000",
                    "Round 1: [APP] WOW64_D3D9_STAGE=present dt_ms=9500",
                ]
            )
        )
        d3d11_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=4000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=6000",
                    "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=7000",
                ]
            )
        )
        d3d_comp = mod.compare_reports(d3d9_rep, d3d11_rep)
        d3d_rows = {r["metric"]: r for r in d3d_comp["rows"]}
        self.assertEqual(d3d_rows["wow64_d3d9_create_swapchain_to_draw_ms"]["baseline"], 3000)
        self.assertIsNone(d3d_rows["wow64_d3d9_create_swapchain_to_draw_ms"]["optimized"])
        self.assertEqual(d3d_rows["wow64_d3d11_create_swapchain_to_draw_ms"]["optimized"], 2000)
        d3d_md = mod.format_compare_markdown(d3d_comp)
        self.assertIn("- wow64_d3d_stage: `d3d9(create_swapchain=5000ms, draw=8000ms, present=9500ms)` -> `d3d11(create_swapchain=4000ms, draw=6000ms, present=7000ms)`", d3d_md)
        self.assertIn("- wow64_d3d_stage_deltas: `d3d9(create_swapchain->draw=3000ms, draw->present=1500ms)` -> `d3d11(create_swapchain->draw=2000ms, draw->present=1000ms)`", d3d_md)

        mg_base = mod.parse_boot_log_text(
            "\n".join(
                [
                    "MINIGAME_FRAME_STATE=init",
                    "MINIGAME_FRAME_STATE=ready",
                    "MINIGAME_INPUT_DELTA=key:0",
                    "MINIGAME_PIXEL_CHANGE=0",
                ]
            )
        )
        mg_opt = mod.parse_boot_log_text(
            "\n".join(
                [
                    "MINIGAME_FRAME_STATE=init",
                    "MINIGAME_FRAME_STATE=ready",
                    "MINIGAME_FRAME_STATE=active",
                    "MINIGAME_INPUT_DELTA=key:2",
                    "MINIGAME_PIXEL_CHANGE=1",
                ]
            )
        )
        mg_comp = mod.compare_reports(mg_base, mg_opt)
        mg_rows = {r["metric"]: r for r in mg_comp["rows"]}
        self.assertEqual(mg_rows["minigame_distinct_frame_states"]["baseline"], 2)
        self.assertEqual(mg_rows["minigame_distinct_frame_states"]["optimized"], 3)
        self.assertEqual(mg_rows["minigame_pixel_change"]["baseline"], 0)
        self.assertEqual(mg_rows["minigame_pixel_change"]["optimized"], 1)
        mg_md = mod.format_compare_markdown(mg_comp)
        self.assertIn(
            "- minigame_telemetry: `frame_states=2(init,ready), input_deltas=1(key:0), pixel_change=False(0)` -> `frame_states=3(init,ready,active), input_deltas=1(key:2), pixel_change=True(1)`",
            mg_md,
        )

    def test_compare_code_cache_summary_json_hit_rate_misses_evictions_packed_rebuilds(self):
        base_rep = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 12.0, "app_s": 18.0},
                "codeCacheSummary": {
                    "hitRate": 0.72,
                    "misses": 4200,
                    "entries": 24576,
                    "maxEntries": 24576,
                    "evictions": 339,
                },
                "hostHydrateStats": {
                    "requests": 2,
                    "idbReads": 24576,
                    "sharedHits": 1200,
                    "lastRowCount": 24576,
                    "lastHydrateMs": 450,
                    "packedRebuilds": 9,
                },
            }
        )
        opt_rep = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 6.0, "app_s": 9.0},
                "codeCacheSummary": {
                    "hitRate": 0.96,
                    "misses": 320,
                    "entries": 26000,
                    "maxEntries": 32768,
                    "evictions": 0,
                },
                "hostHydrateStats": {
                    "requests": 1,
                    "idbReads": 26000,
                    "sharedHits": 8000,
                    "lastRowCount": 26000,
                    "lastHydrateMs": 120,
                    "packedRebuilds": 1,
                },
            }
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["code_cache_hit_rate"]["baseline"], 0.72)
        self.assertEqual(rows["code_cache_hit_rate"]["optimized"], 0.96)
        self.assertEqual(rows["code_cache_misses"]["baseline"], 4200)
        self.assertEqual(rows["code_cache_misses"]["optimized"], 320)
        self.assertEqual(rows["code_cache_evictions"]["baseline"], 339)
        self.assertEqual(rows["code_cache_evictions"]["optimized"], 0)
        self.assertEqual(rows["code_cache_packed_rebuilds"]["baseline"], 9)
        self.assertEqual(rows["code_cache_packed_rebuilds"]["optimized"], 1)

        cc = comp["code_cache"]
        self.assertEqual(cc["baseline"]["hit_rate"], 0.72)
        self.assertEqual(cc["baseline"]["misses"], 4200)
        self.assertEqual(cc["baseline"]["evictions"], 339)
        self.assertEqual(cc["baseline"]["packed_rebuilds"], 9)
        self.assertEqual(cc["optimized"]["hit_rate"], 0.96)
        self.assertEqual(cc["optimized"]["misses"], 320)
        self.assertEqual(cc["optimized"]["evictions"], 0)
        self.assertEqual(cc["optimized"]["packed_rebuilds"], 1)

        md = mod.format_compare_markdown(comp)
        self.assertIn(
            "- code_cache: `hit_rate=0.72, misses=4200, evictions=339, packed_rebuilds=9` -> `hit_rate=0.96, misses=320, evictions=0, packed_rebuilds=1`",
            md,
        )

    def test_compare_single_round_explorer_stages_wow64_and_minigame(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_XWAYLAND_READY=1 elapsed=2.00s",
                    "DXVK_WINESERVER_READY=1 elapsed=0.50s",
                    "EXPLORER_STAGE=rpcss dt_ms=4000",
                    "EXPLORER_STAGE=display_settings dt_ms=6000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=9000",
                    "EXPLORER_STAGE=ready dt_ms=10000",
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=10.00s",
                    "WOW64_D3D11_STAGE=draw dt_ms=15000",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_XWAYLAND_READY=1 elapsed=1.00s",
                    "DXVK_WINESERVER_READY=1 elapsed=0.25s",
                    "EXPLORER_STAGE=rpcss dt_ms=2000",
                    "EXPLORER_STAGE=display_settings dt_ms=3000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=4500",
                    "EXPLORER_STAGE=ready dt_ms=5000",
                    "DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=5.00s",
                    "WOW64_D3D11_STAGE=draw dt_ms=7500",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_display_settings_ms"]["baseline"], 6000)
        self.assertEqual(rows["explorer_stage_display_settings_ms"]["optimized"], 3000)
        self.assertEqual(rows["explorer_stage_display_settings_ms"]["delta"], -3000)
        self.assertEqual(rows["explorer_stage_desktop_loop_ms"]["baseline"], 9000)
        self.assertEqual(rows["explorer_stage_desktop_loop_ms"]["optimized"], 4500)
        self.assertEqual(rows["explorer_stage_ready_ms"]["baseline"], 10000)
        self.assertEqual(rows["explorer_stage_ready_ms"]["optimized"], 5000)

        md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stages Comparison", md)
        self.assertIn("| `display_settings` | 6000ms | 3000ms | -3000ms | 2.0x |", md)
        self.assertIn("| `desktop_loop` | 9000ms | 4500ms | -4500ms | 2.0x |", md)
        self.assertIn("| `ready` | 10000ms | 5000ms | -5000ms | 2.0x |", md)

        json_b = mod.parse_summary_json_data({"timing": {"explorer_s": 8.0}, "explorer_stages": {"display_settings": 4000, "desktop_loop": 7000, "ready": 8000}})
        json_o = mod.parse_summary_json_data({"timing": {"explorer_s": 4.0}, "explorer_stages": {"display_settings": 2000, "desktop_loop": 3500, "ready": 4000}})
        j_comp = mod.compare_reports(json_b, json_o)
        j_rows = {r["metric"]: r for r in j_comp["rows"]}
        self.assertEqual(j_rows["explorer_stage_display_settings_ms"]["delta"], -2000)
        self.assertEqual(j_rows["explorer_stage_desktop_loop_ms"]["delta"], -3500)
        self.assertEqual(j_rows["explorer_stage_ready_ms"]["delta"], -4000)

    def test_combined_explorer_stage_code_cache_summary_and_startup_split(self):
        rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: DXVK_XWAYLAND_READY=1 elapsed=2.00s",
                    "Round 1: DXVK_WINESERVER_READY=1 elapsed=0.50s",
                    "Round 1: EXPLORER_STAGE=rpcss dt_ms=4000",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=6000",
                    "Round 1: EXPLORER_STAGE=work_area dt_ms=6500",
                    "Round 1: EXPLORER_STAGE=desktop_loop dt_ms=9000",
                    "Round 1: EXPLORER_STAGE=ready dt_ms=10000",
                    "Round 1: DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=10.00s",
                    "Round 1: STARTUP_SPLIT_OK=1 ts_ms=14000 noop_ms=1000 win_ms=3500",
                    "Round 1: SPLIT_WIN_STAGE=create_window dt_ms=800 total_ms=2000",
                    "Round 1: SPLIT_WIN_STAGE=first_msg dt_ms=400 total_ms=2400",
                    "Round 1: SPLIT_WIN_STAGE=before_exit dt_ms=100 total_ms=2500",
                    'Round 1: CODE_CACHE_STATS: {"round":1,"phase":"live","hits":200,"misses":1000,"hydratedEntries":0,"evictions":0,"entries":1000,"maxEntries":40960}',
                    "Round 2: DXVK_XWAYLAND_READY=1 elapsed=1.00s",
                    "Round 2: DXVK_WINESERVER_READY=1 elapsed=0.20s",
                    "Round 2: EXPLORER_STAGE=rpcss dt_ms=1200",
                    "Round 2: EXPLORER_STAGE=display_settings dt_ms=2000",
                    "Round 2: EXPLORER_STAGE=work_area dt_ms=2200",
                    "Round 2: EXPLORER_STAGE=desktop_loop dt_ms=3000",
                    "Round 2: EXPLORER_STAGE=ready dt_ms=3500",
                    "Round 2: DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=3.50s",
                    "Round 2: STARTUP_SPLIT_OK=1 ts_ms=21000 noop_ms=500 win_ms=1500",
                    "Round 2: SPLIT_WIN_STAGE=create_window dt_ms=300 total_ms=900",
                    "Round 2: SPLIT_WIN_STAGE=first_msg dt_ms=100 total_ms=1000",
                    "Round 2: SPLIT_WIN_STAGE=before_exit dt_ms=50 total_ms=1050",
                    'Round 2: CODE_CACHE_STATS: {"round":2,"phase":"live","hits":1150,"misses":50,"hydratedEntries":1000,"evictions":0,"entries":1050,"maxEntries":40960,"bytesSaved":65536}',
                ]
            )
        )
        es_r12 = {r["stage"]: r for r in rep["explorer_stages"]["r1_vs_r2"]}
        self.assertEqual(es_r12["display_settings"]["speedup"], 3.0)
        self.assertEqual(es_r12["desktop_loop"]["speedup"], 3.0)
        self.assertEqual(es_r12["ready"]["delta_ms"], -6500)
        self.assertEqual(rep["code_cache_saturation"]["maxEntries"], 40960)
        self.assertEqual(rep["code_cache_summary"]["misses"], 50)

        md = mod.format_markdown_report(rep)
        self.assertIn("### Round 1 -> Round 2 Warm-Cache Speedup", md)
        self.assertIn("### Profile Bottlenecks", md)
        self.assertIn("### Explorer Startup Stage Breakdown", md)
        self.assertIn("#### Explorer Stages (Round 1 -> Round 2)", md)
        self.assertIn("| `display_settings` | 6000ms | 2000ms | -4000ms | 3.0x |", md)
        self.assertIn("| `desktop_loop` | 9000ms | 3000ms | -6000ms | 3.0x |", md)
        self.assertIn("| `ready` | 10000ms | 3500ms | -6500ms | 2.86x |", md)
        self.assertIn("### Startup Split", md)
        self.assertIn("#### Startup Split `win_stages` (Round 1 -> Round 2)", md)
        self.assertIn("### Code Cache Stats", md)
        self.assertIn("- codeCacheSummary:", md)
        self.assertIn("- saturation: entries=`1050`, maxEntries=`40960`, evictions=`0`", md)

    def test_unified_explorer_stages_with_launch_code_cache_and_wow64_compare(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=rpcss dt_ms=4000",
                    "EXPLORER_STAGE=display_settings dt_ms=8000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=11000",
                    "EXPLORER_STAGE=ready dt_ms=12000",
                    "WOW64_D3D11_STAGE=load_dxgi ok=1",
                    "WOW64_D3D11_STAGE=create_swapchain dt_ms=10000",
                    "WOW64_D3D11_STAGE=draw dt_ms=16000",
                    "WOW64_D3D11_STAGE=present dt_ms=19000",
                    'CODE_CACHE_STATS: {"hitRate":0.70,"misses":3000,"entries":24576,"maxEntries":32768,"evictions":258}',
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=rpcss dt_ms=1500",
                    "EXPLORER_STAGE=display_settings dt_ms=3000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=4500",
                    "EXPLORER_STAGE=ready dt_ms=5000",
                    "WOW64_D3D11_STAGE=load_dxgi ok=1",
                    "WOW64_D3D11_STAGE=create_swapchain dt_ms=4000",
                    "WOW64_D3D11_STAGE=draw dt_ms=6000",
                    "WOW64_D3D11_STAGE=present dt_ms=7000",
                    'CODE_CACHE_STATS: {"hitRate":0.95,"misses":200,"entries":26000,"maxEntries":40960,"evictions":0}',
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_launch_ms"]["baseline"], 0)
        self.assertEqual(rows["explorer_stage_launch_ms"]["optimized"], 0)
        self.assertEqual(rows["explorer_stage_ready_ms"]["delta"], -7000)
        self.assertEqual(rows["wow64_d3d11_create_swapchain_to_draw_ms"]["delta"], -4000)
        self.assertEqual(rows["code_cache_evictions"]["baseline"], 258)
        self.assertEqual(rows["code_cache_evictions"]["optimized"], 0)

        md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stages Comparison", md)
        self.assertIn("| `launch` | 0ms | 0ms | +0ms | - |", md)
        self.assertIn("| `ready` | 12000ms | 5000ms | -7000ms | 2.4x |", md)
        self.assertIn("- code_cache: `hit_rate=0.7, misses=3000, evictions=258, packed_rebuilds=None` -> `hit_rate=0.95, misses=200, evictions=0, packed_rebuilds=None`", md)
        self.assertIn("- wow64_d3d_stage_deltas:", md)
        self.assertIn("- wow64_d3d11_pre_call:", md)

    def test_explorer_stages_first_trace_and_desktop_create_parse_and_compare(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: EXPLORER_STAGE=launch dt_ms=0",
                    "Round 1: EXPLORER_STAGE=first_trace dt_ms=2500",
                    "Round 1: EXPLORER_STAGE=desktop_create dt_ms=6000",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=9000",
                    "Round 1: EXPLORER_STAGE=desktop_loop dt_ms=11000",
                    "Round 1: EXPLORER_STAGE=ready dt_ms=12000",
                    "Round 2: EXPLORER_STAGE=launch dt_ms=0",
                    "Round 2: EXPLORER_STAGE=first_trace dt_ms=500",
                    "Round 2: EXPLORER_STAGE=desktop_create dt_ms=1500",
                    "Round 2: EXPLORER_STAGE=display_settings dt_ms=2500",
                    "Round 2: EXPLORER_STAGE=desktop_loop dt_ms=3000",
                    "Round 2: EXPLORER_STAGE=ready dt_ms=3500",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "Round 1: EXPLORER_STAGE=launch dt_ms=0",
                    "Round 1: EXPLORER_STAGE=first_trace dt_ms=1000",
                    "Round 1: EXPLORER_STAGE=desktop_create dt_ms=3000",
                    "Round 1: EXPLORER_STAGE=display_settings dt_ms=4500",
                    "Round 1: EXPLORER_STAGE=desktop_loop dt_ms=5500",
                    "Round 1: EXPLORER_STAGE=ready dt_ms=6000",
                    "Round 2: EXPLORER_STAGE=launch dt_ms=0",
                    "Round 2: EXPLORER_STAGE=first_trace dt_ms=250",
                    "Round 2: EXPLORER_STAGE=desktop_create dt_ms=750",
                    "Round 2: EXPLORER_STAGE=display_settings dt_ms=1250",
                    "Round 2: EXPLORER_STAGE=desktop_loop dt_ms=1500",
                    "Round 2: EXPLORER_STAGE=ready dt_ms=1750",
                ]
            )
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_first_trace_ms"]["delta"], -1500)
        self.assertEqual(rows["explorer_stage_desktop_create_ms"]["delta"], -3000)
        self.assertEqual(rows["explorer_stage_r2_first_trace_ms"]["delta"], -250)
        self.assertEqual(rows["explorer_stage_r2_desktop_create_ms"]["delta"], -750)
        md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stages Round 1 -> Round 2 Comparison", md)
        self.assertIn("| `first_trace` | 2500ms -> 500ms (5.0x) | 1000ms -> 250ms (4.0x) | -250ms |", md)
        self.assertIn("| `desktop_create` | 6000ms -> 1500ms (4.0x) | 3000ms -> 750ms (4.0x) | -750ms |", md)

        jb = mod.parse_summary_json_data({"explorer_stages": {"launch": 0, "first_trace": 2000, "desktop_create": 5000, "display_settings": 8000, "desktop_loop": 10000, "ready": 11000}})
        jo = mod.parse_summary_json_data({"explorer_stages": {"launch": 0, "first_trace": 1000, "desktop_create": 2500, "display_settings": 4000, "desktop_loop": 5000, "ready": 5500}})
        j_comp = mod.compare_reports(jb, jo)
        j_md = mod.format_compare_markdown(j_comp)
        self.assertIn("### Explorer Stages Comparison", j_md)
        self.assertIn("| `first_trace` | 2000ms | 1000ms | -1000ms | 2.0x |", j_md)
        self.assertIn("| `desktop_create` | 5000ms | 2500ms | -2500ms | 2.0x |", j_md)

    def test_explorer_stage_intervals_ms_and_pct_of_ready(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=first_trace dt_ms=2000",
                    "EXPLORER_STAGE=desktop_create dt_ms=5000",
                    "EXPLORER_STAGE=display_settings dt_ms=7000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=9000",
                    "EXPLORER_STAGE=ready dt_ms=10000",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=first_trace dt_ms=1000",
                    "EXPLORER_STAGE=desktop_create dt_ms=2000",
                    "EXPLORER_STAGE=display_settings dt_ms=3000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=4000",
                    "EXPLORER_STAGE=ready dt_ms=5000",
                ]
            )
        )
        b_ivs = {iv["interval"]: iv for iv in base_rep["explorer_stages"]["intervals_ms"]}
        self.assertEqual(b_ivs["launch->first_trace"]["delta_ms"], 2000)
        self.assertEqual(b_ivs["launch->first_trace"]["pct_of_ready"], 20.0)
        self.assertEqual(b_ivs["first_trace->desktop_create"]["delta_ms"], 3000)
        self.assertEqual(b_ivs["first_trace->desktop_create"]["pct_of_ready"], 30.0)
        self.assertEqual(b_ivs["desktop_create->display_settings"]["delta_ms"], 2000)
        self.assertEqual(b_ivs["display_settings->desktop_loop"]["delta_ms"], 2000)
        self.assertEqual(b_ivs["desktop_loop->ready"]["delta_ms"], 1000)
        self.assertEqual(b_ivs["desktop_loop->ready"]["pct_of_ready"], 10.0)

        single_md = mod.format_markdown_report(base_rep)
        self.assertIn(
            "- intervals_ms: `launch->first_trace=2000ms (20.0%), first_trace->desktop_create=3000ms (30.0%), desktop_create->display_settings=2000ms (20.0%), display_settings->desktop_loop=2000ms (20.0%), desktop_loop->ready=1000ms (10.0%)`",
            single_md,
        )

        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_interval_launch_to_first_trace_ms"]["delta"], -1000)
        self.assertEqual(rows["explorer_interval_first_trace_to_desktop_create_ms"]["delta"], -2000)
        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stage Intervals Comparison", comp_md)
        self.assertIn("| `launch->first_trace` | 2000ms (20.0%) | 1000ms (20.0%) | -1000ms | 2.0x |", comp_md)
        self.assertIn("| `first_trace->desktop_create` | 3000ms (30.0%) | 1000ms (20.0%) | -2000ms | 3.0x |", comp_md)

    def test_wineserver_stage_ready_ms_parse_json_markdown_and_compare(self):
        base_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_WINESERVER_STAGE=ready dt_ms=1450",
                    "DXVK_WINESERVER_READY=1 elapsed=1.45s",
                ]
            )
        )
        opt_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "DXVK_WINESERVER_STAGE=ready dt_ms=450",
                    "DXVK_WINESERVER_READY=1 elapsed=0.45s",
                ]
            )
        )
        self.assertEqual(base_rep["wineserver_ready_ms"], 1450)
        self.assertEqual(base_rep["wineserver"]["ready_ms"], 1450)
        self.assertEqual(opt_rep["wineserver_ready_ms"], 450)

        single_md = mod.format_markdown_report(base_rep)
        self.assertIn("| Wineserver Ready | 1450ms |", single_md)

        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["wineserver_ready_ms"]["baseline"], 1450)
        self.assertEqual(rows["wineserver_ready_ms"]["optimized"], 450)
        self.assertEqual(rows["wineserver_ready_ms"]["delta"], -1000)

        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("| `wineserver_ready_ms` | 1450ms | 450ms | -1000 | 3.22x |", comp_md)
        self.assertIn("- wineserver_ready_ms: `1450ms` -> `450ms` (delta `-1000ms`)", comp_md)

        jb = mod.parse_summary_json_data({"wineserver_ready_ms": 1200})
        jo = mod.parse_summary_json_data({"timing": {"wineserver_ready_ms": 300}})
        j_comp = mod.compare_reports(jb, jo)
        j_rows = {r["metric"]: r for r in j_comp["rows"]}
        self.assertEqual(j_rows["wineserver_ready_ms"]["delta"], -900)

    def test_summary_json_round_keyed_win_stages_and_explorer_stages_markdown_and_compare(self):
        b_data = {
            "timing": {"explorer_s": 130.0, "app_s": 180.0},
            "explorer_stages": {
                "round1": {"display_settings": 122797, "desktop_loop": 138557, "ready": 138595},
                "round2": {"display_settings": 119213, "desktop_loop": 131848, "ready": 131869},
            },
            "startup_split": {
                "ok": True,
                "noop_ms": 1000,
                "win_ms": 50000,
                "win_stages": {
                    "round1": {"load_user32": {"dt_ms": 0, "total_ms": 0}, "create_window": {"dt_ms": 44788, "total_ms": 44960}},
                    "round2": {"load_user32": {"dt_ms": 0, "total_ms": 0}, "create_window": {"dt_ms": 45977, "total_ms": 46167}},
                },
            },
        }
        o_data = {
            "timing": {"explorer_s": 150.0, "app_s": 190.0},
            "explorer_stages": {
                "round1": {"launch": 3, "first_trace": 71293, "desktop_create": 71299, "display_settings": 139696, "desktop_loop": 297825, "ready": 154646},
                "round2": {"launch": 13, "first_trace": 79415, "desktop_create": 79418, "display_settings": 157558, "desktop_loop": 173518, "ready": 173541},
            },
            "startup_split": {
                "ok": True,
                "noop_ms": 900,
                "win_ms": 46000,
                "win_stages": {
                    "round1": {"load_user32": {"dt_ms": 0, "total_ms": 0}, "create_window": {"dt_ms": 51454, "total_ms": 51893}},
                    "round2": {"load_user32": {"dt_ms": 0, "total_ms": 0}, "create_window": {"dt_ms": 42117, "total_ms": 42464}},
                },
            },
        }
        b_rep = mod.parse_summary_json_data(b_data)
        o_rep = mod.parse_summary_json_data(o_data)
        md_o = mod.format_markdown_report(o_rep)
        self.assertIn("- win_stages_ms: `round1(", md_o)
        self.assertIn("#### Startup Split `win_stages` (Round 1 -> Round 2)", md_o)
        self.assertIn("#### Explorer Stages (Round 1 -> Round 2)", md_o)

        comp = mod.compare_reports(b_rep, o_rep)
        comp_md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stages Round 1 -> Round 2 Comparison", comp_md)
        self.assertIn("### Explorer Stage Intervals Comparison", comp_md)
        self.assertIn("### `win_stages` Round 1 -> Round 2 Comparison", comp_md)

    def test_explorer_stages_x11drv_init_and_backward_compat(self):
        b_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=first_trace dt_ms=2000",
                    "EXPLORER_STAGE=desktop_create dt_ms=4000",
                    "EXPLORER_STAGE=x11drv_init dt_ms=7000",
                    "EXPLORER_STAGE=display_settings dt_ms=9000",
                    "EXPLORER_STAGE=desktop_loop dt_ms=9500",
                    "EXPLORER_STAGE=ready dt_ms=10000",
                ]
            )
        )
        o_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=first_trace dt_ms=1000",
                    "EXPLORER_STAGE=desktop_create dt_ms=2000",
                    "EXPLORER_STAGE=x11drv_init dt_ms=3500",
                    "EXPLORER_STAGE=display_settings dt_ms=4500",
                    "EXPLORER_STAGE=desktop_loop dt_ms=4800",
                    "EXPLORER_STAGE=ready dt_ms=5000",
                ]
            )
        )
        b_ivs = {iv["interval"]: iv for iv in b_rep["explorer_stages"]["intervals_ms"]}
        self.assertEqual(b_ivs["desktop_create->x11drv_init"]["delta_ms"], 3000)
        self.assertEqual(b_ivs["desktop_create->x11drv_init"]["pct_of_ready"], 30.0)
        self.assertEqual(b_ivs["x11drv_init->display_settings"]["delta_ms"], 2000)
        self.assertEqual(b_ivs["x11drv_init->display_settings"]["pct_of_ready"], 20.0)

        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_x11drv_init_ms"]["delta"], -3500)
        self.assertEqual(rows["explorer_interval_desktop_create_to_x11drv_init_ms"]["delta"], -1500)
        self.assertEqual(rows["explorer_interval_x11drv_init_to_display_settings_ms"]["delta"], -1000)

        md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stages Comparison", md)
        self.assertIn("| `x11drv_init` | 7000ms | 3500ms | -3500ms | 2.0x |", md)
        self.assertIn("### Explorer Stage Intervals Comparison", md)
        self.assertIn("| `desktop_create->x11drv_init` | 3000ms (30.0%) | 1500ms (30.0%) | -1500ms | 2.0x |", md)
        self.assertIn("| `x11drv_init->display_settings` | 2000ms (20.0%) | 1000ms (20.0%) | -1000ms | 2.0x |", md)

        # Backward compatibility when x11drv_init is absent
        compat_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=0",
                    "EXPLORER_STAGE=desktop_create dt_ms=3000",
                    "EXPLORER_STAGE=display_settings dt_ms=6000",
                    "EXPLORER_STAGE=ready dt_ms=8000",
                ]
            )
        )
        c_ivs = [iv["interval"] for iv in compat_rep["explorer_stages"]["intervals_ms"]]
        self.assertIn("desktop_create->display_settings", c_ivs)
        self.assertNotIn("x11drv_init", str(c_ivs))

    def test_memory_efficiency_summary_and_late_explorer_stage_guard(self):
        # 1) Late pre-ready stage exceeding ready (e.g. desktop_loop=297825 > ready=154646) is excluded
        late_rep = mod.parse_boot_log_text(
            "\n".join(
                [
                    "EXPLORER_STAGE=launch dt_ms=3",
                    "EXPLORER_STAGE=first_trace dt_ms=71293",
                    "EXPLORER_STAGE=desktop_create dt_ms=71299",
                    "EXPLORER_STAGE=display_settings dt_ms=139696",
                    "EXPLORER_STAGE=desktop_loop dt_ms=297825",
                    "EXPLORER_STAGE=ready dt_ms=154646",
                ]
            )
        )
        ivs = late_rep["explorer_stages"]["intervals_ms"]
        iv_names = [iv["interval"] for iv in ivs]
        self.assertNotIn("desktop_loop->ready", iv_names)
        self.assertIn("display_settings->ready", iv_names)
        self.assertTrue(all(iv["delta_ms"] >= 0 and iv["pct_of_ready"] >= 0.0 for iv in ivs))

        # 2) memory_efficiency summary (rss_mib_per_1k_entries and precompiled_modules vs peak_chrome_rss_mib)
        b_rep = mod.parse_summary_json_data(
            {
                "host_mem": {"peak_chrome_rss_mib": 11571.0, "swap_used_mib_delta": 500.0},
                "codeCacheSummary": {"entries": 32000, "maxEntries": 40960, "evictions": 0},
                "hostHydrateStats": {"precompiledModules": 12288, "requests": 1, "idbReads": 32000, "sharedHits": 12288, "lastRowCount": 32000, "lastHydrateMs": 200},
            }
        )
        o_rep = mod.parse_summary_json_data(
            {
                "host_mem": {"peak_chrome_rss_mib": 2508.0, "swap_used_mib_delta": 10.0},
                "codeCacheSummary": {"entries": 32000, "maxEntries": 40960, "evictions": 0},
                "hostHydrateStats": {"precompiledModules": 8192, "requests": 1, "idbReads": 32000, "sharedHits": 8192, "lastRowCount": 32000, "lastHydrateMs": 150},
            }
        )
        b_md = mod.format_markdown_report(b_rep)
        self.assertIn(
            "- memory_efficiency: peak_chrome_rss_mib=`11571.0 MiB`, precompiled_modules=`12288`, entries=`32000`, rss_mib_per_1k_entries=`361.6`",
            b_md,
        )
        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["rss_mib_per_1k_entries"]["baseline"], 361.6)
        self.assertEqual(rows["rss_mib_per_1k_entries"]["optimized"], 78.4)
        c_md = mod.format_compare_markdown(comp)
        self.assertIn(
            "- memory_efficiency: `peak_chrome_rss_mib=11571.0, precompiled_modules=12288, rss_mib_per_1k_entries=361.6` -> `peak_chrome_rss_mib=2508.0, precompiled_modules=8192, rss_mib_per_1k_entries=78.4`",
            c_md,
        )

    def test_explorer_stage_intervals_by_round_json_markdown_and_compare(self):
        b_rep = mod.parse_summary_json_data(
            {
                "explorer_stages": {
                    "round1": {"launch": 0, "first_trace": 2000, "desktop_create": 5000, "ready": 10000},
                    "round2": {"launch": 0, "first_trace": 1000, "desktop_create": 2500, "ready": 5000},
                }
            }
        )
        o_rep = mod.parse_summary_json_data(
            {
                "explorer_stages": {
                    "round1": {"launch": 0, "first_trace": 1000, "desktop_create": 3000, "ready": 6000},
                    "round2": {"launch": 0, "first_trace": 250, "desktop_create": 750, "ready": 2000},
                }
            }
        )
        b_by_r = b_rep["explorer_stages"]["intervals_ms_by_round"]
        self.assertEqual(b_by_r["1"][0]["delta_ms"], 2000)
        self.assertEqual(b_by_r["1"][0]["pct_of_ready"], 20.0)
        self.assertEqual(b_by_r["2"][0]["delta_ms"], 1000)
        self.assertEqual(b_by_r["2"][0]["pct_of_ready"], 20.0)

        b_md = mod.format_markdown_report(b_rep)
        self.assertIn("- intervals_ms_by_round: `Round 1(", b_md)
        self.assertIn("Round 2(launch->first_trace=1000ms (20.0%)", b_md)

        comp = mod.compare_reports(b_rep, o_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_interval_r2_launch_to_first_trace_ms"]["baseline"], 1000)
        self.assertEqual(rows["explorer_interval_r2_launch_to_first_trace_ms"]["optimized"], 250)
        self.assertEqual(rows["explorer_interval_r2_launch_to_first_trace_ms"]["delta"], -750)

        c_md = mod.format_compare_markdown(comp)
        self.assertIn("### Explorer Stage Intervals Round 1 -> Round 2 Comparison", c_md)
        self.assertIn(
            "| `launch->first_trace` | 2000ms (20.0%) -> 1000ms (20.0%) (2.0x) | 1000ms (16.7%) -> 250ms (12.5%) (4.0x) | -750ms |",
            c_md,
        )

    def test_format_trend_markdown_and_cli_trend(self) -> None:
        import contextlib
        import io
        import json
        import tempfile

        r1 = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 160.5},
                "startup_split": {"win_ms": 9500, "pe_win_ms": 6200},
                "codeCacheSummary": {"hitRate": 0.42, "evictions": 120},
                "host_mem": {"peak_chrome_rss_mib": 1450.5},
                "explorer_stages": {
                    "launch": 0,
                    "first_trace": 2200,
                    "desktop_create": 5000,
                    "display_settings": 18000,
                    "ready": 30000,
                },
            }
        )
        r2 = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 98.2},
                "startup_split": {"win_ms": 4800, "pe_win_ms": 2900},
                "codeCacheSummary": {"hitRate": 0.875, "evictions": 0},
                "host_mem": {"peak_chrome_rss_mib": 980.0},
                "explorer_stages": {
                    "launch": 0,
                    "first_trace": 900,
                    "desktop_create": 2100,
                    "x11drv_init": 3100,
                    "display_settings": 7500,
                    "ready": 15000,
                },
            }
        )

        md = mod.format_trend_markdown([("w305", r1), ("w306", r2)])
        self.assertIn("## Boot Profile Trend", md)
        self.assertIn(
            "| Run | explorer_s | r2_explorer_s | win_ms | r2_win_ms | pe_win_ms | r2_pe_win_ms | r2_noop_ms | hit_rate | evictions | peak_chrome_rss_mib | wineserver_ready_ms | precomp_ms | last_hydrate_ms | launch->first_trace | x11drv_init | desktop_create->display_settings | desktop_create->ready |",
            md,
        )
        self.assertIn("| `w305` | 160.5s | - | 9500ms | - | 6200ms | - | - | 0.42 | 120 | 1450.5MiB | - | - | - | 2200ms | - | 13000ms | 25000ms |", md)
        self.assertIn("| `w306` | 98.2s | - | 4800ms | - | 2900ms | - | - | 0.875 | 0 | 980.0MiB | - | - | - | 900ms | 3100ms | 5400ms | 12900ms |", md)

        with tempfile.TemporaryDirectory() as tmpdir:
            p1 = Path(tmpdir) / "w305.json"
            p2 = Path(tmpdir) / "w306.json"
            p1.write_text(
                json.dumps(
                    {
                        "timing": {"explorer_s": 160.5},
                        "startup_split": {"win_ms": 9500, "pe_win_ms": 6200},
                        "codeCacheSummary": {"hitRate": 0.42, "evictions": 120},
                        "host_mem": {"peak_chrome_rss_mib": 1450.5},
                        "explorer_stages": {"launch": 0, "first_trace": 2200, "desktop_create": 5000, "display_settings": 18000},
                    }
                ),
                encoding="utf-8",
            )
            p2.write_text(
                json.dumps(
                    {
                        "timing": {"explorer_s": 98.2},
                        "startup_split": {"win_ms": 4800, "pe_win_ms": 2900},
                        "codeCacheSummary": {"hitRate": 0.875, "evictions": 0},
                        "host_mem": {"peak_chrome_rss_mib": 980.0},
                        "explorer_stages": {"launch": 0, "first_trace": 900, "desktop_create": 2100, "x11drv_init": 3100, "display_settings": 7500},
                    }
                ),
                encoding="utf-8",
            )
            out_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf):
                rc = mod.main(["--trend", str(p1), str(p2)])
            self.assertEqual(rc, 0)
            self.assertIn("| `w305` | 160.5s | - | 9500ms | - | 6200ms | - | - | 0.42 | 120 | 1450.5MiB | - | - | - | 2200ms | - | 13000ms | - |", out_buf.getvalue())
            self.assertIn("| `w306` | 98.2s | - | 4800ms | - | 2900ms | - | - | 0.875 | 0 | 980.0MiB | - | - | - | 900ms | 3100ms | 5400ms | - |", out_buf.getvalue())

    def test_trend_r1_and_r2_progression_and_optional_x11drv_init(self) -> None:
        r_multi = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 140.0},
                "startup_split": {"win_ms": 8000, "pe_win_ms": 5000},
                "rounds": [
                    {
                        "round": 1,
                        "timing": {"explorer_s": 140.0},
                        "startup_split": {"win_ms": 8000, "pe_win_ms": 5000},
                    },
                    {
                        "round": 2,
                        "timing": {"explorer_s": 62.5},
                        "startup_split": {"win_ms": 2400, "pe_win_ms": 1500},
                    },
                ],
                "codeCacheSummary": {"hitRate": 0.91, "evictions": 0},
                "host_mem": {"peak_chrome_rss_mib": 880.0},
                "explorer_stages": {"launch": 0, "first_trace": 500, "desktop_create": 1200, "display_settings": 4200},
            }
        )
        row = mod.extract_trend_row("w308", r_multi)
        self.assertEqual(row["explorer_s"], 140.0)
        self.assertEqual(row["r2_explorer_s"], 62.5)
        self.assertEqual(row["win_ms"], 8000)
        self.assertEqual(row["r2_win_ms"], 2400)
        self.assertEqual(row["pe_win_ms"], 5000)
        self.assertEqual(row["r2_pe_win_ms"], 1500)
        self.assertIsNone(row["x11drv_init"])

        md_no_x11 = mod.format_trend_markdown([("w308", r_multi)])
        self.assertNotIn("x11drv_init", md_no_x11)
        self.assertIn(
            "| `w308` | 140.0s | 62.5s | 8000ms | 2400ms | 5000ms | 1500ms | - | 0.91 | 0 | 880.0MiB | - | - | - | 500ms | 3000ms | - |",
            md_no_x11,
        )

    def test_trend_r2_fallback_from_rounds_console_text_and_desktop_create_to_ready(self) -> None:
        r_legacy = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 120.0},
                "startup_split": {"noop_ms": 3000, "win_ms": 8000, "pe_win_ms": 5000},
                "rounds": [
                    {
                        "round": 1,
                        "timing": {"explorer_s": 120.0},
                        "console_text": "SPLIT_NOOP_EXIT dt_ms=3000\nSPLIT_WIN_EXIT dt_ms=8000\n",
                    },
                    {
                        "round": 2,
                        "timing": {"explorer_s": 55.0},
                        "console_text": "SPLIT_NOOP_EXIT dt_ms=900\nSPLIT_WIN_EXIT dt_ms=2900\n",
                    },
                ],
                "explorer_stages": {
                    "round1": {"launch": 9, "first_trace": 65951, "desktop_create": 65958, "x11drv_init": 70383, "ready": 119844},
                },
            }
        )
        row = mod.extract_trend_row("w306b", r_legacy)
        self.assertEqual(row["r2_win_ms"], 2900)
        self.assertEqual(row["r2_pe_win_ms"], 2000)
        self.assertEqual(row["launch->first_trace"], 65942)
        self.assertEqual(row["x11drv_init"], 70383)
        self.assertEqual(row["desktop_create->ready"], 53886)
        md = mod.format_trend_markdown([("w306b", r_legacy)])
        self.assertIn("desktop_create->ready", md)
        self.assertIn("53886ms", md)

    def test_systray_init_explorer_stage_order_intervals_and_backward_compat(self) -> None:
        self.assertIn("systray_init", mod.EXPLORER_STAGE_ORDER)
        self.assertLess(
            mod.EXPLORER_STAGE_ORDER.index("work_area"),
            mod.EXPLORER_STAGE_ORDER.index("systray_init"),
        )
        self.assertLess(
            mod.EXPLORER_STAGE_ORDER.index("systray_init"),
            mod.EXPLORER_STAGE_ORDER.index("desktop_loop"),
        )
        log_with_systray = (
            "[+1.00s] EXPLORER_STAGE=work_area dt_ms=1000\n"
            "[+3.50s] EXPLORER_STAGE=systray_init dt_ms=3500\n"
            "[+5.00s] EXPLORER_STAGE=desktop_loop dt_ms=5000\n"
            "[+5.10s] EXPLORER_STAGE=ready dt_ms=5100\n"
        )
        rep = mod.parse_boot_log_text(log_with_systray)
        es = rep["explorer_stages"]
        self.assertEqual(es["stage_dt_ms"]["systray_init"], 3500)
        ivs = [iv["interval"] for iv in es["intervals_ms"]]
        self.assertEqual(
            ivs,
            ["work_area->systray_init", "systray_init->desktop_loop", "desktop_loop->ready"],
        )
        md = mod.format_markdown_report(rep)
        self.assertIn("systray_init=3500ms", md)
        self.assertIn("work_area->systray_init=2500ms", md)

        # Backward compatibility when systray_init is absent
        rep_no_systray = mod.parse_boot_log_text(
            "[+1.00s] EXPLORER_STAGE=work_area dt_ms=1000\n"
            "[+5.00s] EXPLORER_STAGE=desktop_loop dt_ms=5000\n"
            "[+5.10s] EXPLORER_STAGE=ready dt_ms=5100\n"
        )
        ivs_no = [iv["interval"] for iv in rep_no_systray["explorer_stages"]["intervals_ms"]]
        self.assertEqual(ivs_no, ["work_area->desktop_loop", "desktop_loop->ready"])

    def test_trend_wineserver_ready_ms_and_precomp_ms(self) -> None:
        r_a = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 180.0},
                "wineserver_ready_ms": 420,
                "hostHydrateStats": {"precompileMs": 2462},
            }
        )
        r_b = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 120.0},
                "wineserver_ready_ms": 180,
                "hostHydrateStats": {"precompileMs": 1246},
            }
        )
        row_a = mod.extract_trend_row("w306", r_a)
        row_b = mod.extract_trend_row("w311", r_b)
        self.assertEqual(row_a["wineserver_ready_ms"], 420)
        self.assertEqual(row_a["precomp_ms"], 2462)
        self.assertEqual(row_b["wineserver_ready_ms"], 180)
        self.assertEqual(row_b["precomp_ms"], 1246)
        md = mod.format_trend_markdown([("w306", r_a), ("w311", r_b)])
        self.assertIn("wineserver_ready_ms | precomp_ms | last_hydrate_ms", md)
        self.assertIn("| `w306` | 180.0s | - | - | - | - | - | - | - | - | - | 420ms | 2462ms | - |", md)
        self.assertIn("| `w311` | 120.0s | - | - | - | - | - | - | - | - | - | 180ms | 1246ms | - |", md)

    def test_trend_optional_systray_init_mixed_old_and_new_json_summaries(self) -> None:
        import contextlib
        import io
        import json
        import tempfile

        r_old = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 240.0},
                "explorer_stages": {"launch": 5, "first_trace": 65000, "desktop_create": 65010, "ready": 120000},
            }
        )
        r_new = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 180.0},
                "explorer_stages": {
                    "round1": {
                        "launch": 4,
                        "first_trace": 55000,
                        "desktop_create": 55008,
                        "x11drv_init": 60000,
                        "work_area": 61000,
                        "systray_init": 72500,
                        "desktop_loop": 90000,
                        "ready": 90020,
                    }
                },
            }
        )
        self.assertIsNone(mod.extract_trend_row("old", r_old)["systray_init"])
        self.assertEqual(mod.extract_trend_row("new", r_new)["systray_init"], 72500)

        md_old_only = mod.format_trend_markdown([("old", r_old)])
        self.assertNotIn("systray_init", md_old_only)

        md_mixed = mod.format_trend_markdown([("old", r_old), ("new", r_new)])
        self.assertIn("x11drv_init | systray_init | desktop_create->display_settings | desktop_create->ready", md_mixed)
        self.assertIn("| `old` | 240.0s | - | - | - | - | - | - | - | - | - | - | - | - | 64995ms | - | - | - | 54990ms |", md_mixed)
        self.assertIn("| `new` | 180.0s | - | - | - | - | - | - | - | - | - | - | - | - | 54996ms | 60000ms | 72500ms | - | 35012ms |", md_mixed)

        with tempfile.TemporaryDirectory() as tmpdir:
            p_old = Path(tmpdir) / "old.json"
            p_new = Path(tmpdir) / "new.json"
            p_old.write_text(json.dumps({"timing": {"explorer_s": 240.0}}), encoding="utf-8")
            p_new.write_text(
                json.dumps({"timing": {"explorer_s": 180.0}, "explorer_stages": {"systray_init": 72500}}),
                encoding="utf-8",
            )
            out_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf):
                rc = mod.main(["--trend", str(p_old), str(p_new)])
            self.assertEqual(rc, 0)
            self.assertIn("systray_init", out_buf.getvalue())
            self.assertIn("72500ms", out_buf.getvalue())

    def test_trend_r2_noop_ms_and_last_hydrate_ms(self) -> None:
        r_with = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 130.0},
                "startup_split": {
                    "noop_ms": 2800,
                    "win_ms": 7800,
                    "pe_win_ms": 5000,
                    "by_round": {
                        "round1": {"noop_ms": 2800, "win_ms": 7800, "pe_win_ms": 5000},
                        "round2": {"noop_ms": 950, "win_ms": 2950, "pe_win_ms": 2000},
                    },
                },
                "hostHydrateStats": {"precompileMs": 1246, "lastHydrateMs": 1820},
            }
        )
        r_missing = mod.parse_summary_json_data({"timing": {"explorer_s": 240.0}})
        row_with = mod.extract_trend_row("w313", r_with)
        row_missing = mod.extract_trend_row("w292", r_missing)
        self.assertEqual(row_with["r2_noop_ms"], 950)
        self.assertEqual(row_with["last_hydrate_ms"], 1820)
        self.assertIsNone(row_missing["r2_noop_ms"])
        self.assertIsNone(row_missing["last_hydrate_ms"])
        md = mod.format_trend_markdown([("w292", r_missing), ("w313", r_with)])
        self.assertIn("r2_noop_ms", md)
        self.assertIn("last_hydrate_ms", md)
        self.assertIn("| `w313` | 130.0s | - | 7800ms | 2950ms | 5000ms | 2000ms | 950ms | - | - | - | - | 1246ms | 1820ms |", md)

    def test_trend_optional_launch_to_first_trace_ms_and_desktop_to_display_ms(self) -> None:
        r_absent = mod.parse_summary_json_data({"timing": {"explorer_s": 200.0}})
        md_absent = mod.format_trend_markdown([("w290", r_absent)])
        self.assertNotIn("launch_to_first_trace_ms", md_absent)
        self.assertNotIn("desktop_to_display_ms", md_absent)

        r_present = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 145.0},
                "explorer_stages": {
                    "launch": 10,
                    "first_trace": 65010,
                    "desktop_create": 65020,
                    "display_settings": 133020,
                    "ready": 145000,
                },
            }
        )
        row = mod.extract_trend_row("w315", r_present)
        self.assertEqual(row["launch->first_trace"], 65000)
        self.assertEqual(row["launch_to_first_trace_ms"], 65000)
        self.assertEqual(row["desktop_create->display_settings"], 68000)
        self.assertEqual(row["desktop_to_display_ms"], 68000)
        md_present = mod.format_trend_markdown([("w290", r_absent), ("w315", r_present)])
        self.assertIn("launch->first_trace", md_present)
        self.assertIn("desktop_create->display_settings", md_present)
        self.assertNotIn("launch_to_first_trace_ms", md_present)
        self.assertNotIn("desktop_to_display_ms", md_present)
        self.assertIn("65000ms | 68000ms | 79980ms |", md_present)

    def test_trend_r1_explorer_s_and_r1_noop_ms_distinct_from_combined(self) -> None:
        r_multi = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 246.0},
                "startup_split": {
                    "noop_ms": 62000,
                    "win_ms": 173000,
                    "by_round": {
                        "round1": {"noop_ms": 62000, "win_ms": 173000, "pe_win_ms": 111000},
                        "round2": {"noop_ms": 48000, "win_ms": 130000, "pe_win_ms": 82000},
                    },
                },
                "rounds": [
                    {"round": 1, "timing": {"explorer_s": 135.2}},
                    {"round": 2, "timing": {"explorer_s": 110.8}},
                ],
            }
        )
        row = mod.extract_trend_row("w316", r_multi)
        self.assertEqual(row["explorer_s"], 246.0)
        self.assertEqual(row["r1_explorer_s"], 135.2)
        self.assertEqual(row["r2_explorer_s"], 110.8)
        self.assertEqual(row["r1_noop_ms"], 62000)
        self.assertEqual(row["r2_noop_ms"], 48000)
        md = mod.format_trend_markdown([("w316", r_multi)])
        self.assertIn("r1_explorer_s | r1_noop_ms", md)
        self.assertIn("| 135.2s | 62000ms |", md)

    def test_trend_packed_rebuilds_and_r2_chrome_rss_mib(self) -> None:
        r_after = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 210.0},
                "hostHydrateStats": {"packedRebuilds": 2},
                "host_mem": {"peak_chrome_rss_mib": 2608.4, "after": {"chrome_rss_mib": 2410.5}},
            }
        )
        r_samples = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 220.0},
                "codeCacheSummary": {"packedRebuilds": 8},
                "host_mem": {
                    "peak_chrome_rss_mib": 9812.2,
                    "samples": [{"round": 1, "chrome_rss_mib": 2959.7}, {"round": 2, "chrome_rss_mib": 9812.2}],
                },
            }
        )
        r_missing = mod.parse_summary_json_data({"timing": {"explorer_s": 250.0}})
        row_a = mod.extract_trend_row("w317", r_after)
        row_s = mod.extract_trend_row("w306", r_samples)
        row_m = mod.extract_trend_row("w290", r_missing)
        self.assertEqual(row_a["packed_rebuilds"], 2)
        self.assertEqual(row_a["r2_chrome_rss_mib"], 2410.5)
        self.assertEqual(row_s["packed_rebuilds"], 8)
        self.assertEqual(row_s["r2_chrome_rss_mib"], 9812.2)
        self.assertIsNone(row_m["packed_rebuilds"])
        self.assertIsNone(row_m["r2_chrome_rss_mib"])
        md = mod.format_trend_markdown([("w290", r_missing), ("w306", r_samples), ("w317", r_after)])
        self.assertIn("packed_rebuilds | r2_chrome_rss_mib", md)
        self.assertIn("| 8 | 9812.2MiB |", md)
        self.assertIn("| 2 | 2410.5MiB |", md)

    def test_trend_json_out_and_summarize_consistency(self) -> None:
        import contextlib
        import importlib.util
        import io
        import json
        import tempfile

        sum_path = Path(__file__).resolve().parent.parent / "scripts" / "summarize-acceptance-runs.py"
        spec = importlib.util.spec_from_file_location("summarize_runs", sum_path)
        sum_mod = importlib.util.module_from_spec(spec)
        assert spec.loader is not None
        spec.loader.exec_module(sum_mod)

        summary_obj = {
            "mode": "accept",
            "profile": "startup-split",
            "ok": True,
            "app_exit": 0,
            "rounds_count": 2,
            "gpu_presents": 2,
            "wineserver_mode": "wasm64",
            "wineserver_ready_ms": 512,
            "timing": {"explorer_s": 210.0},
            "hostHydrateStats": {"packedRebuilds": 3, "precompileMs": 1240, "lastHydrateMs": 1600},
            "host_mem": {"peak_chrome_rss_mib": 2550.0, "after": {"chrome_rss_mib": 2410.0}},
            "explorer_stages": {
                "round1": {
                    "launch": 10,
                    "first_trace": 45010,
                    "desktop_create": 45020,
                    "display_settings": 93020,
                    "ready": 108020,
                }
            },
            "rounds": [
                {"round": 1, "app_exit": 0, "gpu_presents": 1, "timing": {"explorer_s": 120.0}},
                {"round": 2, "app_exit": 0, "gpu_presents": 1, "timing": {"explorer_s": 90.0}},
            ],
        }
        with tempfile.TemporaryDirectory() as tmpdir:
            p1 = Path(tmpdir) / "run1.summary.json"
            p2 = Path(tmpdir) / "run2.summary.json"
            j_out = Path(tmpdir) / "trend.json"
            p1.write_text(json.dumps(summary_obj), encoding="utf-8")
            p2.write_text(json.dumps({"timing": {"explorer_s": 250.0}}), encoding="utf-8")

            out_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf):
                rc = mod.main(["--trend", str(p1), str(p2), "--json-out", str(j_out)])
            self.assertEqual(rc, 0)
            self.assertIn("## Boot Profile Trend", out_buf.getvalue())
            self.assertTrue(j_out.is_file())
            trend_data = json.loads(j_out.read_text(encoding="utf-8"))
            self.assertEqual(len(trend_data["runs"]), 2)
            t_row = trend_data["runs"][0]

            agg = sum_mod.summarize_runs([(p1.stem, summary_obj)])
            s_row = agg["rows"][0]
            self.assertEqual(t_row["packed_rebuilds"], s_row["packed_rebuilds"])
            self.assertEqual(t_row["wineserver_ready_ms"], s_row["wineserver_ready_ms"])
            self.assertEqual(
                t_row["launch_to_first_trace_ms"],
                s_row["explorer_stage_intervals"]["launch_to_first_trace_ms"],
            )
            self.assertEqual(
                t_row["desktop_to_display_ms"],
                s_row["explorer_stage_intervals"]["desktop_to_display_ms"],
            )

            # Collision guard: --json-out cannot overwrite an input file
            err_buf = io.StringIO()
            with contextlib.redirect_stderr(err_buf):
                rc_coll = mod.main(["--trend", str(p1), "--json-out", str(p1)])
            self.assertEqual(rc_coll, 2)

    def test_compare_and_trend_display_settings_wineserver_ready_and_r2_chrome_rss_mib(self) -> None:
        base_rep = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 240.0},
                "wineserver_ready_ms": 800,
                "host_mem": {"peak_chrome_rss_mib": 9812.2, "after": {"chrome_rss_mib": 9812.2}},
                "explorer_stages": {"launch": 10, "first_trace": 65010, "desktop_create": 65020, "display_settings": 133020},
            }
        )
        opt_rep = mod.parse_summary_json_data(
            {
                "timing": {"explorer_s": 180.0},
                "wineserver_ready_ms": 420,
                "host_mem": {"peak_chrome_rss_mib": 2608.4, "after": {"chrome_rss_mib": 2410.5}},
                "explorer_stages": {"launch": 5, "first_trace": 45005, "desktop_create": 45015, "display_settings": 93015},
            }
        )
        comp = mod.compare_reports(base_rep, opt_rep)
        rows = {r["metric"]: r for r in comp["rows"]}
        self.assertEqual(rows["explorer_stage_display_settings_ms"]["baseline"], 133020)
        self.assertEqual(rows["explorer_stage_display_settings_ms"]["optimized"], 93015)
        self.assertEqual(rows["wineserver_ready_ms"]["baseline"], 800)
        self.assertEqual(rows["wineserver_ready_ms"]["optimized"], 420)
        self.assertEqual(rows["r2_chrome_rss_mib"]["baseline"], 9812.2)
        self.assertEqual(rows["r2_chrome_rss_mib"]["optimized"], 2410.5)
        self.assertEqual(comp["host_mem"]["r2_chrome_rss_mib_delta"], -7401.7)

        c_md = mod.format_compare_markdown(comp)
        self.assertIn("| `explorer_stage_display_settings_ms` | 133020ms | 93015ms |", c_md)
        self.assertIn("- wineserver_ready_ms: `800ms` -> `420ms` (delta `-380ms`)", c_md)
        self.assertIn("r2_rss_delta=-7401.7 MiB", c_md)

        t_md = mod.format_trend_markdown([("base", base_rep), ("opt", opt_rep)])
        self.assertIn("| `base` | 240.0s |", t_md)
        self.assertIn("| 800ms |", t_md)
        self.assertIn("| 9812.2MiB |", t_md)
        self.assertIn("| 420ms |", t_md)
        self.assertIn("| 2410.5MiB |", t_md)


if __name__ == "__main__":
    unittest.main()
