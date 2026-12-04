import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "scripts" / "summarize-acceptance-runs.py"
SPEC = importlib.util.spec_from_file_location("summarize_acceptance_runs", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class SummarizeAcceptanceRunsTests(unittest.TestCase):
    def test_surfaces_shared_mod_hits_rebuilds_shares_rss_and_swap_from_summary_json_and_log(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            sum_path = Path(td) / "w210.summary.json"
            log_path = Path(td) / "w210-log.log"
            sum_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "d3d11-scene",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 9,
                        "host_mem": {
                            "peak_chrome_rss_mib": 4123.5,
                            "peak_swap_used_mib": 210.0,
                            "swap_used_mib_delta": 85.5,
                        },
                        "codeCacheStats": [
                            {
                                "round": 1,
                                "phase": "live",
                                "hits": 500,
                                "misses": 5,
                                "sharedModuleHits": 95,
                                "hostHydrateStats": {
                                    "requests": 4,
                                    "idbReads": 1,
                                    "sharedHits": 3,
                                    "packedRebuilds": 2,
                                    "compiledModuleShares": 1200,
                                    "compiledModuleFallbacks": 1,
                                    "lastRowCount": 24576,
                                    "lastHydrateMs": 420.0,
                                },
                            }
                        ],
                        "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 9}],
                    }
                ),
                encoding="utf-8",
            )
            log_path.write_text(
                "\n".join(
                    [
                        "ACCEPTANCE_SUMMARY: "
                        + json.dumps(
                            {
                                "mode": "accept",
                                "profile": "audio-probe",
                                "ok": True,
                                "app_exit": 0,
                                "rounds_count": 1,
                                "gpu_presents": 0,
                                "host_mem": {
                                    "peak_chrome_rss_mib": 1900.0,
                                    "swap_used_mib_delta": 12.5,
                                },
                                "codeCacheSummary": {
                                    "hits": 300,
                                    "misses": 1,
                                    "sharedModuleHits": 42,
                                    "packedRebuilds": 1,
                                    "compiledModuleShares": 310,
                                },
                                "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 0}],
                            }
                        )
                    ]
                ),
                encoding="utf-8",
            )

            entries = [MOD.load_summary_entry(str(sum_path)), MOD.load_summary_entry(str(log_path))]
            agg = MOD.summarize_runs(entries)
            rows = {r["profile"]: r for r in agg["rows"]}

            d3d = rows["d3d11-scene"]
            self.assertEqual(d3d["shared_mod_hits"], 95)
            self.assertEqual(d3d["packed_rebuilds"], 2)
            self.assertEqual(d3d["compiled_module_shares"], 1200)
            self.assertEqual(d3d["peak_chrome_rss_mib"], 4123.5)
            self.assertEqual(d3d["swap_used_mib_delta"], 85.5)

            aud = rows["audio-probe"]
            self.assertEqual(aud["shared_mod_hits"], 42)
            self.assertEqual(aud["packed_rebuilds"], 1)
            self.assertEqual(aud["compiled_module_shares"], 310)
            self.assertEqual(aud["peak_chrome_rss_mib"], 1900.0)
            self.assertEqual(aud["swap_used_mib_delta"], 12.5)

            md = MOD.format_markdown_report(entries)
            self.assertIn("smh=95", md)
            self.assertIn("smh=42", md)
            self.assertIn("/reb=2/mod=1200/1", md)
            self.assertIn("4124/210(+86) MiB", md)

    def test_surfaces_audio_frames_whdr_done_wait_ms_and_cube_metrics(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            aud_path = Path(td) / "audio-probe.json"
            d9_path = Path(td) / "d3d9-cube.json"
            d11_path = Path(td) / "d3d11-cube.json"
            aud_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "audio-probe",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 0,
                        "audio_summary": {
                            "state": "running",
                            "audio_frames": 5292,
                            "whdr_done": True,
                            "wait_ms": 340,
                        },
                        "rounds": [
                            {
                                "round": 1,
                                "app_exit": 0,
                                "markers": ["AUDIO_PROBE_OPEN_OK", "AUDIO_PROBE_WRITE_OK", "AUDIO_PROBE_OK"],
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            d9_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "d3d9-cube",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 10,
                        "dynamicVb": True,
                        "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 10, "nonBgCount": 12100}],
                    }
                ),
                encoding="utf-8",
            )
            d11_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "d3d11-cube",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 10,
                        "bc3": True,
                        "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 10, "nonBgCount": 36269}],
                    }
                ),
                encoding="utf-8",
            )

            entries = [
                MOD.load_summary_entry(str(aud_path)),
                MOD.load_summary_entry(str(d9_path)),
                MOD.load_summary_entry(str(d11_path)),
            ]
            agg = MOD.summarize_runs(entries)
            rows = {r["profile"]: r for r in agg["rows"]}

            aud = rows["audio-probe"]
            self.assertEqual(aud["audio_frames"], 5292)
            self.assertIs(aud["whdr_done"], True)
            self.assertEqual(aud["audio_wait_ms"], 340)

            md = MOD.format_markdown_report(entries)
            self.assertIn("open/write/whdr=1/ok/frames=5292/wait=340ms", md)
            self.assertIn("d3d9-cube:PASS(presents=10,nonBg=12100,dynamicVb)", md)
            self.assertIn("d3d11-cube:PASS(presents=10,nonBg=36269,bc3)", md)

    def test_surfaces_no_draw_negative_matched_and_startup_split_formatting(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            neg_path = Path(td) / "d3d9-cube-nodraw.json"
            sp_path = Path(td) / "startup-split.json"
            neg_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "d3d9-cube",
                        "expect_negative": "no-draw",
                        "negative_matched": True,
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 2,
                        "gpu_presents": 20,
                        "rounds": [
                            {"round": 1, "app_exit": 0, "gpu_presents": 10, "nonBgCount": 0},
                            {"round": 2, "app_exit": 0, "gpu_presents": 10, "nonBgCount": 0},
                        ],
                    }
                ),
                encoding="utf-8",
            )
            sp_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "startup-split",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 0,
                        "startup_split": {
                            "noop_ms": 14000,
                            "win_ms": 401000,
                            "pre_window_s": 400.5,
                        },
                        "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 0}],
                    }
                ),
                encoding="utf-8",
            )

            entries = [MOD.load_summary_entry(str(neg_path)), MOD.load_summary_entry(str(sp_path))]
            agg = MOD.summarize_runs(entries)
            rows = {r["profile"]: r for r in agg["rows"]}

            neg = rows["d3d9-cube"]
            self.assertEqual(neg["expect_negative"], "no-draw")
            self.assertIs(neg["negative_matched"], True)
            self.assertEqual(neg["rounds"], 2)

            sp = rows["startup-split"]
            self.assertEqual(sp["startup_split"]["win_overhead_ms"], 387000)

            md = MOD.format_markdown_report(entries)
            self.assertIn("| d3d9-cube-nodraw | d3d9-cube | accept | no-draw | 2 | 0 | 20 |", md)
            self.assertIn("noop=14000ms/win=401000ms/ovh=387000ms/prewin=400.5s", md)
            self.assertIn("startup-split:PASS(noop=14000ms/win=401000ms/ovh=387000ms/prewin=400.5s)", md)

    def test_surfaces_nested_input_probe_and_round_startup_split_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ip_path = Path(td) / "input-probe-nested.json"
            sp_path = Path(td) / "startup-split-round.json"
            ip_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "input-probe",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 0,
                        "input_probe": {
                            "status": "ok",
                            "state": "ok",
                            "events": 7,
                            "probe_ok": True,
                        },
                        "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 0}],
                    }
                ),
                encoding="utf-8",
            )
            sp_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "startup-split",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 0,
                        "rounds": [
                            {
                                "round": 1,
                                "app_exit": 0,
                                "gpu_presents": 0,
                                "startup_split": {"noop_ms": 5000, "win_ms": 22000},
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )

            entries = [MOD.load_summary_entry(str(ip_path)), MOD.load_summary_entry(str(sp_path))]
            agg = MOD.summarize_runs(entries)
            rows = {r["profile"]: r for r in agg["rows"]}

            ip_row = rows["input-probe"]
            self.assertEqual(ip_row["input_probe"], {"status": "ok", "events": 7, "probe_ok": True})
            self.assertEqual(ip_row["input_status"], "ok")
            self.assertEqual(ip_row["input_summary"], {"state": "ok", "events": 7})

            sp_row = rows["startup-split"]
            self.assertEqual(sp_row["startup_split"]["noop_ms"], 5000)
            self.assertEqual(sp_row["startup_split"]["win_ms"], 22000)
            self.assertEqual(sp_row["startup_split"]["win_overhead_ms"], 17000)

            md = MOD.format_markdown_report(entries)
            self.assertIn("| input_probe | startup_split (noop/win/ovh) | ok |", md)
            self.assertIn("events=7/state=ok", md)
            self.assertIn("noop=5000ms/win=22000ms/ovh=17000ms", md)

    def test_surfaces_startup_split_substages_and_syscall_dense_summary(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            sp_path = Path(td) / "startup-split-substages.json"
            sp_path.write_text(
                json.dumps(
                    {
                        "mode": "accept",
                        "profile": "startup-split",
                        "ok": True,
                        "app_exit": 0,
                        "rounds_count": 1,
                        "gpu_presents": 0,
                        "startup_split": {
                            "noop_ms": 4500,
                            "win_ms": 402000,
                            "win_overhead_ms": 397500,
                            "split_noop_entry_ms": 4250,
                            "split_win_pre_entry_ms": 400000,
                            "split_win_createwin_ms": 1500,
                            "split_win_first_msg_ms": 250,
                        },
                        "syscall_dense_summary": {
                            "window_count": 32,
                            "total_dt_ms": 95000,
                            "total_sys_delta": 15676,
                            "avg_ms_per_sys": 6.06,
                        },
                        "rounds": [{"round": 1, "app_exit": 0, "gpu_presents": 0}],
                    }
                ),
                encoding="utf-8",
            )

            entries = [MOD.load_summary_entry(str(sp_path))]
            agg = MOD.summarize_runs(entries)
            row = agg["rows"][0]
            self.assertEqual(row["startup_split"]["split_noop_entry_ms"], 4250)
            self.assertEqual(row["startup_split"]["split_win_pre_entry_ms"], 400000)
            self.assertEqual(row["startup_split"]["split_win_createwin_ms"], 1500)
            self.assertEqual(row["startup_split"]["split_win_first_msg_ms"], 250)
            self.assertEqual(row["syscall_dense_summary"]["avg_ms_per_sys"], 6.06)

            md = MOD.format_markdown_report(entries)
            self.assertIn("noop_ent=4250ms/win_pre=400000ms/cw=1500ms/msg=250ms", md)
            self.assertIn("| syscall_dense (win/sys/ms) |", md)
            self.assertIn("| 32w/15676sys/6.06ms |", md)


if __name__ == "__main__":
    unittest.main()
