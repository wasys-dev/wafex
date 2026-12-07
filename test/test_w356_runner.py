#!/usr/bin/env python3
import importlib.util
import pathlib
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def load_acceptance_module():
    path = REPO_ROOT / "scripts" / "run-chrome-dxvk-acceptance.py"
    spec = importlib.util.spec_from_file_location("run_chrome_dxvk_acceptance", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestW356Runner(unittest.TestCase):
    def test_worker_runtime_error_and_user_module_error_surfaced(self) -> None:
        mod = load_acceptance_module()
        sample = (
            "DXVK_RUNNER_START profile=audio-probe\n"
            "error running user module: RuntimeError: unreachable\n"
            "RuntimeError: memory access out of bounds\n"
        )
        wasm_errs = mod.extract_wasm_error_lines(sample)
        self.assertEqual(
            wasm_errs,
            [
                "error running user module: RuntimeError: unreachable",
                "RuntimeError: memory access out of bounds",
            ],
        )
        diag_lines = mod.extract_diag_lines(sample)
        self.assertIn("error running user module: RuntimeError: unreachable", diag_lines)
        self.assertIn("RuntimeError: memory access out of bounds", diag_lines)

        payload = {
            "result": "FAIL",
            "app_exit": -11,
            "timed_out": False,
            "stalled": False,
            "console_text": sample,
            "gpu_status": "",
            "audio_status": "",
            "page_errors": [],
            "rounds": [
                {
                    "round": 1,
                    "result": "FAIL",
                    "markers": [],
                    "console_text": sample,
                    "log_text": "",
                }
            ],
        }
        ok, _failures, summary = mod.evaluate_acceptance(
            payload,
            required_markers=["AUDIO_PROBE_OK"],
            require_gpu_presents=0,
            mode="accept",
            profile="audio-probe",
        )
        self.assertFalse(ok)
        self.assertEqual(
            summary["rounds"][0]["wasm_errors"],
            [
                "error running user module: RuntimeError: unreachable",
                "RuntimeError: memory access out of bounds",
            ],
        )


if __name__ == "__main__":
    unittest.main()
