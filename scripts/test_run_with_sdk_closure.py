# SPDX-License-Identifier: MIT
"""Exercise namespace and import wiring without a downloaded SDK closure."""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


SCRIPT = Path(__file__).with_name("run-with-sdk-closure.py")
REPLAY_SCRIPT = Path(__file__).with_name("replay-linux-bundle.py")
PROFILE = "linux64-abi-dynamic-wasm64"
REVISION = "1" * 40
SDK = f"/nix/store/{'0' * 32}-linux-wasm-dynamic-sdk-wasm64"
RUNTIME = f"/nix/store/{'1' * 32}-linux-wasm-runtime-assets-wasm64"
BOOTSTRAP = f"{'2' * 32}-nix-2.0"
MOCK_NIX_STORE = """#!/bin/bash
set -euo pipefail
case "$1" in
  --load-db)
    [[ $(cat) == "bootstrap registration" ]]
    mkdir -p /nix/var/nix
    printf ready >/nix/var/nix/mock-db
    ;;
  --import)
    [[ $(cat) == "compressed store export" && -f /nix/var/nix/mock-db ]]
    mkdir -p "$FEX_WASM64_SDK_ROOT/bin" "$FEX_WASM64_RUNTIME_ASSETS"
    printf '#!/bin/sh\nprintf "SDK %%s\\n" "$1"\n' >"$FEX_WASM64_SDK_ROOT/bin/wasm-linux-dlopen-cc"
    printf '#!/bin/sh\nprintf "runtime %%s\\n" "$1"\n' >"$FEX_WASM64_RUNTIME_ASSETS/node"
    chmod +x "$FEX_WASM64_SDK_ROOT/bin/wasm-linux-dlopen-cc" "$FEX_WASM64_RUNTIME_ASSETS/node"
    ;;
  --check-validity)
    [[ $# == 3 && $2 == "$FEX_WASM64_SDK_ROOT" && $3 == "$FEX_WASM64_RUNTIME_ASSETS" ]]
    [[ -d $2 && -d $3 ]]
    ;;
  *) exit 90 ;;
esac
"""


