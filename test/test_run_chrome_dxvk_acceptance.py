import importlib.util
import json
import subprocess
import sys
import tempfile
import threading
import unittest
from http.client import HTTPConnection
from contextlib import redirect_stderr
from io import StringIO
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "scripts" / "run-chrome-dxvk-acceptance.py"
SPEC = importlib.util.spec_from_file_location("run_chrome_dxvk_acceptance", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class RunChromeDxvkAcceptanceTests(unittest.TestCase):
    def test_device_outcome_survives_failed_application_and_rejects_incomplete_close(self) -> None:
        for devices, closed, count, bad in [
            ({"devices_closed": True, "devices_count": 3}, True, 3, False),
            ({"devices_closed": False, "devices_count": 3}, False, 3, True),
            ({"devices_closed": True, "devices_count": True}, True, None, True),
            ({"devices_count": 3}, None, 3, True),
            ({}, None, None, False),
        ]:
            with self.subTest(devices=devices):
                row = {"round": 1, "result": "FAIL", "app_exit": 5, "machine_closed": True, **devices}
                ok, failures, summary = MOD.evaluate_acceptance(
                    {"result": "FAIL", "rounds": [row]}, [], mode="diag", profile="custom-app"
                )
                self.assertFalse(ok)
                self.assertTrue(any("app_exit" in msg for msg in failures))
                self.assertEqual(any("devices_" in msg for msg in failures), bad)
                self.assertIs(summary["rounds"][0]["devices_closed"], closed)
                self.assertEqual(summary["rounds"][0]["devices_count"], count)

    def test_only_versioned_module_responses_are_cacheable(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            (root / "worker.js").write_bytes(b'import "@wasys-dev/bytes";')
            (root / "bytes.js").write_bytes(b"export {};")
            (root / "disk.img").write_bytes(b"disk")
            (root / "index.html").write_bytes(b'<script type="module">import "/kernel/dist/worker.js?probe=1";</script>')
            assets = {"/bytes.js": (root / "bytes.js", "application/javascript"),
                      "/": (root / "index.html", "text/html"),
                      "/disk.img": (root / "disk.img", "application/octet-stream")}
            old_url = None
            for _ in range(2):
                server = MOD.create_acceptance_http_server(assets, root)
                thread = threading.Thread(target=server.serve_forever, args=(0.01,))
                thread.start()
                def request(path, **headers):
                    connection = HTTPConnection("127.0.0.1", server.server_port, timeout=5)
                    try:
                        connection.request("GET", path, headers=headers)
                        response = connection.getresponse()
                        return response.status, response.headers, response.read()
                    finally:
                        connection.close()
                try:
                    status, headers, _ = request("/kernel/dist/worker.js?probe=1")
                    self.assertEqual((status, headers["Cache-Control"]), (307, "no-store"))
                    url = headers["Location"]
                    self.assertTrue(url.endswith("/worker.js?probe=1"))
                    status, headers, body = request("/")
                    self.assertEqual((status, headers["Cache-Control"]), (200, "no-store"))
                    self.assertIn(f'import "{url}"'.encode(), body)
                    status, headers, body = request(url)
                    self.assertEqual(status, 200)
                    self.assertIn("immutable", headers["Cache-Control"])
                    dep_url = body.decode().split('"')[1]
                    status, headers, body = request(dep_url)
                    self.assertEqual((status, body), (200, b"export {};"))
                    self.assertIn("immutable", headers["Cache-Control"])
                    status, headers, body = request("/disk.img", Range="bytes=1-2")
                    self.assertEqual((status, headers["Cache-Control"], body), (206, "no-store", b"is"))
                    if old_url is not None:
                        status, headers, _ = request(old_url)
                        self.assertEqual((status, headers["Cache-Control"]), (404, "no-store"))
                    old_url = url
                finally:
                    server.shutdown()
                    thread.join()
                    server.server_close()

    def test_custom_app_rejects_runtime_gpu_loss_after_successful_presentation(self) -> None:
        payload = {"result": "PASS", "app_exit": 0, "page_errors": [],
                   "gpu_presents": 120, "canvas_non_zero": 100}
        oom = "[fex-gpu-service] uncapturederror: vkAllocateMemory failed with VK_ERROR_OUT_OF_DEVICE_MEMORY"
        loss = "[fex-gpu-service] buffer_readback error: AbortError: [Device] is lost."
        for extra, expected in [
            ({"gpu_errors": [oom]}, False),
            ({"log_text": "\n".join(f"[fex-gpu-error] warning {i}" for i in range(30)) + "\n" + loss}, False),
            ({"log_text": "[fex-gpu-error] device.lost (destroyed): explicitly destroyed"}, True),
        ]:
            with self.subTest(extra=extra):
                ok, failures, summary = MOD.evaluate_acceptance(payload | extra, [], profile="custom-app", mode="diag")
                self.assertEqual(ok, expected, failures)
                self.assertEqual(summary["ok"], expected)
                self.assertEqual(any("fatal GPU error" in msg for msg in failures), not expected)

    def test_custom_app_runtime_limits_are_consistent_for_guest_page_and_driver(self) -> None:
        parser = MOD.build_parser()
        html = (SCRIPT_PATH.parent.parent / "test" / "fex-browser-runner.html").read_text(encoding="utf-8")
        self.assertIn('const maximumRuntimeSeconds = runtimeProfile === "custom-app" ? 86400 : 2400;', html)
        self.assertIn("runtimeSeconds > maximumRuntimeSeconds", html)

        for seconds in (2350, 3600):
            args = parser.parse_args(["--profile", "custom-app", "--runtime-seconds", str(seconds)])
            self.assertEqual(args.runtime_seconds, seconds)
            self.assertEqual(MOD.max_runtime_seconds_for_profile(args.profile), 86400)
            url = MOD.build_runner_url(8080, args)
            self.assertIn(f"runtimeSeconds={seconds}", url)
            self.assertIn("profile=custom-app", url)

        self.assertEqual(parser.parse_args(["--profile", "custom-app"]).runtime_seconds, 1500)
        self.assertEqual(parser.parse_args(["--profile", "d3d11-scene"]).runtime_seconds, 1500)
        for argv in (
            ["--profile", "custom-app", "--runtime-seconds", "86401"],
            ["--profile", "d3d11-scene", "--runtime-seconds", "2401"],
        ):
            with redirect_stderr(StringIO()), self.assertRaises(SystemExit) as error:
                parser.parse_args(argv)
            self.assertEqual(error.exception.code, 2)

    def test_audio_probe_self_test_eval_parses_open_diag_whdr_wait_ms_code_cache_and_host_mem(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            eval_json = td_p / "eval.json"
            json_out = td_p / "summary.json"
            eval_json.write_text(
                json.dumps(
                    {
                        "ok": True,
                        "result": "PASS",
                        "page_errors": [],
                        "audio_status": "audio=audioworklet streams=1 chunks=12 frames=5292 rms=0.041 state=running openCalls=1 openFail=0 lastOpenError=none",
                        "host_mem": {
                            "peak_chrome_rss_mib": 3210.5,
                            "peak_swap_used_mib": 120.0,
                            "swap_used_mib_delta": 15.5,
                        },
                        "codeCacheStats": [
                            {
                                "round": 1,
                                "phase": "live",
                                "hits": 400,
                                "misses": 10,
                                "sharedModuleHits": 55,
                                "hostHydrateStats": {"requests": 2, "packedRebuilds": 1, "compiledModuleShares": 24},
                            }
                        ],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
                                "gpu_presents_delta": 0,
                                "machine_closed": True,
                                "timed_out": False,
                                "stalled": False,
                                "page_errors": [],
                                "console_text": "\n".join(
                                    [
                                        "AUDIO_PROBE_OPEN_OK",
                                        "AUDIO_PROBE_WRITE_OK",
                                        "AUDIO_PROBE_WHDR_DONE=1",
                                        "AUDIO_PROBE_WAIT_MS=340",
                                        "AUDIO_PROBE_OK",
                                        "DXVK_APP_EXIT=0",
                                        "::vm-test::pass",
                                    ]
                                ),
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval",
                    str(eval_json),
                    "--profile",
                    "audio-probe",
                    "--json-out",
                    str(json_out),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertTrue(summary["ok"])
            self.assertEqual(summary["audio_summary"]["streams"], 1)
            self.assertEqual(summary["audio_summary"]["chunks"], 12)
            self.assertEqual(summary["audio_summary"]["frames"], 5292)
            self.assertEqual(summary["audio_summary"]["openCalls"], 1)
            self.assertEqual(summary["audio_summary"]["openFail"], 0)
            self.assertEqual(summary["audio_summary"]["lastOpenError"], "none")
            self.assertIs(summary["audio_summary"]["whdr_done"], True)
            self.assertEqual(summary["audio_summary"]["wait_ms"], 340)
            self.assertEqual(summary["codeCacheSummary"]["sharedModuleHits"], 55)
            self.assertEqual(summary["codeCacheSummary"]["packedRebuilds"], 1)
            self.assertEqual(summary["codeCacheSummary"]["compiledModuleShares"], 24)
            self.assertEqual(summary["host_mem"]["peak_chrome_rss_mib"], 3210.5)
            self.assertEqual(summary["host_mem"]["swap_used_mib_delta"], 15.5)

    def test_audio_status_explicit_error_token_still_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            eval_json = td_p / "eval.json"
            json_out = td_p / "summary.json"
            eval_json.write_text(
                json.dumps(
                    {
                        "ok": True,
                        "result": "PASS",
                        "page_errors": [],
                        "audio_status": "audio=audioworklet state=running error=AudioContext_failed frames=0",
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
                                "gpu_presents_delta": 0,
                                "machine_closed": True,
                                "page_errors": [],
                                "console_text": "AUDIO_PROBE_OPEN_OK\nAUDIO_PROBE_WRITE_OK\nAUDIO_PROBE_OK\nDXVK_APP_EXIT=0\n::vm-test::pass",
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval",
                    str(eval_json),
                    "--profile",
                    "audio-probe",
                    "--json-out",
                    str(json_out),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 1)
            summary = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertFalse(summary["ok"])
            self.assertTrue(any("audio_status unhealthy" in f for f in summary["failures"]))

    def test_d3d9_cube_two_round_positive_and_no_draw_negative(self) -> None:
        d9_markers = [
            "DX9_CUBE_CREATEWIN_OK",
            "DX9_CUBE_CREATE9_OK",
            "DX9_CUBE_DEVICE_OK",
            "DX9_CUBE_RESOURCES_OK",
            "DX9_CUBE_FRAME0_OK",
            "DX9_CUBE_FRAMES_OK",
        ]
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            pos_eval = td_p / "d9_pos.json"
            pos_out = td_p / "d9_pos.summary.json"
            pos_eval.write_text(
                json.dumps(
                    {
                        "ok": True,
                        "result": "PASS",
                        "page_errors": [],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": d9_markers,
                                "gpu_presents_delta": 10,
                                "machine_closed": True,
                                "page_errors": [],
                                "geometry_check": {"ok": True, "nonBg": 12100},
                                "pixel_check": {"ok": True, "nonBgCount": 12100},
                            },
                            {
                                "round": 2,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": d9_markers,
                                "gpu_presents_delta": 10,
                                "machine_closed": True,
                                "page_errors": [],
                                "geometry_check": {"ok": True, "nonBg": 12120},
                                "pixel_check": {"ok": True, "nonBgCount": 12120},
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            res_pos = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(pos_eval),
                    "--profile", "d3d9-cube",
                    "--rounds", "2",
                    "--json-out", str(pos_out),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            pos_summary = json.loads(pos_out.read_text(encoding="utf-8"))
            self.assertTrue(pos_summary["ok"])
            self.assertEqual(pos_summary["rounds_count"], 2)
            self.assertEqual(pos_summary["gpu_presents"], 20)

            neg_eval = td_p / "d9_neg.json"
            neg_out = td_p / "d9_neg.summary.json"
            neg_eval.write_text(
                json.dumps(
                    {
                        "ok": True,
                        "result": "PASS",
                        "page_errors": [],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": d9_markers,
                                "gpu_presents_delta": 10,
                                "machine_closed": True,
                                "page_errors": [],
                                "geometry_check": {"ok": False, "nonBg": 0},
                                "pixel_check": {"ok": False, "nonBgCount": 0, "failureReasons": ["no-draw clear only"]},
                            },
                            {
                                "round": 2,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": d9_markers,
                                "gpu_presents_delta": 10,
                                "machine_closed": True,
                                "page_errors": [],
                                "geometry_check": {"ok": False, "nonBg": 0},
                                "pixel_check": {"ok": False, "nonBgCount": 0, "failureReasons": ["no-draw clear only"]},
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(neg_eval),
                    "--profile", "d3d9-cube",
                    "--rounds", "2",
                    "--expect-negative", "no-draw",
                    "--json-out", str(neg_out),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            neg_summary = json.loads(neg_out.read_text(encoding="utf-8"))
            self.assertTrue(neg_summary["ok"])
            self.assertTrue(neg_summary["negative_matched"])

            mixed_eval = td_p / "d9_mixed.json"
            mixed_out = td_p / "d9_mixed.summary.json"
            mixed_data = json.loads(neg_eval.read_text(encoding="utf-8"))
            mixed_data["rounds"][1]["geometry_check"] = {"ok": True, "nonBg": 12100}
            mixed_data["rounds"][1]["pixel_check"] = {"ok": True, "nonBgCount": 12100}
            mixed_eval.write_text(json.dumps(mixed_data), encoding="utf-8")
            res_mixed = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(mixed_eval),
                    "--profile", "d3d9-cube",
                    "--rounds", "2",
                    "--expect-negative", "no-draw",
                    "--json-out", str(mixed_out),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_mixed.returncode, 1)
            mixed_summary = json.loads(mixed_out.read_text(encoding="utf-8"))
            self.assertFalse(mixed_summary["ok"])
            self.assertFalse(mixed_summary["negative_matched"])
            self.assertTrue(any("passed in round(s) [2]" in f for f in mixed_summary["failures"]))

    def test_d3d11_cube_and_wow64_mode_validation_and_rounds_cli_guard(self) -> None:
        d11_markers = [
            "DX11_CUBE_CREATEWIN_OK",
            "DX11_CUBE_DEVICE_OK",
            "DX11_CUBE_SWAPCHAIN_OK",
            "DX11_CUBE_RESOURCES_OK",
            "DX11_CUBE_SHADERS_OK",
            "DX11_CUBE_FRAME0_OK",
            "DX11_CUBE_FRAMES_OK",
        ]
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            d11_eval = td_p / "d11_single.json"
            d11_out = td_p / "d11_single.summary.json"
            d11_eval.write_text(
                json.dumps(
                    {
                        "ok": True,
                        "result": "PASS",
                        "app_exit": 0,
                        "gpu_presents": 10,
                        "canvas_non_zero": 36269,
                        "page_errors": [],
                        "markers": d11_markers,
                        "geometry_check": {"ok": True, "nonBg": 36269},
                        "pixel_check": {"ok": True, "nonBgCount": 1},
                    }
                ),
                encoding="utf-8",
            )
            res_d11 = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(d11_eval),
                    "--profile", "d3d11-cube",
                    "--json-out", str(d11_out),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_d11.returncode, 1)
            d11_summary = json.loads(d11_out.read_text(encoding="utf-8"))
            self.assertTrue(any("pixel_check.nonBgCount=1, expected > 1" in f for f in d11_summary["failures"]))

            w_eval = td_p / "wow64.json"
            w_out = td_p / "wow64.summary.json"
            w_eval.write_text(
                json.dumps(
                    {
                        "ok": True,
                        "result": "PASS",
                        "page_errors": [],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": ["WOW64_D3D11_DRAW_OK"],
                                "gpu_presents_delta": 1,
                                "machine_closed": True,
                                "page_errors": [],
                                "pixel_check": {"ok": True, "nonBgCount": 256},
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(w_eval),
                    "--profile", "wow64-probe",
                    "--wow64-mode", "d3d11-draw",
                    "--json-out", str(w_out),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertTrue(json.loads(w_out.read_text(encoding="utf-8"))["ok"])

            res_wrong_mode = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(w_eval),
                    "--profile", "wow64-probe",
                    "--wow64-mode", "d3d9-draw",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_wrong_mode.returncode, 1)

            res_bad_rounds = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(w_eval),
                    "--rounds", "0",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_bad_rounds.returncode, 2)
            self.assertIn("invalid choice: 0", res_bad_rounds.stderr)

    def test_wow64_probe_all_six_modes_milestone_formatting_and_cli_guard(self) -> None:
        modes = (
            ("console", "WOW64_PROBE_OK"),
            ("gui", "WOW64_GUI_PROBE_OK"),
            ("d3d9", "WOW64_D3D9_PROBE_OK"),
            ("d3d11", "WOW64_D3D11_PROBE_OK"),
            ("d3d9-draw", "WOW64_D3D9_DRAW_OK"),
            ("d3d11-draw", "WOW64_D3D11_DRAW_OK"),
        )
        for _, marker in modes:
            self.assertIsNotNone(MOD.format_milestone_line(marker, 1.25))
        self.assertIsNotNone(MOD.format_milestone_line("WOW64_D3D11_DRAW_FAIL=pixel", 2.5))

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            for mode_name, marker in modes:
                is_draw = mode_name in ("d3d9-draw", "d3d11-draw")
                ev_p = td_p / f"{mode_name}.json"
                out_p = td_p / f"{mode_name}.summary.json"
                round_entry = {
                    "round": 1,
                    "result": "PASS",
                    "app_exit": 0,
                    "markers": [marker],
                    "gpu_presents_delta": 1 if is_draw else 0,
                    "machine_closed": True,
                    "page_errors": [],
                }
                if is_draw:
                    round_entry["pixel_check"] = {"ok": True, "nonBgCount": 256}
                ev_p.write_text(
                    json.dumps(
                        {
                            "ok": True,
                            "result": "PASS",
                            "page_errors": [],
                            "rounds": [round_entry],
                        }
                    ),
                    encoding="utf-8",
                )
                subprocess.run(
                    [
                        sys.executable,
                        str(SCRIPT_PATH),
                        "--self-test-eval", str(ev_p),
                        "--profile", "wow64-probe",
                        "--wow64-mode", mode_name,
                        "--json-out", str(out_p),
                    ],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                summary = json.loads(out_p.read_text(encoding="utf-8"))
                self.assertTrue(summary["ok"])
                self.assertEqual(summary["wow64_mode"], mode_name)

            res_bad = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--self-test-eval", str(td_p / "console.json"),
                    "--profile", "d3d9-cube",
                    "--wow64-mode", "gui",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_bad.returncode, 2)
            self.assertIn("--wow64-mode requires --profile wow64-probe", res_bad.stderr)

    def test_wow64_draw_validates_marker_and_non_background_pixels(self) -> None:
        import struct
        import zlib

        def write_png(path: Path, width: int, height: int, fn_rgb) -> None:
            raw = bytearray()
            for y in range(height):
                raw.append(0)
                for x in range(width):
                    r, g, b = fn_rgb(x, y)
                    raw.extend((r, g, b, 255))

            def chunk(tag: bytes, data: bytes) -> bytes:
                return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

            ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
            idat = zlib.compress(bytes(raw))
            path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            blank_png = td_p / "blank.png"
            draw_png = td_p / "draw.png"
            write_png(blank_png, 32, 32, lambda _x, _y: (0, 0, 0))
            write_png(draw_png, 32, 32, lambda x, y: (220, 40, 40) if (x < 16 and y < 16) else (0, 0, 0))

            for mode_name, marker in (("d3d9-draw", "WOW64_D3D9_DRAW_OK"), ("d3d11-draw", "WOW64_D3D11_DRAW_OK")):
                pass_ok, pass_fail, pass_sum = MOD.evaluate_acceptance(
                    {
                        "result": "PASS",
                        "page_errors": [],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": [marker],
                                "gpu_presents_delta": 1,
                                "machine_closed": True,
                                "page_errors": [],
                                "png_path": str(draw_png),
                                "canvas_non_zero": 256,
                            }
                        ],
                    },
                    required_markers=[marker],
                    require_gpu_presents=None,
                    mode="accept",
                    profile="wow64-probe",
                    wow64_mode=mode_name,
                )
                self.assertTrue(pass_ok, pass_fail)
                self.assertTrue(pass_sum["wow64_probe"]["probe_ok"])

                fail_ok, fail_reasons, _ = MOD.evaluate_acceptance(
                    {
                        "result": "PASS",
                        "page_errors": [],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": [marker],
                                "gpu_presents_delta": 0,
                                "machine_closed": True,
                                "page_errors": [],
                                "png_path": str(blank_png),
                                "canvas_non_zero": 0,
                            }
                        ],
                    },
                    required_markers=[marker],
                    require_gpu_presents=None,
                    mode="accept",
                    profile="wow64-probe",
                    wow64_mode=mode_name,
                )
                self.assertFalse(fail_ok)
                joined = "\n".join(fail_reasons)
                self.assertIn("gpu_presents_delta=0 < required 1", joined)
                self.assertIn("canvas_non_zero=0", joined)
                self.assertIn("pixel_check failed (wow64-probe)", joined)

                missing_px_ok, missing_px_reasons, _ = MOD.evaluate_acceptance(
                    {
                        "result": "PASS",
                        "page_errors": [],
                        "rounds": [
                            {
                                "round": 1,
                                "result": "PASS",
                                "app_exit": 0,
                                "markers": [marker],
                                "gpu_presents_delta": 1,
                                "machine_closed": True,
                                "page_errors": [],
                            }
                        ],
                    },
                    required_markers=[marker],
                    require_gpu_presents=None,
                    mode="accept",
                    profile="wow64-probe",
                    wow64_mode=mode_name,
                )
                self.assertFalse(missing_px_ok)
                self.assertIn("missing pixel evidence", "\n".join(missing_px_reasons))

    def test_d3d11_minigame_cdp_sequence_and_strict_acceptance(self) -> None:
        gameplay, exit_seq = MOD.build_minigame_cdp_sequence({"x": 10, "y": 20, "width": 640, "height": 480})
        keys = [p.get("key") for m, p in gameplay + exit_seq if m == "Input.dispatchKeyEvent" and p.get("type") == "keyDown"]
        self.assertEqual(keys, ["ArrowRight", "d", "Escape"])
        self.assertTrue(any(m == "Input.dispatchMouseEvent" and p.get("type") == "mousePressed" for m, p in gameplay))

        self.assertTrue(MOD.should_dispatch_input_probe(["MINIGAME_READY_OK"], profile="d3d11-minigame"))
        self.assertFalse(MOD.has_input_probe_finished(["MINIGAME_READY_OK"], profile="d3d11-minigame"))
        self.assertTrue(MOD.has_input_probe_finished(["MINIGAME_EXIT_OK"], profile="d3d11-minigame"))

        pass_ok, pass_fails, pass_sum = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                        "gpu_presents_delta": 2,
                        "machine_closed": True,
                        "page_errors": [],
                        "pixel_check": {"ok": True, "nonBgCount": 512},
                        "canvas_non_zero": 512,
                        "console_text": (
                            "MINIGAME_READY_OK\n"
                            "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                            "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:0\n"
                            "MINIGAME_FRAME_STATE=px:0.08,py:0.00,score:1\n"
                            "MINIGAME_INPUT_DELTA=dx:0.08,dy:0.00,dscore:1\n"
                            "MINIGAME_PIXEL_CHANGE=1\n"
                            "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1\n"
                            "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                            "MINIGAME_EXIT_OK\n"
                        ),
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
            require_gpu_presents=None,
            mode="accept",
            profile="d3d11-minigame",
        )
        self.assertTrue(pass_ok, pass_fails)
        self.assertEqual(
            pass_sum["minigame_frame_states"],
            ["px:0.00,py:0.00,score:0", "px:0.08,py:0.00,score:1"],
        )
        self.assertEqual(pass_sum["minigame_input_deltas"], ["dx:0.08,dy:0.00,dscore:1"])
        self.assertTrue(pass_sum["minigame_pixel_change"])
        self.assertEqual(len(pass_sum["minigame_pixel_readbacks"]), 2)
        self.assertEqual(pass_sum["minigame_pixel_readbacks"][0]["bg"], "0xff102040")
        self.assertEqual(pass_sum["minigame_pixel_readbacks"][1]["changed"], True)
        self.assertTrue(pass_sum["readback_changed"])
        self.assertTrue(pass_sum["readback_nonzero"])

        _, _, zero_sum = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                        "gpu_presents_delta": 2,
                        "machine_closed": True,
                        "page_errors": [],
                        "pixel_check": {"ok": True, "nonBgCount": 512},
                        "console_text": (
                            "MINIGAME_READY_OK\n"
                            "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                            "MINIGAME_PIXEL_READBACK=bg:0x00000000,player:0x00000000,changed:0\n"
                            "MINIGAME_FRAME_STATE=px:0.08,py:0.00,score:1\n"
                            "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                            "MINIGAME_EXIT_OK\n"
                        ),
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
            require_gpu_presents=None,
            mode="accept",
            profile="d3d11-minigame",
        )
        self.assertIs(zero_sum["readback_nonzero"], False)
        self.assertIs(zero_sum["readback_changed"], False)

        fail_ok, fail_reasons, _ = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["MINIGAME_READY_OK", "MINIGAME_EXIT_OK"],
                        "gpu_presents_delta": 1,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                            "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                        ),
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
            require_gpu_presents=None,
            mode="accept",
            profile="d3d11-minigame",
        )
        self.assertFalse(fail_ok)
        joined = "\n".join(fail_reasons)
        self.assertIn("missing required marker: MINIGAME_INPUT_CHANGED_FRAME_OK", joined)
        self.assertIn("gpu_presents_delta=1 < required 2", joined)
        self.assertIn("missing pixel evidence", joined)
        self.assertIn("requires >= 2 distinct MINIGAME_FRAME_STATE= states", joined)

    def test_merge_round_streamed_console_text_preserves_rolled_over_early_markers(self) -> None:
        streamed = [
            "DXVK_RUNNER_START profile=startup-split",
            "SPLIT_NOOP_LAUNCH ts_ms=1000",
            "SPLIT_NOOP_ENTRY",
            "SPLIT_NOOP_EXIT status=0 ts_ms=1050 dt_ms=50",
            "0024:trace:loaddll:verbose_noise_1",
            "SPLIT_WIN_LAUNCH ts_ms=1100",
            "SPLIT_WIN_ENTRY",
        ]
        # Simulate DOM log rollover dropping SPLIT_NOOP_LAUNCH and DXVK_RUNNER_START from rounds_data[0]
        rounds_data = [
            {
                "round": 1,
                "result": "PASS",
                "app_exit": 0,
                "markers": [
                    "SPLIT_NOOP_ENTRY",
                    "SPLIT_NOOP_EXIT",
                    "SPLIT_WIN_LAUNCH",
                    "SPLIT_WIN_ENTRY",
                    "SPLIT_WIN_CREATEWIN_OK",
                    "SPLIT_WIN_FIRST_MSG_OK",
                    "SPLIT_WIN_EXIT",
                    "STARTUP_SPLIT_OK",
                ],
                "gpu_presents_delta": 0,
                "machine_closed": True,
                "page_errors": [],
                "console_text": "0024:trace:loaddll:verbose_noise_1\nSPLIT_WIN_CREATEWIN_OK\nSPLIT_WIN_FIRST_MSG_OK\nSPLIT_WIN_EXIT status=0 ts_ms=1300 dt_ms=200\nSTARTUP_SPLIT_OK=1\n",
            }
        ]
        MOD.merge_round_streamed_console_text(rounds_data, streamed, {1: (0, len(streamed))})
        ok, fails, _ = MOD.evaluate_acceptance(
            {"result": "PASS", "page_errors": [], "rounds": rounds_data},
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["startup-split"]),
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        self.assertIn("SPLIT_NOOP_LAUNCH", rounds_data[0]["console_text"])
        self.assertIn("DXVK_RUNNER_START", rounds_data[0]["console_text"])

    def test_d3d11_minigame_two_phase_cdp_dispatch_waits_for_input_changed(self) -> None:
        class FakeLocator:
            def bounding_box(self):
                return {"x": 0.0, "y": 0.0, "width": 640.0, "height": 480.0}

        class FakePage:
            def evaluate(self, _script):
                return {"ready": True, "selector": "#fex-display", "width": 640, "height": 480}

            def locator(self, _sel):
                return FakeLocator()

        class FakeCDP:
            def __init__(self):
                self.events = []

            def send(self, method, params):
                self.events.append((method, params))

        cdp = FakeCDP()
        page = FakePage()
        lines = ["MINIGAME_READY_OK"]
        attempts = {}
        pushes = {}
        not_ready = set()
        ts_map = {}
        phase_map = {}
        t = [10.0]

        # Phase 1: before MINIGAME_INPUT_CHANGED_FRAME_OK, sends ONLY gameplay_seq (no Escape)
        dispatched1 = MOD.maybe_dispatch_input_probe(
            profile="d3d11-minigame",
            interactive=False,
            done_count=0,
            console_lines=lines,
            round_console_start=0,
            injected_attempts=attempts,
            last_push_count_by_round=pushes,
            not_ready_logged_rounds=not_ready,
            cdp_session=cdp,
            page=page,
            last_dispatch_ts_by_round=ts_map,
            minigame_phase_by_round=phase_map,
            now_fn=lambda: t[0],
        )
        self.assertTrue(dispatched1)
        keys1 = [p.get("key") for m, p in cdp.events if m == "Input.dispatchKeyEvent" and p.get("type") == "keyDown"]
        self.assertEqual(keys1, ["ArrowRight", "d"])
        self.assertEqual(phase_map[1], "gameplay")

        # Phase 2: once MINIGAME_INPUT_CHANGED_FRAME_OK arrives, sends ONLY exit_seq (Escape) immediately
        cdp.events.clear()
        t[0] = 10.5
        lines.append("MINIGAME_INPUT_CHANGED_FRAME_OK")
        dispatched2 = MOD.maybe_dispatch_input_probe(
            profile="d3d11-minigame",
            interactive=False,
            done_count=0,
            console_lines=lines,
            round_console_start=0,
            injected_attempts=attempts,
            last_push_count_by_round=pushes,
            not_ready_logged_rounds=not_ready,
            cdp_session=cdp,
            page=page,
            last_dispatch_ts_by_round=ts_map,
            minigame_phase_by_round=phase_map,
            now_fn=lambda: t[0],
        )
        self.assertTrue(dispatched2)
        keys2 = [p.get("key") for m, p in cdp.events if m == "Input.dispatchKeyEvent" and p.get("type") == "keyDown"]
        self.assertEqual(keys2, ["Escape"])
        self.assertEqual(phase_map[1], "exit")

        # Once MINIGAME_EXIT_OK arrives, no further dispatches occur
        cdp.events.clear()
        t[0] = 15.0
        lines.append("MINIGAME_EXIT_OK")
        dispatched3 = MOD.maybe_dispatch_input_probe(
            profile="d3d11-minigame",
            interactive=False,
            done_count=0,
            console_lines=lines,
            round_console_start=0,
            injected_attempts=attempts,
            last_push_count_by_round=pushes,
            not_ready_logged_rounds=not_ready,
            cdp_session=cdp,
            page=page,
            last_dispatch_ts_by_round=ts_map,
            minigame_phase_by_round=phase_map,
            now_fn=lambda: t[0],
        )
        self.assertFalse(dispatched3)
        self.assertEqual(cdp.events, [])

    def test_format_acceptance_table_minigame_and_wow64_default_runtime_seconds(self) -> None:
        table = MOD.format_acceptance_table(
            {
                "ok": True,
                "mode": "accept",
                "profile": "d3d11-minigame",
                "expect_negative": None,
                "negative_matched": False,
                "rounds_count": 1,
                "gpu_presents": 4,
                "failures": [],
                "minigame_frame_states": ["px:0.00,py:0.00,score:0", "px:0.08,py:0.00,score:1"],
                "minigame_pixel_change": True,
                "rounds": [],
            }
        )
        self.assertIn("minigame_states=2", table)
        self.assertIn("minigame_pixel_change=true", table)

        parser = MOD.build_parser()
        self.assertEqual(parser.parse_args(["--profile", "wow64-probe", "--wow64-mode", "d3d11-draw"]).runtime_seconds, 2400)
        self.assertEqual(parser.parse_args(["--profile", "wow64-probe", "--wow64-mode", "d3d9-draw"]).runtime_seconds, 2100)
        for wm in ("d3d9", "d3d11"):
            parsed = parser.parse_args(["--profile", "wow64-probe", "--wow64-mode", wm])
            self.assertEqual(parsed.runtime_seconds, 1800)
        self.assertEqual(parser.parse_args(["--profile", "wow64-probe", "--wow64-mode", "console"]).runtime_seconds, 1500)
        self.assertEqual(
            parser.parse_args(["--profile", "wow64-probe", "--wow64-mode", "d3d9", "--runtime-seconds", "900"]).runtime_seconds,
            900,
        )

    def test_maybe_capture_live_minigame_snapshot_keeps_best_nonzero_sample(self) -> None:
        class FakePage:
            def __init__(self):
                self.samples = [
                    {"nonZero": 420, "sum": 9000, "uniq": 4, "hash": "aa", "presents": 3, "gs": "presents=3"},
                    {"nonZero": 850, "sum": 18000, "uniq": 6, "hash": "bb", "presents": 4, "gs": "presents=4"},
                ]
                self.idx = 0

            def evaluate(self, _js):
                val = self.samples[self.idx]
                self.idx += 1
                return val

        with tempfile.TemporaryDirectory() as td:
            cap_path = Path(td) / "cap.png"
            captured_rounds = {}
            captured_paths = []
            captured_phases = set()
            page = FakePage()

            def fake_cap(p: Path) -> bool:
                p.write_bytes(b"PNG")
                captured_paths.append(p.name)
                return True

            lines = ["MINIGAME_READY_OK"]
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=lines,
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=None,
                page=page,
                capture_png=cap_path,
                captured_rounds=captured_rounds,
                capture_canvas_png_fn=fake_cap,
            )
            self.assertEqual(best["nonZero"], 420)
            self.assertIn((1, "ready"), captured_phases)

            lines.append("MINIGAME_INPUT_CHANGED_FRAME_OK")
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=lines,
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=best,
                page=page,
                capture_png=cap_path,
                captured_rounds=captured_rounds,
                capture_canvas_png_fn=fake_cap,
            )
            self.assertEqual(best["nonZero"], 850)
            self.assertEqual(best["presents"], 4)
            self.assertIn((1, "input_changed"), captured_phases)
            self.assertIn("cap.round1.ready.png", captured_paths)
            self.assertIn("cap.round1.input_changed.png", captured_paths)
            self.assertEqual(captured_rounds[1], Path(td) / "cap.round1.png")

    def test_minigame_input_changed_waits_for_gpu_presents_to_advance(self) -> None:
        class DelayedPresentPage:
            def __init__(self):
                self.status_polls = 0
                self.canvas_evals = 0

            def evaluate(self, js):
                if "#gpu-status" in js and "getImageData" not in js:
                    self.status_polls += 1
                    # Advance presents from 3 -> 4 on the 3rd poll (300ms)
                    presents = 4 if self.status_polls >= 3 else 3
                    return f"gpu=webgpu:swiftshader presents={presents} (640x480)"
                self.canvas_evals += 1
                if self.canvas_evals == 1:
                    return {"nonZero": 400, "sum": 8000, "uniq": 4, "hash": "r1", "presents": 3, "gs": "presents=3"}
                if self.canvas_evals == 2:
                    return {"nonZero": 400, "sum": 8000, "uniq": 4, "hash": "r1", "presents": 3, "gs": "presents=3"}
                return {"nonZero": 650, "sum": 12000, "uniq": 5, "hash": "ic1", "presents": 4, "gs": "presents=4"}

        with tempfile.TemporaryDirectory() as td:
            cap_path = Path(td) / "cap.png"
            captured_rounds: dict[int, Path] = {}
            captured_phases: set[tuple[int, str]] = set()
            ready_presents_by_round: dict[int, int] = {}
            clock = [0.0]
            sleeps: list[float] = []

            def fake_now() -> float:
                return clock[0]

            def fake_sleep(dt: float) -> None:
                sleeps.append(dt)
                clock[0] += dt

            def fake_cap(p: Path) -> bool:
                p.write_bytes(b"PNG")
                return True

            page = DelayedPresentPage()
            lines = ["MINIGAME_READY_OK"]
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=lines,
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=None,
                page=page,
                capture_png=cap_path,
                captured_rounds=captured_rounds,
                capture_canvas_png_fn=fake_cap,
                ready_presents_by_round=ready_presents_by_round,
                now_fn=fake_now,
                sleep_fn=fake_sleep,
            )
            self.assertEqual(ready_presents_by_round[1], 3)

            lines.append("MINIGAME_INPUT_CHANGED_FRAME_OK")
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=lines,
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=best,
                page=page,
                capture_png=cap_path,
                captured_rounds=captured_rounds,
                capture_canvas_png_fn=fake_cap,
                ready_presents_by_round=ready_presents_by_round,
                now_fn=fake_now,
                sleep_fn=fake_sleep,
            )
            self.assertEqual(page.status_polls, 3)
            self.assertEqual(len(sleeps), 3)
            self.assertEqual(best["presents"], 4)
            self.assertEqual(best["nonZero"], 650)
            self.assertTrue((Path(td) / "cap.round1.input_changed.png").is_file())

    def test_minigame_input_changed_waits_for_hash_change_past_stale_present(self) -> None:
        class StalePresentThenNewHashPage:
            def __init__(self):
                self.status_polls = 0
                self.canvas_evals = 0

            def evaluate(self, js):
                if "#gpu-status" in js and "getImageData" not in js:
                    self.status_polls += 1
                    # Poll 1: presents=4 (pre-input queued frame, still hash r1); Poll 2: presents=5 (moved frame, hash ic2)
                    presents = 4 if self.status_polls == 1 else 5
                    return f"gpu=webgpu:swiftshader presents={presents} (640x480)"
                self.canvas_evals += 1
                if self.canvas_evals <= 3:
                    return {"nonZero": 400, "sum": 8000, "uniq": 4, "hash": "r1", "presents": 3 if self.canvas_evals < 3 else 4, "gs": "presents=3"}
                return {"nonZero": 700, "sum": 14000, "uniq": 5, "hash": "ic2", "presents": 5, "gs": "presents=5"}

        with tempfile.TemporaryDirectory() as td:
            cap_path = Path(td) / "cap.png"
            captured_phases: set[tuple[int, str]] = set()
            ready_presents_by_round: dict[int, int] = {}
            ready_hashes_by_round: dict[int, str] = {}
            clock = [0.0]
            sleeps: list[float] = []

            def fake_now() -> float:
                return clock[0]

            def fake_sleep(dt: float) -> None:
                sleeps.append(dt)
                clock[0] += dt

            def fake_cap(p: Path) -> bool:
                p.write_bytes(b"PNG")
                return True

            page = StalePresentThenNewHashPage()
            lines = ["MINIGAME_READY_OK"]
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=lines,
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=None,
                page=page,
                capture_png=cap_path,
                captured_rounds={},
                capture_canvas_png_fn=fake_cap,
                ready_presents_by_round=ready_presents_by_round,
                ready_hashes_by_round=ready_hashes_by_round,
                now_fn=fake_now,
                sleep_fn=fake_sleep,
            )
            self.assertEqual(ready_hashes_by_round[1], "r1")

            lines.append("MINIGAME_INPUT_CHANGED_FRAME_OK")
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=lines,
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=best,
                page=page,
                capture_png=cap_path,
                captured_rounds={},
                capture_canvas_png_fn=fake_cap,
                ready_presents_by_round=ready_presents_by_round,
                ready_hashes_by_round=ready_hashes_by_round,
                now_fn=fake_now,
                sleep_fn=fake_sleep,
            )
            self.assertEqual(page.status_polls, 2)
            self.assertEqual(len(sleeps), 2)
            self.assertEqual(best["hash"], "ic2")
            self.assertEqual(best["presents"], 5)

    def test_minigame_exit_phase_resets_attempt_budget(self) -> None:
        from unittest import mock

        class FakeCdp:
            def __init__(self):
                self.methods = []

            def send(self, method, params):
                self.methods.append((method, params))

        class FakePage:
            def evaluate(self, js):
                if "multi-windows" in js:
                    return {"ready": True, "selector": "#fex-display", "width": 640, "height": 480, "hidden": False, "multiCanvasCount": 0}
                return {"pushCount": 10, "ringCount": 0, "hasWaylandCompositor": True}

            def locator(self, _sel):
                class Box:
                    def bounding_box(self_inner):
                        return {"x": 0.0, "y": 0.0, "width": 640.0, "height": 480.0}
                return Box()

        cdp = FakeCdp()
        page = FakePage()
        injected_attempts = {1: 8}
        minigame_phase_by_round = {1: "gameplay"}
        console_lines = ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK"]
        with mock.patch.object(MOD, "dispatch_input_probe_cdp", return_value=True) as disp_mock:
            ok = MOD.maybe_dispatch_input_probe(
                profile="d3d11-minigame",
                interactive=False,
                done_count=0,
                console_lines=console_lines,
                round_console_start=0,
                injected_attempts=injected_attempts,
                last_push_count_by_round={},
                not_ready_logged_rounds=set(),
                cdp_session=cdp,
                page=page,
                last_dispatch_ts_by_round={1: 100.0},
                minigame_phase_by_round=minigame_phase_by_round,
                max_attempts=8,
                now_fn=lambda: 100.5,
            )
        self.assertTrue(ok)
        self.assertEqual(injected_attempts[1], 1)
        self.assertEqual(minigame_phase_by_round[1], "exit")
        disp_mock.assert_called_once_with(cdp, page, profile="d3d11-minigame", minigame_phase="exit")

    def test_verify_profile_png_file_rejects_cursor_sized_png_for_minigame(self) -> None:
        import struct
        import zlib

        def write_two_color_png(path: Path, width: int, height: int) -> None:
            rows = bytearray()
            for y in range(height):
                rows.append(0)
                for x in range(width):
                    if x < width // 2 and y < height // 2:
                        rows.extend((0, 255, 0))
                    else:
                        rows.extend((16, 32, 64))

            def chunk(tag: bytes, data: bytes) -> bytes:
                return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

            ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
            idat = zlib.compress(bytes(rows))
            path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))

        with tempfile.TemporaryDirectory() as tmp:
            small_png = Path(tmp) / "cursor_16x16.png"
            valid_png = Path(tmp) / "game_64x64.png"
            write_two_color_png(small_png, 16, 16)
            write_two_color_png(valid_png, 64, 64)

            bad = MOD.verify_profile_png_file(small_png, "d3d11-minigame")
            self.assertFalse(bad.get("ok"))
            self.assertIn("64x64", str(bad.get("error", "")))

            good = MOD.verify_profile_png_file(valid_png, "d3d11-minigame")
            self.assertTrue(good.get("ok"), good)
            self.assertEqual(good.get("width"), 64)
            self.assertEqual(good.get("height"), 64)

            eval_ok, eval_fails, _ = MOD.evaluate_acceptance(
                {
                    "result": "PASS",
                    "page_errors": [],
                    "rounds": [
                        {
                            "round": 1,
                            "result": "PASS",
                            "app_exit": 0,
                            "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                            "gpu_presents_delta": 2,
                            "machine_closed": True,
                            "page_errors": [],
                            "png_path": str(small_png),
                            "console_text": (
                                "MINIGAME_READY_OK\n"
                                "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                                "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1\n"
                                "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                                "MINIGAME_EXIT_OK\n"
                            ),
                        }
                    ],
                },
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
                require_gpu_presents=None,
                mode="accept",
                profile="d3d11-minigame",
            )
            self.assertFalse(eval_ok)
            self.assertTrue(any("64x64" in f for f in eval_fails), eval_fails)

    def test_capture_canvas_png_from_page_uses_selected_selector_and_data_url(self) -> None:
        import base64

        png_bytes = b"\x89PNG\r\n\x1a\nfake"
        b64 = base64.b64encode(png_bytes).decode("ascii")

        class FakeLocator:
            def __init__(self, target_bytes: bytes):
                self.target_bytes = target_bytes
                self.screenshotted = False

            def is_visible(self) -> bool:
                return True

            def screenshot(self, path: str) -> None:
                self.screenshotted = True
                Path(path).write_bytes(self.target_bytes)

        class FakePage:
            def __init__(self, eval_ret):
                self.eval_ret = eval_ret
                self.selectors = []
                self.loc = FakeLocator(b"screenshot-png")

            def evaluate(self, _js: str):
                return self.eval_ret

            def locator(self, sel: str):
                self.selectors.append(sel)
                return self.loc

        with tempfile.TemporaryDirectory() as tmp:
            p1 = Path(tmp) / "from_data_url.png"
            page1 = FakePage({"selector": '#multi-windows canvas[data-fex-cdp-target="1"]', "dataUrl": f"data:image/png;base64,{b64}"})
            self.assertTrue(MOD.capture_canvas_png_from_page(page1, p1))
            self.assertEqual(p1.read_bytes(), png_bytes)
            self.assertEqual(page1.selectors, [])

            p2 = Path(tmp) / "from_locator.png"
            page2 = FakePage({"selector": '#multi-windows canvas[data-fex-cdp-target="1"]', "dataUrl": ""})
            self.assertTrue(MOD.capture_canvas_png_from_page(page2, p2))
            self.assertEqual(page2.selectors, ['#multi-windows canvas[data-fex-cdp-target="1"]'])
            self.assertTrue(page2.loc.screenshotted)
            self.assertEqual(p2.read_bytes(), b"screenshot-png")

    def test_d3d11_minigame_rejects_all_black_png_zero_canvas_and_all_zero_readback_and_collects_gpu_errors(self) -> None:
        import struct
        import zlib

        def write_solid_png(path: Path, width: int, height: int, rgb_tuple: tuple[int, int, int]) -> None:
            rows = bytearray()
            for _ in range(height):
                rows.append(0)
                for _ in range(width):
                    rows.extend(rgb_tuple)

            def chunk(tag: bytes, data: bytes) -> bytes:
                return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

            ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
            idat = zlib.compress(bytes(rows))
            path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))

        with tempfile.TemporaryDirectory() as tmp:
            black_png = Path(tmp) / "black_64x64.png"
            write_solid_png(black_png, 64, 64, (0, 0, 0))
            px_res = MOD.verify_wow64_draw_png_file(black_png)
            self.assertFalse(px_res.get("ok"))
            self.assertEqual(px_res.get("nonZeroCount"), 0)

            base_round = {
                "round": 1,
                "result": "PASS",
                "app_exit": 0,
                "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                "gpu_presents_delta": 2,
                "machine_closed": True,
                "page_errors": [],
                "pixel_check": {"ok": True, "nonBgCount": 512},
                "console_text": (
                    "MINIGAME_READY_OK\n"
                    "[fex-gpu-error] Validation error on Queue\n"
                    "[fex-gpu-service] uncapturederror: copyTextureToBuffer missing COPY_SRC\n"
                    "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                    "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1\n"
                    "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1\n"
                    "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                    "MINIGAME_EXIT_OK\n"
                ),
            }
            # 1. canvas_non_zero=0 must FAIL even in multi-round mode
            cnz_zero_ok, cnz_zero_fails, cnz_zero_sum = MOD.evaluate_acceptance(
                {"result": "PASS", "page_errors": [], "canvas_non_zero": 0, "rounds": [dict(base_round)]},
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
                require_gpu_presents=None,
                mode="accept",
                profile="d3d11-minigame",
            )
            self.assertFalse(cnz_zero_ok)
            self.assertTrue(any("canvas_non_zero" in f for f in cnz_zero_fails), cnz_zero_fails)
            self.assertEqual(
                cnz_zero_sum.get("gpu_errors"),
                [
                    "[fex-gpu-error] Validation error on Queue",
                    "[fex-gpu-service] uncapturederror: copyTextureToBuffer missing COPY_SRC",
                ],
            )

            # 2. All-zero MINIGAME_PIXEL_READBACK must FAIL when minigame_frame_diff is missing
            rb_zero_round = dict(base_round)
            rb_zero_round["console_text"] = (
                "MINIGAME_READY_OK\n"
                "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                "MINIGAME_PIXEL_READBACK=bg:0x00000000,player:0x00000000,changed:0\n"
                "MINIGAME_FRAME_STATE=px:0.10,py:0.00,score:1\n"
                "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                "MINIGAME_EXIT_OK\n"
            )
            rb_zero_ok, rb_zero_fails, rb_zero_sum = MOD.evaluate_acceptance(
                {"result": "PASS", "page_errors": [], "canvas_non_zero": 512, "rounds": [rb_zero_round]},
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
                require_gpu_presents=None,
                mode="accept",
                profile="d3d11-minigame",
            )
            self.assertFalse(rb_zero_ok)
            self.assertFalse(rb_zero_sum["ok"])
            self.assertTrue(any("MINIGAME_PIXEL_READBACK all-zero" in f for f in rb_zero_fails), rb_zero_fails)

            # 3. All-zero MINIGAME_PIXEL_READBACK is diagnostic (readback_nonzero=False) and PASSES when canvas_non_zero>0 AND minigame_frame_diff.ok==True
            rb_zero_with_diff_round = dict(rb_zero_round)
            rb_zero_with_diff_round["minigame_frame_diff"] = {
                "ok": True,
                "differingPixels": 256,
                "readyNonZero": 512,
                "inputChangedNonZero": 520,
                "width": 64,
                "height": 64,
            }
            diff_pass_ok, diff_pass_fails, diff_pass_sum = MOD.evaluate_acceptance(
                {"result": "PASS", "page_errors": [], "canvas_non_zero": 512, "rounds": [rb_zero_with_diff_round]},
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
                require_gpu_presents=None,
                mode="accept",
                profile="d3d11-minigame",
            )
            self.assertTrue(diff_pass_ok, diff_pass_fails)
            self.assertTrue(diff_pass_sum["ok"])
            self.assertIs(diff_pass_sum["readback_nonzero"], False)

    def test_compare_minigame_phase_pngs_and_evaluate_acceptance_gate(self) -> None:
        import struct
        import zlib

        def write_rect_png(path: Path, width: int, height: int, rect_x: int) -> None:
            rows = bytearray()
            for y in range(height):
                rows.append(0)
                for x in range(width):
                    if rect_x <= x < rect_x + 16 and 16 <= y < 32:
                        rows.extend((0, 255, 0))
                    else:
                        rows.extend((16, 32, 64))

            def chunk(tag: bytes, data: bytes) -> bytes:
                return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

            ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
            idat = zlib.compress(bytes(rows))
            path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))

        with tempfile.TemporaryDirectory() as tmp:
            base_png = Path(tmp) / "shot.round1.png"
            ready_png = Path(tmp) / "shot.round1.ready.png"
            ic_moved_png = Path(tmp) / "shot.round1.input_changed.png"
            other_size_png = Path(tmp) / "other.png"
            write_rect_png(base_png, 64, 64, 8)
            write_rect_png(ready_png, 64, 64, 8)
            write_rect_png(ic_moved_png, 64, 64, 24)
            write_rect_png(other_size_png, 80, 64, 8)

            moved_diff = MOD.compare_minigame_phase_pngs(ready_png, ic_moved_png)
            self.assertTrue(moved_diff["ok"], moved_diff)
            self.assertGreater(moved_diff["differingPixels"], 10)
            self.assertGreater(moved_diff["readyNonZero"], 1)
            self.assertGreater(moved_diff["inputChangedNonZero"], 1)
            self.assertEqual(moved_diff["width"], 64)
            self.assertEqual(moved_diff["height"], 64)

            mismatch_diff = MOD.compare_minigame_phase_pngs(ready_png, other_size_png)
            self.assertFalse(mismatch_diff["ok"])
            self.assertIn("dimension mismatch", str(mismatch_diff.get("error", "")))

            # Positive evaluate_acceptance with round1.ready.png & round1.input_changed.png
            pass_ok, pass_fails, pass_sum = MOD.evaluate_acceptance(
                {
                    "result": "PASS",
                    "page_errors": [],
                    "canvas_non_zero": 4096,
                    "rounds": [
                        {
                            "round": 1,
                            "result": "PASS",
                            "app_exit": 0,
                            "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                            "gpu_presents_delta": 2,
                            "machine_closed": True,
                            "page_errors": [],
                            "png_path": str(base_png),
                            "console_text": (
                                "MINIGAME_READY_OK\n"
                                "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                                "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1\n"
                                "MINIGAME_FRAME_STATE=px:0.20,py:0.00,score:1\n"
                                "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                                "MINIGAME_EXIT_OK\n"
                            ),
                        }
                    ],
                },
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
                require_gpu_presents=None,
                mode="accept",
                profile="d3d11-minigame",
            )
            self.assertTrue(pass_ok, pass_fails)
            self.assertTrue(pass_sum["minigame_frame_diff"]["ok"])

            # Negative: identical ready & input_changed frames must fail
            write_rect_png(ic_moved_png, 64, 64, 8)
            same_diff = MOD.compare_minigame_phase_pngs(ready_png, ic_moved_png)
            self.assertFalse(same_diff["ok"])
            self.assertEqual(same_diff["differingPixels"], 0)
            fail_ok, fail_reasons, fail_sum = MOD.evaluate_acceptance(
                {
                    "result": "PASS",
                    "page_errors": [],
                    "canvas_non_zero": 4096,
                    "rounds": [
                        {
                            "round": 1,
                            "result": "PASS",
                            "app_exit": 0,
                            "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                            "gpu_presents_delta": 2,
                            "machine_closed": True,
                            "page_errors": [],
                            "png_path": str(base_png),
                            "console_text": (
                                "MINIGAME_READY_OK\n"
                                "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                                "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1\n"
                                "MINIGAME_FRAME_STATE=px:0.20,py:0.00,score:1\n"
                                "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                                "MINIGAME_EXIT_OK\n"
                            ),
                        }
                    ],
                },
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
                require_gpu_presents=None,
                mode="accept",
                profile="d3d11-minigame",
            )
            self.assertFalse(fail_ok)
            self.assertFalse(fail_sum["ok"])
            self.assertTrue(any("minigame_frame_diff failed" in f for f in fail_reasons), fail_reasons)

    def test_gpu_trace_lines_gpu_status_and_acceptance_table_fields(self) -> None:
        trace_lines = [
            "[fex-gpu-trace] beginRenderPass target=sc0",
            "[fex-gpu-trace] draw count=6",
            "[fex-gpu-trace] present sc=1 slot=0 scImg=2 dirty=true src=2 presentMode=swiftshader-readback",
        ]
        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "gpu_status": "gpu=webgpu:swiftshader presents=4 (640x480)",
                "canvas_non_zero": 4096,
                "gpu_trace_lines": trace_lines,
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                        "gpu_presents_delta": 2,
                        "machine_closed": True,
                        "page_errors": [],
                        "pixel_check": {"ok": True, "nonBgCount": 512},
                        "minigame_frame_diff": {"ok": True, "differingPixels": 320, "readyNonZero": 500, "inputChangedNonZero": 520, "width": 64, "height": 64},
                        "console_text": (
                            "MINIGAME_READY_OK\n"
                            "[fex-gpu-error] Validation error\n"
                            "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                            "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1\n"
                            "MINIGAME_FRAME_STATE=px:0.20,py:0.00,score:1\n"
                            "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                            "MINIGAME_EXIT_OK\n"
                        ),
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
            require_gpu_presents=None,
            mode="accept",
            profile="d3d11-minigame",
            gpu_trace=True,
        )
        self.assertTrue(ok, fails)
        self.assertEqual(summary["gpu_status"], "gpu=webgpu:swiftshader presents=4 (640x480)")
        self.assertEqual(summary["gpu_trace_lines"], trace_lines)
        self.assertEqual(summary["gpu_trace_count"], 3)
        self.assertEqual(summary["presentMode"], "swiftshader-readback")
        self.assertEqual(summary["present_modes"], ["swiftshader-readback"])
        table = MOD.format_acceptance_table(summary)
        self.assertIn("minigame_diff=320", table)
        self.assertIn("gpu_errors=1", table)
        self.assertIn("gpu_trace=3", table)
        self.assertIn("presentMode=swiftshader-readback", table)

    def test_gpu_present_pixel_samples_extraction_and_summary(self) -> None:
        samples = MOD.extract_gpu_present_pixel_samples(
            'other\n[fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":1024,"centerRgba":[16,32,64,255]}\n'
            '[fex-gpu-present-px] raw-fallback\n'
        )
        self.assertEqual(len(samples), 2)
        self.assertEqual(samples[0]["present"], 1)
        self.assertEqual(samples[0]["nonZero"], 1024)
        self.assertEqual(samples[1], "[fex-gpu-present-px] raw-fallback")

        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "canvas_non_zero": 4096,
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["MINIGAME_READY_OK", "MINIGAME_INPUT_CHANGED_FRAME_OK", "MINIGAME_EXIT_OK"],
                        "gpu_presents_delta": 2,
                        "machine_closed": True,
                        "page_errors": [],
                        "pixel_check": {"ok": True, "nonBgCount": 512},
                        "minigame_frame_diff": {"ok": True, "differingPixels": 200, "readyNonZero": 500, "inputChangedNonZero": 520, "width": 64, "height": 64},
                        "console_text": (
                            "MINIGAME_READY_OK\n"
                            '[fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":2048,"centerRgba":[0,255,0,255]}\n'
                            "MINIGAME_FRAME_STATE=px:0.00,py:0.00,score:0\n"
                            "MINIGAME_PIXEL_READBACK=bg:0xff102040,player:0xff00ff00,changed:1\n"
                            "MINIGAME_FRAME_STATE=px:0.20,py:0.00,score:1\n"
                            "MINIGAME_INPUT_CHANGED_FRAME_OK\n"
                            "MINIGAME_EXIT_OK\n"
                        ),
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["d3d11-minigame"]),
            require_gpu_presents=None,
            mode="accept",
            profile="d3d11-minigame",
        )
        self.assertTrue(ok, fails)
        self.assertEqual(
            summary.get("gpu_present_pixel_samples"),
            [{"present": 1, "w": 640, "h": 480, "nonZero": 2048, "centerRgba": [0, 255, 0, 255]}],
        )

    def test_live_gpu_log_forwarding_and_startup_split_sample_counts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            log_path = Path(tmp) / "run.log"
            trace_lines: list[str] = []
            with log_path.open("w", encoding="utf-8") as lf:
                MOD.emit_live_gpu_console_lines(
                    "[fex-gpu-error] Validation error on Queue",
                    gpu_trace=True,
                    gpu_trace_lines=trace_lines,
                    log_f=lf,
                )
                MOD.emit_live_gpu_console_lines(
                    "[fex-gpu-trace] draw count=6",
                    gpu_trace=True,
                    gpu_trace_lines=trace_lines,
                    log_f=lf,
                )
                MOD.emit_live_gpu_console_lines(
                    '[fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":1024}',
                    gpu_trace=True,
                    gpu_trace_lines=trace_lines,
                    log_f=lf,
                )
            logged = log_path.read_text(encoding="utf-8")
            self.assertIn("GPU_ERROR_LIVE: [fex-gpu-error] Validation error on Queue", logged)
            self.assertIn("GPU_TRACE_LIVE: [fex-gpu-trace] draw count=6", logged)
            self.assertIn('GPU_PRESENT_PX_LIVE: [fex-gpu-present-px] {"present":1,"w":640,"h":480,"nonZero":1024}', logged)

        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": list(MOD.PROFILE_REQUIRED_MARKERS["startup-split"]),
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "[EXPLORER] [fex-sample] mod=ntdll.dll\n"
                            "[EXPLORER] [fex-sample] mod=kernel32.dll\n"
                            "[APP] [fex-sample] mod=user32.dll\n"
                            "STARTUP_SPLIT_OK noop_ms=120 win_ms=340\n"
                        ),
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["startup-split"]),
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        self.assertEqual(summary.get("app_sample_count"), 1)
        self.assertEqual(summary.get("explorer_sample_count"), 2)

    def test_vulkan_readback_profile_defaults_and_acceptance(self) -> None:
        parser = MOD.build_parser()
        parsed = parser.parse_args(["--profile", "vulkan-readback"])
        self.assertEqual(parsed.runtime_seconds, 300)

        pass_ok, pass_fails, pass_sum = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["VK_READBACK_COHERENT_OK"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": "VK_READBACK_COHERENT_OK\nDXVK_APP_EXIT=0\n",
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["vulkan-readback"]),
            require_gpu_presents=0,
            mode="accept",
            profile="vulkan-readback",
        )
        self.assertTrue(pass_ok, pass_fails)
        self.assertTrue(pass_sum["ok"])
        self.assertEqual(pass_sum.get("vk_readback"), "ok")
        self.assertIn("vk_readback=ok", MOD.format_acceptance_table(pass_sum))

        mismatch_ok, mismatch_fails, mismatch_sum = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["VK_READBACK_COHERENT_OK"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": "VK_READBACK_COHERENT_OK\nVK_READBACK_MISMATCH offset=0\n",
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["vulkan-readback"]),
            require_gpu_presents=0,
            mode="accept",
            profile="vulkan-readback",
        )
        self.assertFalse(mismatch_ok)
        self.assertTrue(any("VK_READBACK_MISMATCH" in f for f in mismatch_fails), mismatch_fails)
        self.assertEqual(mismatch_sum.get("vk_readback"), "mismatch")
        self.assertIn("vk_readback=mismatch", MOD.format_acceptance_table(mismatch_sum))

    def test_wineserver_mode_inferred_from_dxvk_wineserver_wasm64_and_table(self) -> None:
        for val, expected in (("1", "wasm64"), ("0", "x86_64")):
            ok, fails, summary = MOD.evaluate_acceptance(
                {
                    "result": "PASS",
                    "page_errors": [],
                    "rounds": [
                        {
                            "round": 1,
                            "result": "PASS",
                            "app_exit": 0,
                            "markers": list(MOD.PROFILE_REQUIRED_MARKERS["startup-split"]),
                            "gpu_presents_delta": 0,
                            "machine_closed": True,
                            "page_errors": [],
                            "console_text": f"DXVK_WINESERVER_WASM64={val}\nSTARTUP_SPLIT_OK noop_ms=100 win_ms=200\n",
                        }
                    ],
                },
                required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["startup-split"]),
                require_gpu_presents=0,
                mode="accept",
                profile="startup-split",
                wineserver_mode="auto",
            )
            self.assertTrue(ok, fails)
            self.assertEqual(summary.get("wineserver_mode"), expected)
            self.assertEqual(summary.get("wineserver"), {"mode": expected})
            table = MOD.format_acceptance_table(summary)
            self.assertIn(f"wineserver={expected}", table)
            self.assertIn(f"wineserver_mode={expected}", table)

    def test_gpu_backend_live_mirroring_to_log_path(self) -> None:
        self.assertEqual(
            MOD.extract_gpu_backend_from_status("gpu=webgpu:swiftshader+WebKit presents=4 (640x480)"),
            "webgpu:swiftshader+WebKit",
        )
        self.assertEqual(
            MOD.extract_gpu_backend_from_status("gpu_backend_info: backend=webgpu:swiftshader"),
            "webgpu:swiftshader",
        )
        with tempfile.TemporaryDirectory() as tmp:
            log_path = Path(tmp) / "run.log"
            seen: set[str] = set()
            with log_path.open("w", encoding="utf-8") as lf:
                first = MOD.emit_live_gpu_backend_to_log(
                    "gpu=webgpu:swiftshader+WebKit presents=4 (640x480)",
                    seen_backends=seen,
                    log_f=lf,
                )
                dup = MOD.emit_live_gpu_backend_to_log(
                    "gpu=webgpu:swiftshader+WebKit presents=5 (640x480)",
                    seen_backends=seen,
                    log_f=lf,
                )
            self.assertEqual(first, "GPU_BACKEND_LIVE: webgpu:swiftshader+WebKit")
            self.assertIsNone(dup)
            logged = log_path.read_text(encoding="utf-8")
            self.assertEqual(logged.count("GPU_BACKEND_LIVE: webgpu:swiftshader+WebKit"), 1)

    def test_vulkan_readback_accepts_vm_test_pass_and_coherent_ok(self) -> None:
        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["VK_READBACK_COHERENT_OK"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": "::vm-test::pass\nVK_READBACK_COHERENT_OK\nDXVK_APP_EXIT=0\n",
                    }
                ],
            },
            required_markers=list(MOD.PROFILE_REQUIRED_MARKERS["vulkan-readback"]),
            require_gpu_presents=0,
            mode="accept",
            profile="vulkan-readback",
        )
        self.assertTrue(ok, fails)
        self.assertTrue(summary["ok"])
        self.assertEqual(summary.get("vk_readback"), "ok")
        self.assertIn("vk_readback=ok", MOD.format_acceptance_table(summary))

    def test_extract_wow64_probe_summary_captures_structured_seh_failure(self) -> None:
        log = (
            "WOW64_PROBE_START mode=gui\n"
            "WOW64_D3D11_OK\n"
            "WOW64_D3D11_DRAW_FAIL=seh code=0xc0000005 addr=0x00123456\n"
        )
        res = MOD.extract_wow64_probe_summary(log, wow64_mode="d3d11-draw")
        self.assertTrue(res["d3d11_ok"])
        self.assertFalse(res["d3d11_draw_ok"])
        self.assertIn("WOW64_D3D11_DRAW_FAIL=seh code=0xc0000005 addr=0x00123456", res["fail_markers"])
        self.assertEqual(
            res["seh_failures"],
            [
                {
                    "marker": "WOW64_D3D11_DRAW_FAIL",
                    "reason": "seh",
                    "code": "0xc0000005",
                    "addr": "0x00123456",
                    "raw": "WOW64_D3D11_DRAW_FAIL=seh code=0xc0000005 addr=0x00123456",
                }
            ],
        )

    def test_code_cache_summary_and_table_include_hit_rate_and_skip_reason(self) -> None:
        cc_sum = MOD.summarize_code_cache_stats(
            {
                "hits": 2,
                "misses": 98,
                "stores": 10,
                "hitRate": 0.02,
                "hydrateDebug": {"skipReason": "all_early_keys", "rowCount": 128},
            }
        )
        self.assertIsNotNone(cc_sum)
        assert cc_sum is not None
        self.assertEqual(cc_sum.get("hitRate"), 0.02)
        self.assertEqual(cc_sum.get("skipReason"), "all_early_keys")
        table = MOD.format_acceptance_table(
            {
                "ok": True,
                "mode": "accept",
                "profile": "d3d11-minigame",
                "expect_negative": "none",
                "negative_matched": False,
                "rounds_count": 1,
                "gpu_presents": 5,
                "failures": [],
                "codeCacheSummary": cc_sum,
            }
        )
        self.assertIn("hit_rate=0.0200", table)
        self.assertIn("skip_reason=all_early_keys", table)

    def test_minigame_ready_waits_for_non_uniform_frame_before_capturing(self) -> None:
        class UniformThenRenderedPage:
            def __init__(self):
                self.canvas_evals = 0

            def evaluate(self, _js):
                self.canvas_evals += 1
                if self.canvas_evals <= 2:
                    return {"nonZero": 307200, "sum": 1200000, "uniq": 1, "hash": "clear", "presents": 2, "gs": "presents=2"}
                return {"nonZero": 307200, "sum": 2500000, "uniq": 5, "hash": "rendered", "presents": 3, "gs": "presents=3"}

        with tempfile.TemporaryDirectory() as td:
            cap_path = Path(td) / "cap.png"
            captured_phases: set[tuple[int, str]] = set()
            ready_presents_by_round: dict[int, int] = {}
            ready_hashes_by_round: dict[int, str] = {}
            clock = [0.0]
            sleeps: list[float] = []

            def fake_now() -> float:
                return clock[0]

            def fake_sleep(dt: float) -> None:
                sleeps.append(dt)
                clock[0] += dt

            def fake_cap(p: Path) -> bool:
                p.write_bytes(b"PNG")
                return True

            page = UniformThenRenderedPage()
            best = MOD.maybe_capture_live_minigame_snapshot(
                profile="d3d11-minigame",
                done_count=0,
                console_lines=["MINIGAME_READY_OK"],
                round_console_start=0,
                captured_phases=captured_phases,
                best_canvas_stats=None,
                page=page,
                capture_png=cap_path,
                captured_rounds={},
                capture_canvas_png_fn=fake_cap,
                ready_presents_by_round=ready_presents_by_round,
                ready_hashes_by_round=ready_hashes_by_round,
                now_fn=fake_now,
                sleep_fn=fake_sleep,
            )
            self.assertEqual(page.canvas_evals, 3)
            self.assertEqual(len(sleeps), 2)
            self.assertEqual(ready_presents_by_round[1], 3)
            self.assertEqual(ready_hashes_by_round[1], "rendered")
            self.assertEqual(best["uniq"], 5)
            self.assertTrue((Path(td) / "cap.round1.ready.png").is_file())

    def test_summarize_code_cache_stats_prefers_primary_worker_over_late_short_lived_worker(self) -> None:
        snapshots = [
            {
                "phase": "live",
                "hits": 12905,
                "misses": 1806,
                "stores": 1806,
                "entries": 22179,
                "hydratedEntries": 20373,
                "bytesSaved": 1000000,
                "hitRate": 0.8772347223166338,
                "hydrateDebug": {"rowCount": 128, "modCount": 20373, "skipReason": None},
            },
            {
                "phase": "live",
                "hits": 45,
                "misses": 6291,
                "stores": 6291,
                "entries": 6690,
                "hydratedEntries": 399,
                "bytesSaved": 351220,
                "hitRate": 0.007102272727272727,
                "hydrateDebug": {"rowCount": 128, "modCount": 399, "skipReason": "all_early_keys"},
            },
        ]
        cc_sum = MOD.summarize_code_cache_stats(snapshots)
        self.assertIsNotNone(cc_sum)
        assert cc_sum is not None
        self.assertEqual(cc_sum["hits"], 12905)
        self.assertEqual(cc_sum["hydratedEntries"], 20373)
        self.assertAlmostEqual(float(cc_sum["hitRate"]), 0.8772347223166338)
        self.assertNotIn("skipReason", cc_sum)
        self.assertEqual(cc_sum.get("anySkipReason"), "all_early_keys")

    def test_handle_syscall_fault_lines_surfaced_in_summary_table_and_wow64_probe(self) -> None:
        fault_ln = "005c:trace:seh:handle_syscall_fault code=c0000005 addr=0xffffffe8b68c ip=ffffffe8b68c info[1]=0x318"
        raw_log = (
            f"Round 1: [APP] {fault_ln}\n"
            f"[APP] {fault_ln}\n"
            "WOW64_D3D11_OK\n"
        )
        extracted = MOD.extract_handle_syscall_fault_lines(raw_log)
        self.assertEqual(extracted, [fault_ln])
        wow_sum = MOD.extract_wow64_probe_summary(raw_log, wow64_mode="d3d11-draw")
        self.assertEqual(wow_sum["syscall_faults"], [fault_ln])

        _ok, _fails, summary = MOD.evaluate_acceptance(
            {
                "result": "FAIL",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "FAIL",
                        "app_exit": -9,
                        "markers": ["WOW64_D3D11_OK"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": raw_log,
                    }
                ],
            },
            required_markers=["WOW64_D3D11_DRAW_OK"],
            require_gpu_presents=0,
            mode="accept",
            profile="wow64-probe",
            wow64_mode="d3d11-draw",
        )
        self.assertEqual(summary.get("handle_syscall_faults"), [fault_ln])
        self.assertIn("syscall_faults=1", MOD.format_acceptance_table(summary))

    def test_dxvk_memory_errors_surfaced_in_summary_table_and_wow64_probe(self) -> None:
        err1 = "err:   DxvkMemoryAllocator: Mapping memory failed with VK_ERROR_OUT_OF_HOST_MEMORY"
        err2 = "winevulkan: pointer 0x100001000 does not fit 32-bit pointer"
        raw_log = (
            f"Round 1: [APP] {err1}\n"
            f"[APP] {err1}\n"
            f"Round 1: [APP] {err2}\n"
            "WOW64_D3D11_OK\n"
        )
        extracted = MOD.extract_dxvk_memory_errors(raw_log)
        self.assertEqual(extracted, [err1, err2])
        wow_sum = MOD.extract_wow64_probe_summary(raw_log, wow64_mode="d3d11-draw")
        self.assertEqual(wow_sum["dxvk_memory_errors"], [err1, err2])

        _ok, _fails, summary = MOD.evaluate_acceptance(
            {
                "result": "FAIL",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "FAIL",
                        "app_exit": 5,
                        "markers": ["WOW64_D3D11_OK"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": raw_log,
                    }
                ],
            },
            required_markers=["WOW64_D3D11_DRAW_OK"],
            require_gpu_presents=0,
            mode="accept",
            profile="wow64-probe",
            wow64_mode="d3d11-draw",
        )
        self.assertEqual(summary.get("dxvk_memory_errors"), [err1, err2])
        self.assertIn("dxvk_mem_errs=2", MOD.format_acceptance_table(summary))

    def test_r1_to_r2_warm_cache_speedup_in_summary_and_table(self) -> None:
        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "timing": {"xwayland_s": 8.0, "explorer_s": 200.0, "app_s": 300.0},
                        "console_text": (
                            "DXVK_TIMING xwayland_s=8.0 explorer_s=200.0 app_s=300.0\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=60000\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=240000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "timing": {"xwayland_s": 4.0, "explorer_s": 50.0, "app_s": 100.0},
                        "console_text": (
                            "DXVK_TIMING xwayland_s=4.0 explorer_s=50.0 app_s=100.0\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=15000\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=80000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        self.assertEqual(
            summary.get("r1_to_r2"),
            {
                "explorer_speedup": 4.0,
                "app_speedup": 3.0,
                "noop_speedup": 4.0,
                "win_speedup": 3.0,
            },
        )
        table = MOD.format_acceptance_table(summary)
        self.assertIn("explorer_speedup=4.0x", table)
        self.assertIn("app_speedup=3.0x", table)
        self.assertIn("noop_speedup=4.0x", table)
        self.assertIn("win_speedup=3.0x", table)

    def test_extract_wow64_probe_summary_surfaces_wow64_d3d_stage_timings(self) -> None:
        log_d3d11 = (
            "Round 1: [APP] WOW64_D3D11_STAGE=create_device dt_ms=1200 warp=0 fl=0xb000\n"
            "Round 1: [APP] WOW64_D3D11_STAGE=create_swapchain dt_ms=1450\n"
            "Round 1: [APP] WOW64_D3D11_STAGE=draw dt_ms=1600\n"
            "Round 1: [APP] WOW64_D3D11_STAGE=present dt_ms=1750\n"
            "Round 1: [APP] WOW64_D3D11_DRAW_OK\n"
        )
        res11 = MOD.extract_wow64_probe_summary(log_d3d11, wow64_mode="d3d11-draw")
        self.assertTrue(res11["d3d11_draw_ok"])
        self.assertEqual(
            res11["wow64_d3d_stage"],
            {
                "create_device_ms": 1200,
                "create_swapchain_ms": 1450,
                "draw_ms": 1600,
                "present_ms": 1750,
            },
        )

        log_d3d9 = (
            "WOW64_D3D9_STAGE=create_device dt_ms=800\n"
            "WOW64_D3D9_STAGE=draw dt_ms=950\n"
            "WOW64_D3D9_STAGE=present dt_ms=1100\n"
            "WOW64_D3D9_DRAW_OK\n"
        )
        res9 = MOD.extract_wow64_probe_summary(log_d3d9, wow64_mode="d3d9-draw")
        self.assertTrue(res9["d3d9_draw_ok"])
        self.assertEqual(
            res9["wow64_d3d_stage"],
            {
                "create_device_ms": 800,
                "draw_ms": 950,
                "present_ms": 1100,
            },
        )
        table = MOD.format_acceptance_table(
            {
                "ok": True,
                "mode": "accept",
                "profile": "wow64-probe",
                "expect_negative": "none",
                "negative_matched": False,
                "rounds_count": 1,
                "gpu_presents": 3,
                "failures": [],
                "wow64_probe": res11,
            }
        )
        self.assertIn("wow64_create_device_ms=1200", table)
        self.assertIn("wow64_create_swapchain_ms=1450", table)
        self.assertIn("wow64_draw_ms=1600", table)
        self.assertIn("wow64_present_ms=1750", table)

    def test_format_acceptance_table_surfaces_minigame_frame_states_and_input_delta(self) -> None:
        pass_table = MOD.format_acceptance_table(
            {
                "ok": True,
                "mode": "accept",
                "profile": "d3d11-minigame",
                "expect_negative": "none",
                "negative_matched": False,
                "rounds_count": 1,
                "gpu_presents": 6,
                "failures": [],
                "minigame_frame_states": ["ready", "input_changed"],
                "minigame_input_deltas": ["+120px", "+240px"],
                "minigame_pixel_change": True,
            }
        )
        self.assertIn("minigame_states=2", pass_table)
        self.assertIn("minigame_frame_states=ready,input_changed", pass_table)
        self.assertIn("minigame_input_delta=+120px,+240px", pass_table)
        self.assertIn("minigame_pixel_change=true", pass_table)

        fail_table = MOD.format_acceptance_table(
            {
                "ok": False,
                "mode": "accept",
                "profile": "d3d11-minigame",
                "expect_negative": "none",
                "negative_matched": False,
                "rounds_count": 1,
                "gpu_presents": 2,
                "failures": ["minigame pixel change missing"],
                "minigame_frame_states": ["ready"],
                "minigame_input_delta": "0px",
                "minigame_pixel_change": False,
            }
        )
        self.assertIn("minigame_states=1", fail_table)
        self.assertIn("minigame_frame_states=ready", fail_table)
        self.assertIn("minigame_input_delta=0px", fail_table)
        self.assertIn("minigame_pixel_change=false", fail_table)

    def test_format_acceptance_table_surfaces_startup_split_metrics_and_r1_to_r2_cache_speedup(self) -> None:
        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "timing": {"xwayland_s": 8.0, "explorer_s": 200.0, "app_s": 300.0},
                        "codeCacheStats": {"hits": 200, "misses": 800, "hitRate": 0.2},
                        "console_text": (
                            "DXVK_TIMING xwayland_s=8.0 explorer_s=200.0 app_s=300.0\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=60000\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=240000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "timing": {"xwayland_s": 4.0, "explorer_s": 50.0, "app_s": 100.0},
                        "codeCacheStats": {"hits": 800, "misses": 200, "hitRate": 0.8},
                        "console_text": (
                            "DXVK_TIMING xwayland_s=4.0 explorer_s=50.0 app_s=100.0\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=15000\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=80000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        r12 = summary.get("r1_to_r2")
        self.assertIsInstance(r12, dict)
        self.assertEqual(r12.get("misses_speedup"), 4.0)
        self.assertEqual(r12.get("r1_hit_rate"), 0.2)
        self.assertEqual(r12.get("r2_hit_rate"), 0.8)
        self.assertEqual(r12.get("hit_rate_speedup"), 4.0)

        table = MOD.format_acceptance_table(summary)
        self.assertIn("explorer_s=250.0", table)
        self.assertIn("noop_ms=60000", table)
        self.assertIn("win_ms=240000", table)
        self.assertIn("pe_win_ms=180000", table)
        self.assertIn("misses_speedup=4.0x", table)
        self.assertIn("hit_rate_speedup=4.0x", table)
        self.assertIn("r1_to_r2_hit_rate=0.2000->0.8000", table)
        self.assertIn("misses=200", table)

    def test_extract_startup_split_summary_parses_split_win_stage_per_round(self) -> None:
        single = MOD.extract_startup_split_summary(
            "SPLIT_WIN_STAGE=create_window dt_ms=1200 total_ms=1500\n"
            "SPLIT_WIN_STAGE=first_msg dt_ms=50 total_ms=1550\n"
            "SPLIT_WIN_STAGE=before_exit dt_ms=10 total_ms=1560\n"
            "STARTUP_SPLIT_OK noop_ms=400 win_ms=1560\n"
        )
        self.assertIsInstance(single, dict)
        self.assertEqual(
            single.get("win_stages"),
            {
                "create_window": {"dt_ms": 1200, "total_ms": 1500},
                "first_msg": {"dt_ms": 50, "total_ms": 1550},
                "before_exit": {"dt_ms": 10, "total_ms": 1560},
            },
        )

        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "SPLIT_NOOP_EXIT status=0 dt_ms=500\n"
                            "SPLIT_WIN_STAGE=create_window dt_ms=1800 total_ms=2100\n"
                            "SPLIT_WIN_STAGE=first_msg dt_ms=60 total_ms=2160\n"
                            "SPLIT_WIN_STAGE=before_exit dt_ms=15 total_ms=2175\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=2175\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "SPLIT_NOOP_EXIT status=0 dt_ms=200\n"
                            "SPLIT_WIN_STAGE=create_window dt_ms=600 total_ms=700\n"
                            "SPLIT_WIN_STAGE=first_msg dt_ms=20 total_ms=720\n"
                            "SPLIT_WIN_STAGE=before_exit dt_ms=5 total_ms=725\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=725\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        ss = summary.get("startup_split") or {}
        self.assertEqual(
            ss.get("win_stages"),
            {
                "round1": {
                    "create_window": {"dt_ms": 1800, "total_ms": 2100},
                    "first_msg": {"dt_ms": 60, "total_ms": 2160},
                    "before_exit": {"dt_ms": 15, "total_ms": 2175},
                },
                "round2": {
                    "create_window": {"dt_ms": 600, "total_ms": 700},
                    "first_msg": {"dt_ms": 20, "total_ms": 720},
                    "before_exit": {"dt_ms": 5, "total_ms": 725},
                },
            },
        )

    def test_extract_milestone_lines_preserves_explorer_stage_lines(self) -> None:
        raw = (
            "unrelated noise\n"
            "EXPLORER_STAGE=work_area dt_s=1.23 total_s=4.56\n"
            "EXPLORER_STAGE=ready reason=sleep2 dt_s=2.01 total_s=6.57\n"
            "DXVK_EXPLORER_READY=1 reason=sleep2\n"
        )
        milestones = MOD.extract_milestone_lines(raw, elapsed_s=12.5)
        self.assertEqual(
            milestones,
            [
                "[+  12.50s] EXPLORER_STAGE=work_area dt_s=1.23 total_s=4.56",
                "[+  12.50s] EXPLORER_STAGE=ready reason=sleep2 dt_s=2.01 total_s=6.57",
                "[+  12.50s] DXVK_EXPLORER_READY=1 reason=sleep2",
            ],
        )

    def test_format_acceptance_table_surfaces_evictions_for_startup_split_and_wow64_probe(self) -> None:
        ok_ss, fails_ss, sum_ss = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "timing": {"xwayland_s": 5.0, "explorer_s": 100.0, "app_s": 150.0},
                        "codeCacheStats": {"hits": 100, "misses": 900, "evictions": 0},
                        "console_text": (
                            "DXVK_TIMING xwayland_s=5.0 explorer_s=100.0 app_s=150.0\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=1000\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=3000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "timing": {"xwayland_s": 3.0, "explorer_s": 40.0, "app_s": 60.0},
                        "codeCacheStats": {"hits": 900, "misses": 100, "evictions": 339},
                        "console_text": (
                            "DXVK_TIMING xwayland_s=3.0 explorer_s=40.0 app_s=60.0\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=500\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=1500\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok_ss, fails_ss)
        self.assertEqual((sum_ss.get("codeCacheSummary") or {}).get("evictions"), 339)
        table_ss = MOD.format_acceptance_table(sum_ss)
        self.assertIn("evictions=339", table_ss)
        self.assertIn("explorer_s=140.0", table_ss)
        self.assertIn("noop_ms=1000", table_ss)
        self.assertIn("win_ms=3000", table_ss)
        self.assertIn("pe_win_ms=2000", table_ss)

        table_wow = MOD.format_acceptance_table(
            {
                "ok": True,
                "mode": "accept",
                "profile": "wow64-probe",
                "expect_negative": "none",
                "negative_matched": False,
                "rounds_count": 1,
                "gpu_presents": 1,
                "failures": [],
                "wow64_probe": {
                    "wow64_d3d_stage": {
                        "create_device_ms": 1200,
                        "create_swapchain_ms": 400,
                        "draw_ms": 300,
                        "present_ms": 100,
                    }
                },
                "codeCacheSummary": {"hitRate": 0.95, "evictions": 0},
            }
        )
        self.assertIn("wow64_create_device_ms=1200", table_wow)
        self.assertIn("wow64_present_ms=100", table_wow)
        self.assertIn("hit_rate=0.9500", table_wow)
        self.assertIn("evictions=0", table_wow)

    def test_evaluate_acceptance_extracts_explorer_stages_and_formats_table(self) -> None:
        flat = MOD.extract_explorer_stages(
            "EXPLORER_STAGE=rpcss dt_ms=120\n"
            "EXPLORER_STAGE=display_settings dt_ms=450\n"
            "EXPLORER_STAGE=work_area dt_ms=800\n"
            "EXPLORER_STAGE=desktop_loop dt_ms=1100\n"
            "EXPLORER_STAGE=ready dt_ms=1120\n"
        )
        self.assertEqual(
            flat,
            {
                "rpcss": 120,
                "display_settings": 450,
                "work_area": 800,
                "desktop_loop": 1100,
                "ready": 1120,
            },
        )

        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "EXPLORER_STAGE=rpcss dt_ms=200\n"
                            "EXPLORER_STAGE=display_settings dt_ms=700\n"
                            "EXPLORER_STAGE=work_area dt_ms=1500\n"
                            "EXPLORER_STAGE=desktop_loop dt_ms=3400\n"
                            "EXPLORER_STAGE=ready dt_ms=3420\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=500\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=1500\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "EXPLORER_STAGE=rpcss dt_ms=80\n"
                            "EXPLORER_STAGE=display_settings dt_ms=250\n"
                            "EXPLORER_STAGE=work_area dt_ms=550\n"
                            "EXPLORER_STAGE=desktop_loop dt_ms=1200\n"
                            "EXPLORER_STAGE=ready dt_ms=1220\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=200\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=600\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        self.assertEqual(
            summary.get("explorer_stages"),
            {
                "round1": {
                    "rpcss": 200,
                    "display_settings": 700,
                    "work_area": 1500,
                    "desktop_loop": 3400,
                    "ready": 3420,
                },
                "round2": {
                    "rpcss": 80,
                    "display_settings": 250,
                    "work_area": 550,
                    "desktop_loop": 1200,
                    "ready": 1220,
                },
            },
        )
        table = MOD.format_acceptance_table(summary)
        self.assertIn("explorer_ready_ms=3420->1220", table)

    def test_extract_diag_lines_and_merge_round_streamed_preserve_explorer_stage(self) -> None:
        all_text = (
            "noise line\n"
            "Round 1: EXPLORER_STAGE=work_area dt_ms=1450\n"
            "Round 1: EXPLORER_STAGE=ready dt_ms=3420\n"
            "Round 1: DXVK_EXPLORER_READY=1 reason=sleep2\n"
            "Round 1: EXPLORER_STAGE=ready dt_ms=3420\n"
        )
        diag = MOD.extract_diag_lines(all_text)
        self.assertEqual(
            diag,
            [
                "Round 1: EXPLORER_STAGE=work_area dt_ms=1450",
                "Round 1: EXPLORER_STAGE=ready dt_ms=3420",
                "Round 1: DXVK_EXPLORER_READY=1 reason=sleep2",
            ],
        )

        rounds_data = [{"round": 1, "console_text": "Round 1: DXVK_EXPLORER_READY=1\n"}]
        console_lines = [
            "Round 1: EXPLORER_STAGE=rpcss dt_ms=100",
            "Round 1: EXPLORER_STAGE=work_area dt_ms=1450",
            "Round 1: EXPLORER_STAGE=ready dt_ms=3420",
        ]
        MOD.merge_round_streamed_console_text(rounds_data, console_lines, {1: (0, len(console_lines))})
        self.assertIn("EXPLORER_STAGE=rpcss dt_ms=100", rounds_data[0]["console_text"])
        self.assertIn("EXPLORER_STAGE=work_area dt_ms=1450", rounds_data[0]["console_text"])
        self.assertIn("EXPLORER_STAGE=ready dt_ms=3420", rounds_data[0]["console_text"])

    def test_evaluate_acceptance_and_table_combined_startup_split_explorer_stages_and_evictions(self) -> None:
        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "codeCacheStats": {
                            "hits": 2500,
                            "misses": 22500,
                            "evictions": 0,
                            "idbCommittedTransactions": 12,
                        },
                        "console_text": (
                            "DXVK_TIMING xwayland_s=6.0 explorer_s=120.0 app_s=180.0\n"
                            "EXPLORER_STAGE=rpcss dt_ms=200\n"
                            "EXPLORER_STAGE=display_settings dt_ms=800\n"
                            "EXPLORER_STAGE=work_area dt_ms=1800\n"
                            "EXPLORER_STAGE=desktop_loop dt_ms=3600\n"
                            "EXPLORER_STAGE=ready dt_ms=3620\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=4000\n"
                            "SPLIT_WIN_STAGE=create_window dt_ms=8000 total_ms=9000\n"
                            "SPLIT_WIN_STAGE=first_msg dt_ms=200 total_ms=9200\n"
                            "SPLIT_WIN_STAGE=before_exit dt_ms=50 total_ms=9250\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=10000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "codeCacheStats": {
                            "hits": 24000,
                            "misses": 1000,
                            "evictions": 42,
                            "hydratedEntries": 25000,
                        },
                        "console_text": (
                            "DXVK_TIMING xwayland_s=3.0 explorer_s=60.0 app_s=60.0\n"
                            "EXPLORER_STAGE=rpcss dt_ms=100\n"
                            "EXPLORER_STAGE=display_settings dt_ms=400\n"
                            "EXPLORER_STAGE=work_area dt_ms=900\n"
                            "EXPLORER_STAGE=desktop_loop dt_ms=1800\n"
                            "EXPLORER_STAGE=ready dt_ms=1810\n"
                            "SPLIT_NOOP_EXIT status=0 dt_ms=1000\n"
                            "SPLIT_WIN_STAGE=create_window dt_ms=2000 total_ms=2500\n"
                            "SPLIT_WIN_STAGE=first_msg dt_ms=50 total_ms=2550\n"
                            "SPLIT_WIN_STAGE=before_exit dt_ms=10 total_ms=2560\n"
                            "SPLIT_WIN_EXIT status=0 dt_ms=2500\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        self.assertIn("win_stages", summary.get("startup_split") or {})
        self.assertIn("round1", summary.get("explorer_stages") or {})
        self.assertIn("round2", summary.get("explorer_stages") or {})
        self.assertEqual((summary.get("codeCacheSummary") or {}).get("evictions"), 42)

        table = MOD.format_acceptance_table(summary)
        header = table.splitlines()[0]
        for token in (
            "app_delta=-120.0s",
            "app_speedup=3.0x",
            "explorer_s=180.0",
            "noop_ms=4000",
            "win_ms=10000",
            "pe_win_ms=6000",
            "explorer_ready_ms=3620->1810",
            "explorer_speedup=2.0x",
            "noop_speedup=4.0x",
            "win_speedup=4.0x",
            "misses_speedup=22.5x",
            "hit_rate_speedup=9.6x",
            "r1_to_r2_hit_rate=0.1000->0.9600",
            "round1_idb_committed=12",
            "round2_hydrated=25000",
            "hit_rate=0.9600",
            "misses=1000",
            "evictions=42",
        ):
            self.assertIn(token, header)
        # Verify no duplicate key= tokens in header
        keys = [part.split("=", 1)[0] for part in header.split() if "=" in part]
        self.assertEqual(len(keys), len(set(keys)), f"duplicate header keys: {keys}")

    def test_extract_explorer_stages_orders_launch_first_trace_desktop_create_and_formats_table(self) -> None:
        # Out-of-order input should be normalized into canonical EXPLORER_STAGE_ORDER
        flat = MOD.extract_explorer_stages(
            "EXPLORER_STAGE=ready dt_ms=119000\n"
            "EXPLORER_STAGE=desktop_create dt_ms=115000\n"
            "EXPLORER_STAGE=first_trace dt_ms=110000\n"
            "EXPLORER_STAGE=launch dt_ms=0\n"
        )
        self.assertEqual(list((flat or {}).keys()), ["launch", "first_trace", "desktop_create", "ready"])
        self.assertEqual(
            flat,
            {"launch": 0, "first_trace": 110000, "desktop_create": 115000, "ready": 119000},
        )

        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "EXPLORER_STAGE=launch dt_ms=0\n"
                            "EXPLORER_STAGE=first_trace dt_ms=110000\n"
                            "EXPLORER_STAGE=desktop_create dt_ms=115000\n"
                            "EXPLORER_STAGE=ready dt_ms=119000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "EXPLORER_STAGE=launch dt_ms=0\n"
                            "EXPLORER_STAGE=first_trace dt_ms=42000\n"
                            "EXPLORER_STAGE=desktop_create dt_ms=45000\n"
                            "EXPLORER_STAGE=ready dt_ms=47000\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        table = MOD.format_acceptance_table(summary)
        self.assertIn("explorer_first_trace_ms=110000->42000", table)
        self.assertIn("explorer_desktop_create_ms=115000->45000", table)
        self.assertIn("explorer_ready_ms=119000->47000", table)

    def test_wineserver_stage_ready_dt_ms_capture_summary_and_table(self) -> None:
        raw = "DXVK_WINESERVER_STAGE=ready dt_ms=1234\n"
        self.assertIn("DXVK_WINESERVER_STAGE=ready dt_ms=1234", MOD.extract_diag_lines(raw))
        self.assertEqual(MOD.extract_milestone_lines(raw, elapsed_s=2.0), ["[+   2.00s] DXVK_WINESERVER_STAGE=ready dt_ms=1234"])
        self.assertEqual(MOD.extract_wineserver_ready_ms(raw), 1234)

        ok, fails, summary = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "DXVK_WINESERVER_WASM64=1\n"
                            "DXVK_WINESERVER_STAGE=ready dt_ms=420\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": (
                            "DXVK_WINESERVER_WASM64=1\n"
                            "DXVK_WINESERVER_STAGE=ready dt_ms=180\n"
                            "STARTUP_SPLIT_OK=1\n"
                        ),
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok, fails)
        self.assertEqual(summary["rounds"][0].get("wineserver_ready_ms"), 420)
        self.assertEqual(summary["rounds"][1].get("wineserver_ready_ms"), 180)
        self.assertEqual(summary.get("wineserver_ready_ms"), 420)
        self.assertEqual(summary.get("wineserver_ready_ms_by_round"), {"round1": 420, "round2": 180})
        table = MOD.format_acceptance_table(summary)
        self.assertIn("wineserver_ready_ms=420->180", table)

    def test_flush_stage_lines_to_log_persists_explorer_and_wineserver_stages(self) -> None:
        import io

        buf = io.StringIO()
        console_lines = ["Round 1: EXPLORER_STAGE=launch dt_ms=3"]
        tail_text = (
            "Round 1: EXPLORER_STAGE=launch dt_ms=3\n"
            "Round 1: DXVK_WINESERVER_STAGE=ready dt_ms=420\n"
            "Round 1: EXPLORER_STAGE=ready dt_ms=154646\n"
            "unrelated noise\n"
        )
        rounds_data = [
            {
                "round": 2,
                "console_text": (
                    "Round 2: DXVK_WINESERVER_STAGE=ready dt_ms=180\n"
                    "Round 2: EXPLORER_STAGE=ready dt_ms=173541\n"
                ),
            }
        ]
        written = MOD.flush_stage_lines_to_log(buf, console_lines, tail_text, rounds_data)
        self.assertEqual(written, 4)
        out = buf.getvalue().splitlines()
        self.assertCountEqual(
            out,
            [
                "Round 1: DXVK_WINESERVER_STAGE=ready dt_ms=420",
                "Round 1: EXPLORER_STAGE=ready dt_ms=154646",
                "Round 2: DXVK_WINESERVER_STAGE=ready dt_ms=180",
                "Round 2: EXPLORER_STAGE=ready dt_ms=173541",
            ],
        )

    def test_x11drv_init_explorer_stage_order_and_table_formatting(self) -> None:
        stages = MOD.extract_explorer_stages(
            "EXPLORER_STAGE=display_settings dt_ms=118000\n"
            "EXPLORER_STAGE=x11drv_init dt_ms=116000\n"
            "EXPLORER_STAGE=desktop_create dt_ms=115000\n"
            "EXPLORER_STAGE=first_trace dt_ms=110000\n"
            "EXPLORER_STAGE=launch dt_ms=0\n"
        )
        self.assertEqual(
            list((stages or {}).keys()),
            ["launch", "first_trace", "desktop_create", "x11drv_init", "display_settings"],
        )
        summary_with = {
            "profile": "startup-split",
            "explorer_stages": {
                "round1": {"first_trace": 110000, "desktop_create": 115000, "x11drv_init": 116000, "ready": 119000},
                "round2": {"first_trace": 42000, "desktop_create": 45000, "x11drv_init": 46000, "ready": 47000},
            },
        }
        table_with = MOD.format_acceptance_table(summary_with)
        self.assertIn("explorer_x11drv_init_ms=116000->46000", table_with)

        summary_without = {
            "profile": "startup-split",
            "explorer_stages": {
                "round1": {"first_trace": 110000, "desktop_create": 115000, "ready": 119000},
                "round2": {"first_trace": 42000, "desktop_create": 45000, "ready": 47000},
            },
        }
        table_without = MOD.format_acceptance_table(summary_without)
        self.assertNotIn("explorer_x11drv_init_ms=", table_without)
        self.assertIn("explorer_desktop_create_ms=115000->45000", table_without)
        self.assertIn("explorer_ready_ms=119000->47000", table_without)

    def test_flush_stage_lines_to_log_dedups_unprefixed_tail_against_round_prefixed_entries(self) -> None:
        import io

        buf = io.StringIO()
        console_lines = ["Round 1: EXPLORER_STAGE=launch dt_ms=3"]
        # tail_text has unprefixed duplicates of Round 1 and Round 2 lines (matching w301a)
        tail_text = (
            "EXPLORER_STAGE=launch dt_ms=3\n"
            "DXVK_WINESERVER_STAGE=ready dt_ms=420\n"
            "EXPLORER_STAGE=ready dt_ms=154646\n"
            "EXPLORER_STAGE=launch dt_ms=3\n"
            "DXVK_WINESERVER_STAGE=ready dt_ms=180\n"
            "EXPLORER_STAGE=ready dt_ms=173541\n"
        )
        rounds_data = [
            {
                "round": 1,
                "console_text": (
                    "Round 1: EXPLORER_STAGE=launch dt_ms=3\n"
                    "Round 1: DXVK_WINESERVER_STAGE=ready dt_ms=420\n"
                    "Round 1: EXPLORER_STAGE=ready dt_ms=154646\n"
                ),
            },
            {
                "round": 2,
                "console_text": (
                    "Round 2: EXPLORER_STAGE=launch dt_ms=3\n"
                    "Round 2: DXVK_WINESERVER_STAGE=ready dt_ms=180\n"
                    "Round 2: EXPLORER_STAGE=ready dt_ms=173541\n"
                ),
            },
        ]
        written = MOD.flush_stage_lines_to_log(buf, console_lines, tail_text, rounds_data)
        self.assertEqual(written, 5)
        self.assertEqual(
            buf.getvalue().splitlines(),
            [
                "Round 1: DXVK_WINESERVER_STAGE=ready dt_ms=420",
                "Round 1: EXPLORER_STAGE=ready dt_ms=154646",
                "Round 2: EXPLORER_STAGE=launch dt_ms=3",
                "Round 2: DXVK_WINESERVER_STAGE=ready dt_ms=180",
                "Round 2: EXPLORER_STAGE=ready dt_ms=173541",
            ],
        )

    def test_wayland_compositor_warning_and_input_summary_detection(self) -> None:
        import contextlib
        import io
        from unittest import mock

        class FakePage:
            def __init__(self, has_wayland: bool):
                self.has_wayland = has_wayland

            def evaluate(self, _js):
                return {"pushCount": 3, "ringCount": 1, "hasWaylandCompositor": self.has_wayland}

        wayland_state: dict[str, object] = {"detected": None, "warned": False}
        injected_attempts: dict[int, int] = {}
        last_push: dict[int, int] = {}
        last_ts: dict[int, float] = {}
        err_buf = io.StringIO()
        out_buf = io.StringIO()
        with (
            mock.patch.object(MOD, "dispatch_input_probe_cdp", return_value=True),
            contextlib.redirect_stderr(err_buf),
            contextlib.redirect_stdout(out_buf),
        ):
            ok1 = MOD.maybe_dispatch_input_probe(
                profile="d3d11-minigame",
                interactive=False,
                done_count=0,
                console_lines=["MINIGAME_READY_OK"],
                round_console_start=0,
                injected_attempts=injected_attempts,
                last_push_count_by_round=last_push,
                not_ready_logged_rounds=set(),
                cdp_session=object(),
                page=FakePage(False),
                last_dispatch_ts_by_round=last_ts,
                now_fn=lambda: 10.0,
                wayland_state=wayland_state,
            )
            ok2 = MOD.maybe_dispatch_input_probe(
                profile="d3d11-minigame",
                interactive=False,
                done_count=0,
                console_lines=["MINIGAME_READY_OK"],
                round_console_start=0,
                injected_attempts=injected_attempts,
                last_push_count_by_round=last_push,
                not_ready_logged_rounds=set(),
                cdp_session=object(),
                page=FakePage(False),
                last_dispatch_ts_by_round=last_ts,
                now_fn=lambda: 13.0,
                wayland_state=wayland_state,
            )
        self.assertTrue(ok1)
        self.assertTrue(ok2)
        self.assertIs(wayland_state["detected"], False)
        self.assertTrue(wayland_state["warned"])
        self.assertEqual(
            err_buf.getvalue().count(
                "WARNING: hasWayland=False on interactive profile (missing --wayland-guest-thunk in ext4 image?)"
            ),
            1,
        )
        self.assertIn("hasWayland=False", out_buf.getvalue())

        # evaluate_acceptance records wayland_compositor_detected in summary["input_summary"]
        # 1) from explicit payload field (with input_status absent)
        _, _, sum_false = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "app_exit": 0,
                "console_text": "INPUT_PROBE_READY\nINPUT_PROBE_OK\n",
                "wayland_compositor_detected": False,
            },
            required_markers=["INPUT_PROBE_OK"],
            require_gpu_presents=0,
            mode="smoke",
            profile="input-probe",
        )
        self.assertIs(sum_false["input_summary"]["wayland_compositor_detected"], False)

        # 2) from INPUT_PROBE_CDP_DISPATCHED console line + input_status present
        _, _, sum_true = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "app_exit": 0,
                "console_text": "INPUT_PROBE_CDP_DISPATCHED round=1 attempt=1 pushCount=4 pushDelta=4 ringCount=0 hasWayland=True\nDX11_SCENE_INTERACTIVE_INPUT_OK\n",
                "input_status": "state=active events=4 keys=2 mouse=2",
            },
            required_markers=["DX11_SCENE_INTERACTIVE_INPUT_OK"],
            require_gpu_presents=0,
            mode="smoke",
            profile="d3d11-scene",
            interactive=True,
        )
        self.assertIs(sum_true["input_summary"]["wayland_compositor_detected"], True)
        self.assertEqual(sum_true["input_summary"]["events"], 4)

        # 3) None when interactive profile has not observed hasWayland
        _, _, sum_none = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "app_exit": 0,
                "console_text": "MINIGAME_READY_OK\n",
            },
            required_markers=["MINIGAME_READY_OK"],
            require_gpu_presents=0,
            mode="smoke",
            profile="d3d11-minigame",
        )
        self.assertIn("wayland_compositor_detected", sum_none["input_summary"])
        self.assertIsNone(sum_none["input_summary"]["wayland_compositor_detected"])

    def test_startup_split_multi_round_r1_to_r2_table_and_single_round_flat_format(self) -> None:
        ok_2r, fails_2r, sum_2r = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "page_errors": [],
                "rounds": [
                    {
                        "round": 1,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": "SPLIT_NOOP_EXIT status=0 dt_ms=4000\nSPLIT_WIN_EXIT status=0 dt_ms=10000\nSTARTUP_SPLIT_OK=1\n",
                    },
                    {
                        "round": 2,
                        "result": "PASS",
                        "app_exit": 0,
                        "markers": ["STARTUP_SPLIT_OK=1"],
                        "gpu_presents_delta": 0,
                        "machine_closed": True,
                        "page_errors": [],
                        "console_text": "SPLIT_NOOP_EXIT status=0 dt_ms=1000\nSPLIT_WIN_EXIT status=0 dt_ms=2500\nSTARTUP_SPLIT_OK=1\n",
                    },
                ],
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok_2r, fails_2r)
        ss_2r = sum_2r.get("startup_split") or {}
        self.assertEqual(
            ss_2r.get("by_round"),
            {
                "round1": {"noop_ms": 4000, "win_ms": 10000, "pe_win_ms": 6000},
                "round2": {"noop_ms": 1000, "win_ms": 2500, "pe_win_ms": 1500},
            },
        )
        table_2r = MOD.format_acceptance_table(sum_2r)
        self.assertIn("noop_ms=4000->1000", table_2r)
        self.assertIn("win_ms=10000->2500", table_2r)
        self.assertIn("pe_win_ms=6000->1500", table_2r)

        ok_1r, fails_1r, sum_1r = MOD.evaluate_acceptance(
            {
                "result": "PASS",
                "app_exit": 0,
                "markers": ["STARTUP_SPLIT_OK=1"],
                "gpu_presents_delta": 0,
                "machine_closed": True,
                "page_errors": [],
                "console_text": "SPLIT_NOOP_EXIT status=0 dt_ms=4000\nSPLIT_WIN_EXIT status=0 dt_ms=10000\nSTARTUP_SPLIT_OK=1\n",
            },
            required_markers=["STARTUP_SPLIT_OK=1"],
            require_gpu_presents=0,
            mode="accept",
            profile="startup-split",
        )
        self.assertTrue(ok_1r, fails_1r)
        table_1r = MOD.format_acceptance_table(sum_1r)
        self.assertIn("noop_ms=4000 ", table_1r)
        self.assertIn("win_ms=10000 ", table_1r)
        self.assertIn("pe_win_ms=6000", table_1r)
        self.assertNotIn("noop_ms=4000->", table_1r)

    def test_explorer_stage_order_places_systray_init_between_work_area_and_desktop_loop(self) -> None:
        self.assertIn("systray_init", MOD.EXPLORER_STAGE_ORDER)
        idx_work = MOD.EXPLORER_STAGE_ORDER.index("work_area")
        idx_systray = MOD.EXPLORER_STAGE_ORDER.index("systray_init")
        idx_loop = MOD.EXPLORER_STAGE_ORDER.index("desktop_loop")
        self.assertLess(idx_work, idx_systray)
        self.assertLess(idx_systray, idx_loop)

        # Out-of-order input with systray_init is normalized, and output without systray_init is unchanged
        with_systray = MOD.extract_explorer_stages(
            "EXPLORER_STAGE=desktop_loop dt_ms=120000\n"
            "EXPLORER_STAGE=systray_init dt_ms=95000\n"
            "EXPLORER_STAGE=work_area dt_ms=72000\n"
        )
        self.assertEqual(list((with_systray or {}).keys()), ["work_area", "systray_init", "desktop_loop"])
        self.assertEqual(with_systray, {"work_area": 72000, "systray_init": 95000, "desktop_loop": 120000})

        without_systray = MOD.extract_explorer_stages(
            "EXPLORER_STAGE=desktop_loop dt_ms=120000\n"
            "EXPLORER_STAGE=work_area dt_ms=72000\n"
        )
        self.assertEqual(list((without_systray or {}).keys()), ["work_area", "desktop_loop"])
        self.assertNotIn("systray_init", without_systray or {})

    def test_systray_init_table_formatting_present_and_omitted(self) -> None:
        table_multi = MOD.format_acceptance_table(
            {
                "profile": "startup-split",
                "explorer_stages": {
                    "round1": {"first_trace": 65000, "desktop_create": 66000, "x11drv_init": 70000, "systray_init": 95000, "ready": 120000},
                    "round2": {"first_trace": 20000, "desktop_create": 21000, "x11drv_init": 22000, "systray_init": 35000, "ready": 45000},
                },
            }
        )
        self.assertIn("explorer_systray_init_ms=95000->35000", table_multi)
        self.assertIn("explorer_x11drv_init_ms=70000->22000", table_multi)

        table_single = MOD.format_acceptance_table(
            {
                "profile": "startup-split",
                "explorer_stages": {"first_trace": 65000, "desktop_create": 66000, "systray_init": 95000, "ready": 120000},
            }
        )
        self.assertIn("explorer_systray_init_ms=95000", table_single)

        table_without = MOD.format_acceptance_table(
            {
                "profile": "startup-split",
                "explorer_stages": {
                    "round1": {"first_trace": 65000, "desktop_create": 66000, "ready": 120000},
                    "round2": {"first_trace": 20000, "desktop_create": 21000, "ready": 45000},
                },
            }
        )
        self.assertNotIn("explorer_systray_init_ms=", table_without)
        self.assertIn("explorer_desktop_create_ms=66000->21000", table_without)

    def test_minigame_input_changed_waits_past_2_5s_under_default_10s_timeout(self) -> None:
        class SlowPresentPage:
            def __init__(self, clock_ref):
                self.clock_ref = clock_ref
                self.status_polls = 0

            def evaluate(self, js):
                if "#gpu-status" in js and "getImageData" not in js:
                    self.status_polls += 1
                    presents = 4 if self.clock_ref[0] >= 3.5 else 3
                    return f"backend=webgpu presents={presents}"
                if self.clock_ref[0] >= 3.5:
                    return {
                        "nonZero": 720,
                        "sum": 15000,
                        "uniq": 6,
                        "hash": "after35s",
                        "presents": 4,
                        "gs": "backend=webgpu presents=4",
                    }
                return {
                    "nonZero": 400,
                    "sum": 8000,
                    "uniq": 4,
                    "hash": "ready0",
                    "presents": 3,
                    "gs": "backend=webgpu presents=3",
                }

        clock = [0.0]

        def fake_now() -> float:
            return clock[0]

        def fake_sleep(dt: float) -> None:
            clock[0] += dt

        captured_phases: set[tuple[int, str]] = set()
        ready_presents_by_round: dict[int, int] = {}
        ready_hashes_by_round: dict[int, str] = {}
        page = SlowPresentPage(clock)
        lines = ["MINIGAME_READY_OK"]
        best = MOD.maybe_capture_live_minigame_snapshot(
            profile="d3d11-minigame",
            done_count=0,
            console_lines=lines,
            round_console_start=0,
            captured_phases=captured_phases,
            best_canvas_stats=None,
            page=page,
            ready_presents_by_round=ready_presents_by_round,
            ready_hashes_by_round=ready_hashes_by_round,
            now_fn=fake_now,
            sleep_fn=fake_sleep,
        )
        self.assertEqual(ready_hashes_by_round[1], "ready0")

        lines.append("MINIGAME_INPUT_CHANGED_FRAME_OK")
        best = MOD.maybe_capture_live_minigame_snapshot(
            profile="d3d11-minigame",
            done_count=0,
            console_lines=lines,
            round_console_start=0,
            captured_phases=captured_phases,
            best_canvas_stats=best,
            page=page,
            ready_presents_by_round=ready_presents_by_round,
            ready_hashes_by_round=ready_hashes_by_round,
            now_fn=fake_now,
            sleep_fn=fake_sleep,
        )
        self.assertGreaterEqual(clock[0], 3.5)
        self.assertEqual(best["hash"], "after35s")
        self.assertEqual(best["presents"], 4)


if __name__ == "__main__":
    unittest.main()
