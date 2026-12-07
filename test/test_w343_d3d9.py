#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent


class Wave343D3D9Tests(unittest.TestCase):
    def test_build_dxvk_probe_rejects_empty_output(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            res = subprocess.run(
                [sys.executable, str(ROOT / "scripts/build-dxvk-probe.py"), "--output", "   ", "--dry-run"],
                cwd=td,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("--output must be non-empty", res.stderr)


if __name__ == "__main__":
    unittest.main()
