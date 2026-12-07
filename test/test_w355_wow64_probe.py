#!/usr/bin/env python3
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def make_fake_tools(bin_dir: pathlib.Path) -> dict[str, str]:
    dlltool = bin_dir / "llvm-dlltool"
    clang = bin_dir / "clang"
    lld_link = bin_dir / "lld-link"

    dlltool.write_text(
        "#!/usr/bin/env python3\n"
        "import pathlib, sys\n"
        "args = sys.argv[1:]\n"
        "out = args[args.index('-l') + 1]\n"
        "pathlib.Path(out).write_bytes(b'!<arch>\\n')\n",
        encoding="utf-8",
    )
    clang.write_text(
        "#!/usr/bin/env python3\n"
        "import pathlib, sys\n"
        "args = sys.argv[1:]\n"
        "out = args[args.index('-o') + 1]\n"
        "pathlib.Path(out).write_bytes(b'OBJ')\n",
        encoding="utf-8",
    )
    lld_link.write_text(
        "#!/usr/bin/env python3\n"
        "import pathlib, sys\n"
        "out = [a[5:] for a in sys.argv[1:] if a.startswith('/out:')][0]\n"
        "pathlib.Path(out).write_bytes(b'NOT_A_PE32')\n",
        encoding="utf-8",
    )
    for p in (dlltool, clang, lld_link):
        p.chmod(p.stat().st_mode | stat.S_IXUSR)
    return {
        "CLANG": str(clang),
        "LLD_LINK": str(lld_link),
        "LLVM_DLLTOOL": str(dlltool),
    }


class TestW355Wow64Probe(unittest.TestCase):
    def test_invalid_pe32_does_not_leave_output_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)
            env = os.environ.copy()
            env.update(make_fake_tools(tmp_dir))

            out_exe = tmp_dir / "wow64.exe"
            res = subprocess.run(
                [sys.executable, str(REPO_ROOT / "scripts" / "build-wow64-probe.py"), "--output", str(out_exe)],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse(out_exe.exists())


if __name__ == "__main__":
    unittest.main()
