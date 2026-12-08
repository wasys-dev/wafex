# SPDX-License-Identifier: MIT
"""Unit tests for prepare-acceptance-variant.py."""

import importlib.util
from pathlib import Path
import unittest


def load_prepare_acceptance_variant():
    script_path = Path(__file__).with_name("prepare-acceptance-variant.py")
    spec = importlib.util.spec_from_file_location("prepare_acceptance_variant", script_path)
    module = importlib.util.module_from_spec(spec)
    assert spec is not None and spec.loader is not None
    spec.loader.exec_module(module)
    return module


class PrepareAcceptanceVariantTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mod = load_prepare_acceptance_variant()

    def test_custom_app_exports_alsa_perf_defaults(self) -> None:
        script = self.mod.build_wine_x11_run_script(profile="custom-app")
        self.assertIn('export FEX_ALSA_MAX_RATE="${FEX_ALSA_MAX_RATE:-44100}"', script)
        self.assertIn('export FEX_ALSA_MIN_PERIOD_US="${FEX_ALSA_MIN_PERIOD_US:-20000}"', script)
        self.assertNotIn("FEX_ALSA_DEBUG", script)

    def test_audio_probe_keeps_default_alsa_rate_and_period(self) -> None:
        script = self.mod.build_wine_x11_run_script(profile="audio-probe")
        self.assertIn('export FEX_ALSA_DEBUG="${FEX_ALSA_DEBUG:-1}"', script)
        self.assertIn('export FEX_TRACE_GUEST_FAULTS="${FEX_TRACE_GUEST_FAULTS:-1}"', script)
        self.assertNotIn("FEX_ALSA_MAX_RATE", script)
        self.assertNotIn("FEX_ALSA_MIN_PERIOD_US", script)


if __name__ == "__main__":
    unittest.main()
