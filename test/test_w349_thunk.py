#!/usr/bin/env python3
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "prepare-thunk-provider.py"


def encode_u32_leb(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def build_wasm_with_exports(exports: list[tuple[str, int, int]]) -> bytes:
    sec = bytearray()
    sec.extend(encode_u32_leb(len(exports)))
    for name, kind, idx in exports:
        raw = name.encode("utf-8")
        sec.extend(encode_u32_leb(len(raw)))
        sec.extend(raw)
        sec.append(kind)
        sec.extend(encode_u32_leb(idx))
    out = bytearray(b"\0asm\x01\0\0\0")
    out.append(7)
    out.extend(encode_u32_leb(len(sec)))
    out.extend(sec)
    return bytes(out)


class TestW349Thunk(unittest.TestCase):
    def _make_stub_tool(self, directory: pathlib.Path, lines: list[str]) -> pathlib.Path:
        tool = directory / "fake-stub-tool"
        payload = repr("\n".join(lines) + "\n")
        tool.write_text(
            "#!/usr/bin/env python3\n"
            "import pathlib, sys\n"
            "args = sys.argv[1:]\n"
            "out = args[args.index('-o') + 1]\n"
            f"pathlib.Path(out).write_text({payload}, encoding='utf-8')\n",
            encoding="utf-8",
        )
        tool.chmod(tool.stat().st_mode | stat.S_IXUSR)
        return tool

    def test_valid_provider_and_data_import(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            provider = d / "provider.wasm"
            provider.write_bytes(build_wasm_with_exports([("fn_a", 0, 0), ("glob_a", 3, 0)]))
            tool = self._make_stub_tool(d, ["#STUB", "fn_a"])
            stub_out = d / "out.stub"
            allow_out = d / "out.allow"

            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--import-stub-tool",
                    str(tool),
                    "--provider",
                    str(provider),
                    "--stub-output",
                    str(stub_out),
                    "--allow-output",
                    str(allow_out),
                    "--data-import",
                    "glob_a",
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(stub_out.read_text(encoding="utf-8"), "#STUB\nfn_a\n")
            self.assertEqual(allow_out.read_text(encoding="utf-8"), "glob_a\n")

    def test_mismatched_stub_does_not_leave_output_files(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            provider = d / "provider.wasm"
            provider.write_bytes(build_wasm_with_exports([("fn_a", 0, 0)]))
            tool = self._make_stub_tool(d, ["#STUB", "fn_wrong"])
            stub_out = d / "out.stub"
            allow_out = d / "out.allow"

            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--import-stub-tool",
                    str(tool),
                    "--provider",
                    str(provider),
                    "--stub-output",
                    str(stub_out),
                    "--allow-output",
                    str(allow_out),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse(stub_out.exists())
            self.assertFalse(allow_out.exists())
            self.assertEqual([p.name for p in d.iterdir() if p.name.startswith(".")], [])

    def test_rejects_non_global_and_duplicate_data_import(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            provider = d / "provider.wasm"
            provider.write_bytes(build_wasm_with_exports([("fn_a", 0, 0), ("glob_a", 3, 0)]))
            tool = self._make_stub_tool(d, ["#STUB", "fn_a"])
            stub_out = d / "out.stub"
            allow_out = d / "out.allow"

            res_fn = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--import-stub-tool",
                    str(tool),
                    "--provider",
                    str(provider),
                    "--stub-output",
                    str(stub_out),
                    "--allow-output",
                    str(allow_out),
                    "--data-import",
                    "fn_a",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_fn.returncode, 0)

            res_dup = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--import-stub-tool",
                    str(tool),
                    "--provider",
                    str(provider),
                    "--stub-output",
                    str(stub_out),
                    "--allow-output",
                    str(allow_out),
                    "--data-import",
                    "glob_a",
                    "--data-import",
                    "glob_a",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_dup.returncode, 0)


if __name__ == "__main__":
    unittest.main()
