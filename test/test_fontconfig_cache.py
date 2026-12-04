# SPDX-License-Identifier: MIT
import json
import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
PREPARE_SCRIPT = REPO_ROOT / "scripts" / "prepare-acceptance-variant.py"
HOST_DEJAVU = pathlib.Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")


class FontconfigCacheTests(unittest.TestCase):
    def test_fast_fontconfig_empties_conf_avail_and_preserves_cache_hit(self) -> None:
        if not HOST_DEJAVU.is_file() or not shutil.which("fc-cache") or not shutil.which("mke2fs"):
            self.skipTest("requires DejaVuSans.ttf, fc-cache, and mke2fs")

        with tempfile.TemporaryDirectory(prefix="fc-cache-w181-") as tmp:
            tmp_dir = pathlib.Path(tmp)
            seed = tmp_dir / "seed"
            font_dir = seed / "usr" / "share" / "fonts" / "truetype" / "dejavu"
            conf_avail = seed / "usr" / "share" / "fontconfig" / "conf.avail"
            font_dir.mkdir(parents=True, exist_ok=True)
            conf_avail.mkdir(parents=True, exist_ok=True)
            shutil.copy2(HOST_DEJAVU, font_dir / "DejaVuSans.ttf")
            (conf_avail / "10-hinting-slight.conf").write_text(
                '<?xml version="1.0"?><fontconfig></fontconfig>\n',
                encoding="utf-8",
            )
            os.utime(font_dir, (1691689145, 1691689145))

            base_img = tmp_dir / "base.ext4"
            subprocess.run(
                [
                    "mke2fs",
                    "-t",
                    "ext4",
                    "-O",
                    "^metadata_csum",
                    "-E",
                    "root_owner=0:0",
                    "-d",
                    str(seed),
                    "-m",
                    "0",
                    "-F",
                    str(base_img),
                    "8M",
                ],
                check=True,
                capture_output=True,
            )

            out_img = tmp_dir / "out.ext4"
            res = subprocess.run(
                [
                    "python3",
                    str(PREPARE_SCRIPT),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-fontconfig",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertTrue(summary["fastFontconfig"])
            self.assertTrue(any("-le64.cache-" in p for p in summary["fontconfigCacheFiles"]))

            ls_avail = subprocess.run(
                ["debugfs", "-R", "ls -l /usr/share/fontconfig/conf.avail", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            entries = [
                line.split()[-1]
                for line in ls_avail.stdout.splitlines()
                if line.strip() and not line.strip().startswith("debugfs")
            ]
            self.assertEqual(sorted(entries), [".", ".."])

            ls_bak = subprocess.run(
                ["debugfs", "-R", "ls -l /usr/share/fontconfig/conf.avail.bak", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("10-hinting-slight.conf", ls_bak.stdout)

            if shutil.which("e2fsck"):
                fsck = subprocess.run(
                    ["e2fsck", "-fn", str(out_img)],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(fsck.returncode, 0)


if __name__ == "__main__":
    unittest.main()
