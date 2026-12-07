import importlib.util
import io
import json
import math
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def _load_module(name: str, rel_path: str):
    path = ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


BOOT_MOD = _load_module("analyze_boot_profile_w349", "scripts/analyze-boot-profile.py")
SUM_MOD = _load_module("summarize_acceptance_runs_w349", "scripts/summarize-acceptance-runs.py")


class AnalyzeBootProfileEdgeCaseTests(unittest.TestCase):
    def test_malformed_json_and_non_utf8_in_boot_log_do_not_crash(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            log_path = Path(td) / "corrupt.log"
            raw_bytes = (
                b"[+0.10s] DXVK_XWAYLAND_READY=1 elapsed=0.10s\n"
                b"[+0.20s] CODE_CACHE_STATS: {broken json\n"
                b"[+0.30s] CODE_CACHE_SUMMARY: {also: broken\n"
                b"[+0.40s] ACCEPTANCE_SUMMARY: [not_an_object\n"
                b"[+0.50s] DXVK_CANVAS_LIVE phase=draw round=1: {bad\n"
                b"[+0.60s] MINIGAME_FRAME_DIFF: {bad\n"
                b"[+0.70s] \xff\xfe\xfd invalid utf8 bytes\n"
                b"[+1.00s] DXVK_EXPLORER_READY=1 elapsed=1.00s\n"
            )
            log_path.write_bytes(raw_bytes)
            report = BOOT_MOD.parse_boot_log_file(log_path)
            self.assertEqual(report["stages"]["xwayland_s"], 0.1)
            self.assertEqual(report["stages"]["explorer_s"], 1.0)
            self.assertIsNone(report["code_cache_stats"])

    def test_non_numeric_and_zero_denominators_are_safe(self) -> None:
        self.assertIsNone(
            BOOT_MOD._build_explorer_stage_intervals(
                {"launch": "bad", "ready": 0, "rpcss": None}
            )
        )
        ivs = BOOT_MOD._build_explorer_stage_intervals(
            {"launch": 0, "rpcss": 15, "display_settings": "bad", "ready": 0}
        )
        self.assertIsNotNone(ivs)
        self.assertEqual(len(ivs), 1)
        self.assertEqual(ivs[0]["delta_ms"], 15)
        self.assertIsNone(ivs[0]["pct_of_ready"])

        sp = BOOT_MOD._build_round1_to_round2_speedup(
            {"round1_vs_round2": {"r1_explorer_s": 2.0, "r2_explorer_s": 0.0, "r1_app_s": "bad", "r2_app_s": 1.0}},
            [],
            {
                "round1": {"hitRate": "nan", "hits": 0, "misses": 0},
                "round2": {"hitRate": float("inf"), "hits": 0, "misses": 0},
            },
        )
        self.assertIsNotNone(sp)
        self.assertIsNone(sp["explorer_s"]["speedup"])
        self.assertIsNone(sp["app_s"]["delta"])
        self.assertIsNone(sp["hit_rate"]["r1"])
        self.assertIsNone(sp["hit_rate"]["r2"])

        warn = BOOT_MOD.detect_warm_cache_hydration_timeout(
            {
                "hydratedEntries": "bad",
                "hostHydrateStats": {"requests": "3", "lastRowCount": "10", "lastHydrateMs": "nan"},
            }
        )
        self.assertIsNotNone(warn)
        self.assertEqual(warn["host_hydrate_requests"], 3)
        self.assertEqual(warn["post_round_hydrated_ms"], 0.0)

    def test_cli_returns_2_on_missing_file_or_bad_json_out(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            log_path = Path(td) / "ok.log"
            log_path.write_text("[+0.5s] DXVK_XWAYLAND_READY=1 elapsed=0.5s\n", encoding="utf-8")

            err = io.StringIO()
            with redirect_stderr(err):
                rc_missing = BOOT_MOD.main([str(Path(td) / "missing.log")])
            self.assertEqual(rc_missing, 2)

            err = io.StringIO()
            with redirect_stderr(err):
                rc_same = BOOT_MOD.main([str(log_path), "--json-out", str(log_path)])
            self.assertEqual(rc_same, 2)

            err = io.StringIO()
            with redirect_stderr(err):
                rc_dir = BOOT_MOD.main([str(log_path), "--json-out", td])
            self.assertEqual(rc_dir, 2)


class SummarizeAcceptanceRunsEdgeCaseTests(unittest.TestCase):
    def test_corrupted_round_and_code_cache_fields_do_not_crash(self) -> None:
        summary = {
            "mode": "accept",
            "profile": "d3d11-cube",
            "ok": True,
            "rounds": [
                {
                    "round": "bad",
                    "app_exit": 0,
                    "gpu_presents": 5,
                    "codeCacheStats": [
                        {
                            "round": "bad",
                            "phase": "live",
                            "hits": "bad",
                            "misses": None,
                            "totalCompileMs": "N/A",
                            "hydratedEntries": "5",
                            "hydratedMs": "nan",
                        }
                    ],
                },
                {
                    "round": None,
                    "app_exit": 0,
                    "gpu_presents": 5,
                    "codeCacheStats": {"hits": 10, "misses": 0},
                },
            ],
        }
        row = SUM_MOD.extract_run_row(summary, "corrupt-run", include_round_details=True)
        self.assertEqual(row["round_details"][0]["round"], 1)
        self.assertEqual(row["round_details"][0]["codeCacheStats"]["hydratedEntries"], 5)
        self.assertEqual(row["round_details"][0]["codeCacheStats"]["hydratedMs"], 0.0)
        self.assertEqual(row["round_details"][1]["round"], 2)
        self.assertIn("round1", row["code_cache_by_round"])
        self.assertIn("round2", row["code_cache_by_round"])

    def test_baseline_non_utf8_and_zero_cur_speedup(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base_path = Path(td) / "baseline.json"
            payload = (
                b'{"profile":"d3d11-cube","timing":{"explorer_s":4.0,"app_s":2.0},"note":"'
                + b"\xff\xfe"
                + b'"}'
            )
            base_path.write_bytes(payload)
            loaded = SUM_MOD.load_baseline_summary(base_path)
            self.assertIn("d3d11-cube", loaded)

            comp = SUM_MOD.compute_baseline_comparison(
                [{"run": "cur", "profile": "d3d11-cube", "timing": {"explorer_s": 0.0, "app_s": math.nan}}],
                loaded,
            )
            self.assertEqual(len(comp), 1)
            self.assertIsNone(comp[0]["explorer_speedup"])
            self.assertIsNone(comp[0]["app_speedup"])

    def test_malformed_json_and_unwritable_output_return_exit_2(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bad_json = Path(td) / "bad.json"
            bad_json.write_text("{not valid json", encoding="utf-8")

            err = io.StringIO()
            with redirect_stderr(err):
                rc_bad = SUM_MOD.main([str(bad_json)])
            self.assertEqual(rc_bad, 2)

            good_json = Path(td) / "good.json"
            good_json.write_text(json.dumps({"profile": "p", "ok": True}), encoding="utf-8")
            not_a_dir = Path(td) / "file_as_dir"
            not_a_dir.write_text("x", encoding="utf-8")

            err = io.StringIO()
            with redirect_stderr(err):
                rc_out = SUM_MOD.main([str(good_json), "--out-json", str(not_a_dir / "out.json")])
            self.assertEqual(rc_out, 2)


if __name__ == "__main__":
    unittest.main()
