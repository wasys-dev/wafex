import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "scripts" / "run-chrome-dxvk-acceptance.py"


class RunChromeDxvkAcceptanceTests(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