@unittest.skipUnless(
    shutil.which("bwrap") and shutil.which("zstd"), "requires bwrap and zstd"
)
class ImportSdkClosureTest(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory(
            prefix="fex-sdk-closure-test-", dir="/tmp"
        )
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.nix_root = self.root / "isolated state"
        self.nix_root.mkdir()
        self.distribution = self.root / "mock Nix distribution"
        executable = self.distribution / "store" / BOOTSTRAP / "bin/nix-store"
        executable.parent.mkdir(parents=True)
        executable.write_text(MOCK_NIX_STORE, encoding="utf-8")
        executable.chmod(0o755)
        (self.distribution / ".reginfo").write_text(
            "bootstrap registration", encoding="utf-8"
        )

        stem = f"sdk-{PROFILE}-{REVISION}"
        self.manifest = self.root / f"{stem}.json"
        archive = self.root / f"{stem}.nar.zst"
        with archive.open("wb") as output:
            subprocess.run(
                ["zstd", "--quiet", "--compress", "--stdout"],
                input=b"compressed store export",
                stdout=output,
                check=True,
            )
        self.fields = {
            "schemaVersion": 1,
            "repositoryCommit": REVISION,
            "profile": PROFILE,
            "sdkAttribute": f"{PROFILE}.sdk",
            "sdkPath": SDK,
            "runtimeAssetsPath": RUNTIME,
            "closureArchive": archive.name,
            "closureSha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
            "closureStorePathCount": 2,
        }

    def invoke(self, *command):
        self.manifest.write_text(json.dumps(self.fields), encoding="utf-8")
        return subprocess.run(
            [
                sys.executable,
                str(SCRIPT.resolve()),
                "--nix-dist",
                str(self.distribution),
                "--nix-root",
                str(self.nix_root),
                "--manifest",
                str(self.manifest),
                "--revision",
                REVISION,
                "--",
                *command,
            ],
            cwd=self.root,
            capture_output=True,
            text=True,
            timeout=20,
            check=False,
        )

    def test_command_runs_with_imported_executables_and_preserves_status(self):
        host_nix_existed = os.path.lexists("/nix")
        command = (
            "/bin/bash",
            "-eu",
            "-c",
            '[[ $PWD == "$1" && $FEX_WASM64_SDK_ROOT == "$2" && '
            '$FEX_WASM64_RUNTIME_ASSETS == "$3" && $CCACHE_DIR == /nix/cache/ccache ]]; '
            'mkdir -p "$CCACHE_DIR"; '
            '"$FEX_WASM64_SDK_ROOT/bin/wasm-linux-dlopen-cc" "$4"; '
            '"$FEX_WASM64_RUNTIME_ASSETS/node" "$4"; exit 37',
            "sdk-check",
            str(self.root),
            SDK,
            RUNTIME,
            "an argument with spaces",
        )
        for _ in range(2):
            result = self.invoke(*command)
            self.assertEqual(result.returncode, 37, result.stderr)
            self.assertEqual(
                result.stdout.splitlines(),
                ["SDK an argument with spaces", "runtime an argument with spaces"],
            )
        self.assertEqual(os.path.lexists("/nix"), host_nix_existed)
        self.assertTrue((self.nix_root / "var/nix/mock-db").is_file())
        self.assertTrue((self.nix_root / "cache/ccache").is_dir())

    def test_rejects_mismatched_export_before_changing_private_store(self):
        for changes, message in (
            ({"repositoryCommit": "4" * 40}, "revision does not match"),
            ({"profile": "dynamic-wasm64"}, "expected SDK export profile"),
            ({"sdkPath": f"{SDK}/bin"}, "sdkPath is not"),
            ({"runtimeAssetsPath": None}, "runtimeAssetsPath is not"),
            ({"closureArchive": "../unrelated.nar.zst"}, "filenames do not match"),
            ({"closureSha256": "0" * 64}, "archive SHA256 mismatch"),
        ):
            with self.subTest(changes=changes):
                valid = self.fields
                self.fields = valid | changes
                try:
                    result = self.invoke("/bin/false")
                finally:
                    self.fields = valid
                self.assertEqual(result.returncode, 2)
                self.assertIn(message, result.stderr)
                self.assertEqual(list(self.nix_root.iterdir()), [])

    def test_rejects_symlink_manifest_and_symlink_nix_root_and_empty_archive(self):
        manifest_link = self.root / f"sdk-{PROFILE}-{REVISION}-link.json"
        self.manifest.write_text(json.dumps(self.fields), encoding="utf-8")
        manifest_link.symlink_to(self.manifest)
        res_link = subprocess.run(
            [
                sys.executable,
                str(SCRIPT.resolve()),
                "--nix-dist",
                str(self.distribution),
                "--nix-root",
                str(self.nix_root),
                "--manifest",
                str(manifest_link),
                "--revision",
                REVISION,
                "--",
                "/bin/true",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(res_link.returncode, 2)
        self.assertIn("must not be a symlink", res_link.stderr)

        root_link = self.root / "nix-root-link"
        root_link.symlink_to(self.nix_root)
        res_root_link = subprocess.run(
            [
                sys.executable,
                str(SCRIPT.resolve()),
                "--nix-dist",
                str(self.distribution),
                "--nix-root",
                str(root_link),
                "--manifest",
                str(self.manifest),
                "--revision",
                REVISION,
                "--",
                "/bin/true",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(res_root_link.returncode, 2)
        self.assertIn("must not be a symlink", res_root_link.stderr)

        archive = self.root / f"sdk-{PROFILE}-{REVISION}.nar.zst"
        archive.write_bytes(b"")
        self.fields["closureSha256"] = hashlib.sha256(b"").hexdigest()
        res_empty = self.invoke("/bin/true")
        self.assertEqual(res_empty.returncode, 2)
        self.assertIn("nonempty regular sibling file", res_empty.stderr)

    def test_rejects_invalid_schema2_tooling_metadata(self):
        stem2 = f"sdk-{PROFILE}-{REVISION}-tooling"
        manifest2 = self.root / f"{stem2}.json"
        archive2 = self.root / f"{stem2}.nar.zst"
        archive2.write_bytes(b"mock-zst")
        fields2 = {
            **self.fields,
            "schemaVersion": 2,
            "closureArchive": archive2.name,
            "closureSha256": hashlib.sha256(b"mock-zst").hexdigest(),
            "closureStorePathCount": 3,
            "tooling": {
                "storePath": f"/nix/store/{'3' * 32}-llvm-toolchain-development-19.1",
                "sourceRevision": "not-a-git-commit",
            },
        }
        manifest2.write_text(json.dumps(fields2), encoding="utf-8")
        res = subprocess.run(
            [
                sys.executable,
                str(SCRIPT.resolve()),
                "--nix-dist",
                str(self.distribution),
                "--nix-root",
                str(self.nix_root),
                "--manifest",
                str(manifest2),
                "--revision",
                REVISION,
                "--",
                "/bin/true",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(res.returncode, 2)
        self.assertIn("tooling.sourceRevision", res.stderr)


class ReplayLinuxBundleValidationTest(unittest.TestCase):
    def test_rejects_invalid_args_and_non_store_runtime_assets(self):
        with tempfile.TemporaryDirectory(prefix="fex-replay-test-", dir="/tmp") as td:
            root = Path(td)
            runtime_dir = root / "not-a-nix-store-runtime"
            runtime_dir.mkdir()
            manifest = root / "bundle.json"
            manifest.write_text("{}", encoding="utf-8")

            for extra_args, expected_err in (
                (["--cpus", "0"], "positive decimal integer"),
                (["--timeout-seconds", "86401"], "1 through 86400"),
                ([], "public wasm64 runtime-assets output"),
            ):
                with self.subTest(extra_args=extra_args):
                    res = subprocess.run(
                        [
                            sys.executable,
                            str(REPLAY_SCRIPT.resolve()),
                            "--runtime-assets",
                            str(runtime_dir),
                            "--bundle-manifest",
                            str(manifest),
                            *extra_args,
                        ],
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    self.assertEqual(res.returncode, 2)
                    self.assertIn(expected_err, res.stderr)


if __name__ == "__main__":
    unittest.main()
