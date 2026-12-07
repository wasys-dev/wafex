import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def _load_module(name: str, rel_path: str):
    path = ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PREP_MOD = _load_module("prepare_acceptance_variant_w352", "scripts/prepare-acceptance-variant.py")
ACC_MOD = _load_module("run_chrome_dxvk_acceptance_w352", "scripts/run-chrome-dxvk-acceptance.py")


class PrepareAcceptanceVariantTests(unittest.TestCase):
    def test_audio_probe_profile_constants_and_inject_spec(self) -> None:
        self.assertEqual(
            PREP_MOD.PROFILE_DEFAULT_TARGETS["audio-probe"],
            "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe",
        )
        self.assertEqual(
            PREP_MOD.PROFILE_STALE_HYPHEN_PES["audio-probe"],
            "/tmp/wineprefix/drive_c/windows/system32/audio-probe.exe",
        )

        with tempfile.TemporaryDirectory() as td:
            pe = Path(td) / "probe.exe"
            pe.write_bytes(b"MZ" + b"\x00" * 128)

            src, dst = PREP_MOD.parse_inject_spec(str(pe), profile="audio-probe")
            self.assertEqual(src, pe.resolve())
            self.assertEqual(dst, "/tmp/wineprefix/drive_c/windows/system32/audio_probe.exe")

            src2, dst2 = PREP_MOD.parse_inject_spec(f"{pe}:/tmp/wineprefix/custom.exe")
            self.assertEqual(src2, pe.resolve())
            self.assertEqual(dst2, "/tmp/wineprefix/custom.exe")

            with self.assertRaises(ValueError):
                PREP_MOD.parse_inject_spec(str(pe), profile=None)
            with self.assertRaises(ValueError):
                PREP_MOD.parse_inject_spec(":/tmp/wineprefix/custom.exe")
            with self.assertRaises(FileNotFoundError):
                PREP_MOD.parse_inject_spec(str(Path(td) / "missing.exe"), profile="audio-probe")
            with self.assertRaises(ValueError):
                PREP_MOD.parse_inject_spec(td, profile="audio-probe")

    def test_app_winedebug_rejects_empty_and_multiline(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base_img = Path(td) / "base.ext4"
            out_img = Path(td) / "out.ext4"
            base_img.write_bytes(b"\x00" * 4096)

            for bad_debug in ("", "   ", "err+all\n+warn", "err+all\r+warn"):
                old_argv = sys.argv
                try:
                    sys.argv = [
                        "prepare-acceptance-variant.py",
                        "--base",
                        str(base_img),
                        "--output",
                        str(out_img),
                        "--profile",
                        "audio-probe",
                        "--app-winedebug",
                        bad_debug,
                    ]
                    with self.assertRaises(ValueError):
                        PREP_MOD.main()
                finally:
                    sys.argv = old_argv


class ValidateAudioStatusTests(unittest.TestCase):
    def test_healthy_status_and_probe_markers(self) -> None:
        failures: list[str] = []
        payload = {
            "audio_status": "state=running frames=240 error=none",
            "console_text": "AUDIO_PROBE_WHDR_DONE=0\nAUDIO_PROBE_WAIT_MS=100\n",
            "rounds": [
                {"console_text": "AUDIO_PROBE_WHDR_DONE=1\nAUDIO_PROBE_WAIT_MS=250\n"}
            ],
        }
        status_str, kv = ACC_MOD.validate_audio_status(payload, "audio-probe", "accept", failures)
        self.assertEqual(failures, [])
        self.assertEqual(status_str, "state=running frames=240 error=none")
        self.assertIsNotNone(kv)
        assert kv is not None
        self.assertEqual(kv["state"], "running")
        self.assertEqual(kv["frames"], 240)
        self.assertTrue(kv["whdr_done"])
        self.assertEqual(kv["wait_ms"], 250)

    def test_unhealthy_empty_and_zero_frame_failures(self) -> None:
        for raw, expected_substr in (
            ("", "audio_status is empty"),
            ("state=error frames=10", "audio_status unhealthy"),
            ("state=closed frames=10", "audio_status unhealthy"),
            ("state=running error=EINVAL frames=10", "audio_status unhealthy"),
            ("state=running frames=0 error=0", "audio_status frames=0, expected > 0"),
        ):
            failures: list[str] = []
            ACC_MOD.validate_audio_status({"audio_status": raw}, "audio-probe", "accept", failures)
            self.assertTrue(
                any(expected_substr in msg for msg in failures),
                f"expected {expected_substr!r} in {failures!r} for raw={raw!r}",
            )

    def test_none_or_non_accept_mode_skips_failure(self) -> None:
        failures: list[str] = []
        status_str, kv = ACC_MOD.validate_audio_status({}, "audio-probe", "accept", failures)
        self.assertEqual(failures, [])
        self.assertIsNone(status_str)
        self.assertIsNone(kv)

        ACC_MOD.validate_audio_status({"audio_status": "state=error"}, "audio-probe", "bench", failures)
        ACC_MOD.validate_audio_status({"audio_status": "state=error"}, "d3d11-cube", "accept", failures)
        self.assertEqual(failures, [])
