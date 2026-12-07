#!/usr/bin/env python3
import importlib.util
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def load_module(name: str, rel_path: str):
    path = REPO_ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_fake_pe(machine: int = 0x8664, opt_magic: int = 0x020B, subsystem: int = 3) -> bytes:
    buf = bytearray(0x100)
    buf[0:2] = b"MZ"
    e_lfanew = 0x40
    buf[0x3C:0x40] = e_lfanew.to_bytes(4, "little")
    buf[e_lfanew : e_lfanew + 4] = b"PE\x00\x00"
    buf[e_lfanew + 4 : e_lfanew + 6] = machine.to_bytes(2, "little")
    buf[e_lfanew + 24 : e_lfanew + 26] = opt_magic.to_bytes(2, "little")
    buf[e_lfanew + 24 + 68 : e_lfanew + 24 + 70] = subsystem.to_bytes(2, "little")
    return bytes(buf)


def make_fake_tools(bin_dir: pathlib.Path, bad_pe: bool) -> dict[str, str]:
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
    payload = repr(b"NOT_A_PE" if bad_pe else make_fake_pe())
    lld_link.write_text(
        "#!/usr/bin/env python3\n"
        "import pathlib, sys\n"
        "out = [a[5:] for a in sys.argv[1:] if a.startswith('/out:')][0]\n"
        f"pathlib.Path(out).write_bytes({payload})\n",
        encoding="utf-8",
    )
    for p in (dlltool, clang, lld_link):
        p.chmod(p.stat().st_mode | stat.S_IXUSR)
    return {
        "CLANG": str(clang),
        "LLD_LINK": str(lld_link),
        "LLVM_DLLTOOL": str(dlltool),
    }


class TestW343Probes(unittest.TestCase):
    def test_startup_split_verify_pe64_header(self) -> None:
        mod = load_module("build_startup_split_probe", "scripts/build-startup-split-probe.py")
        mod.verify_pe64_header(make_fake_pe(subsystem=3), expected_subsystem=3)
        mod.verify_pe64_header(make_fake_pe(subsystem=2), expected_subsystem=2)
        with self.assertRaises(RuntimeError):
            mod.verify_pe64_header(b"BAD")
        with self.assertRaises(RuntimeError):
            mod.verify_pe64_header(make_fake_pe(machine=0x014C), expected_subsystem=3)
        with self.assertRaises(RuntimeError):
            mod.verify_pe64_header(make_fake_pe(opt_magic=0x010B), expected_subsystem=3)
        with self.assertRaises(RuntimeError):
            mod.verify_pe64_header(make_fake_pe(subsystem=2), expected_subsystem=3)

    def test_invalid_pe_does_not_leave_output_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = pathlib.Path(tmp)
            env = os.environ.copy()
            env.update(make_fake_tools(tmp_dir, bad_pe=True))

            audio_out = tmp_dir / "audio.exe"
            res_audio = subprocess.run(
                [sys.executable, str(REPO_ROOT / "scripts" / "build-audio-probe.py"), "--output", str(audio_out)],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_audio.returncode, 0)
            self.assertFalse(audio_out.exists())

            input_out = tmp_dir / "input.exe"
            res_input = subprocess.run(
                [sys.executable, str(REPO_ROOT / "scripts" / "build-input-probe.py"), "--output", str(input_out)],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_input.returncode, 0)
            self.assertFalse(input_out.exists())

            split_dir = tmp_dir / "split"
            res_split = subprocess.run(
                [sys.executable, str(REPO_ROOT / "scripts" / "build-startup-split-probe.py"), "--output-dir", str(split_dir)],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_split.returncode, 0)
            self.assertFalse((split_dir / "pe_noop.exe").exists())
            self.assertFalse((split_dir / "pe_win.exe").exists())


if __name__ == "__main__":
    unittest.main()
