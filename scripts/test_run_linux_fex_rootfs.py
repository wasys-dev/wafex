# SPDX-License-Identifier: MIT
import errno
import importlib.util
import os
import re
import shutil
import stat
import subprocess
import tempfile
import unittest


SCRIPT = os.path.join(os.path.dirname(__file__), "rootfs_paths.py")
SPEC = importlib.util.spec_from_file_location("rootfs_paths", SCRIPT)
ROOTFS_PATHS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ROOTFS_PATHS)


class RootedGuestPathsTest(unittest.TestCase):
    def test_symlinks_stay_in_guest_root_for_reads_and_staging_writes(self):
        with tempfile.TemporaryDirectory(prefix="fex-rootfs-paths-") as temp:
            source = os.path.join(temp, "source")
            staging = os.path.join(temp, "staging")
            os.makedirs(os.path.join(source, "usr", "lib"))
            os.makedirs(os.path.join(source, "opt", "real", "bin"))
            os.makedirs(os.path.join(source, "opt", "links"))

            interpreter = os.path.join(source, "usr", "lib", "ld-linux.so")
            with open(interpreter, "wb") as output:
                output.write(b"guest interpreter")
            os.chmod(interpreter, 0o750)
            with open(
                os.path.join(source, "opt", "real", "bin", "tool"), "wb"
            ) as output:
                output.write(b"relative target")

            os.symlink("/usr/lib", os.path.join(source, "lib"))
            os.symlink("../real", os.path.join(source, "opt", "links", "alias"))
            os.symlink(
                "../real/", os.path.join(source, "opt", "links", "directory-alias")
            )
            os.symlink("../../../../usr/lib", os.path.join(source, "clamped"))
            os.symlink("cycle-b", os.path.join(source, "cycle-a"))
            os.symlink("cycle-a", os.path.join(source, "cycle-b"))

            host_fex = os.path.join(temp, "host-fex-sentinel")
            host_init = os.path.join(temp, "host-init-sentinel")
            for host_path, contents in (
                (host_fex, b"host FEX sentinel"),
                (host_init, b"host init sentinel"),
            ):
                with open(host_path, "wb") as output:
                    output.write(contents)
            os.symlink(host_fex, os.path.join(source, "FEX"))
            os.symlink(host_init, os.path.join(source, "init"))

            resolved_interpreter = ROOTFS_PATHS.resolve_guest_path(
                source, "/lib/ld-linux.so", kind="file"
            )
            self.assertEqual(
                resolved_interpreter, os.path.join(source, "usr", "lib", "ld-linux.so")
            )
            self.assertEqual(
                ROOTFS_PATHS.resolve_guest_path(
                    source, "/opt/links/alias/bin/tool", kind="file"
                ),
                os.path.join(source, "opt", "real", "bin", "tool"),
            )
            self.assertEqual(
                ROOTFS_PATHS.resolve_guest_path(
                    source, "/opt/links/directory-alias/bin/tool", kind="file"
                ),
                os.path.join(source, "opt", "real", "bin", "tool"),
            )
            self.assertEqual(
                ROOTFS_PATHS.resolve_guest_path(
                    source, "/clamped/ld-linux.so", kind="file"
                ),
                resolved_interpreter,
            )
            with self.assertRaises(OSError) as loop_error:
                ROOTFS_PATHS.resolve_guest_path(source, "/cycle-a", kind="file")
            self.assertEqual(loop_error.exception.errno, errno.ELOOP)

            shutil.copytree(source, staging, symlinks=True, copy_function=shutil.copy2)
            ROOTFS_PATHS.ensure_guest_directory(
                staging, "/lib/fex-emu/AppConfig", 0o755
            )

            staged_appconfig = os.path.join(
                staging, "usr", "lib", "fex-emu", "AppConfig"
            )
            self.assertTrue(os.path.isdir(staged_appconfig))
            self.assertEqual(os.readlink(os.path.join(staging, "lib")), "/usr/lib")

            artifact = os.path.join(temp, "FEX")
            with open(artifact, "wb") as output:
                output.write(b"staged replacement")
            installed = ROOTFS_PATHS.install_guest_file(
                staging, "/FEX", artifact, 0o755
            )
            self.assertEqual(installed, os.path.join(staging, "FEX"))
            self.assertFalse(os.path.islink(installed))
            with open(installed, "rb") as installed_file:
                self.assertEqual(installed_file.read(), b"staged replacement")
            init_artifact = os.path.join(temp, "init")
            with open(init_artifact, "wb") as output:
                output.write(b"staged init")
            init_installed = ROOTFS_PATHS.install_guest_file(
                staging, "/init", init_artifact, 0o755
            )
            with open(init_installed, "rb") as installed_file:
                self.assertEqual(installed_file.read(), b"staged init")
            with open(host_fex, "rb") as host_file:
                self.assertEqual(host_file.read(), b"host FEX sentinel")
            with open(host_init, "rb") as host_file:
                self.assertEqual(host_file.read(), b"host init sentinel")

            self.assertEqual(os.readlink(os.path.join(source, "lib")), "/usr/lib")
            self.assertEqual(os.readlink(os.path.join(source, "FEX")), host_fex)
            self.assertEqual(os.readlink(os.path.join(source, "init")), host_init)
            self.assertFalse(
                os.path.lexists(os.path.join(source, "usr", "lib", "fex-emu"))
            )
            source_stat = os.stat(interpreter)
            self.assertEqual(stat.S_IMODE(source_stat.st_mode), 0o750)
            with open(interpreter, "rb") as source_file:
                self.assertEqual(source_file.read(), b"guest interpreter")

    def test_runner_stages_dynamic_interpreter_and_artifacts_through_guest_links(self):
        with tempfile.TemporaryDirectory(prefix="fex-rootfs-runner-") as temp:
            sdk_root = os.path.join(temp, "sdk")
            runtime_assets = os.path.join(temp, "runtime")
            fex_build = os.path.join(temp, "fex-build")
            fex_source = os.path.join(temp, "fex-source")
            guest_rootfs = os.path.join(temp, "guest-rootfs")
            external_work_root = tempfile.mkdtemp(
                prefix=".run-linux-fex-work-", dir=os.path.dirname(__file__)
            )
            self.addCleanup(shutil.rmtree, external_work_root)
            work_dir = os.path.join(external_work_root, "work")
            external_work_dir = os.path.join(external_work_root, "work")
            kernel_js = os.path.join(temp, "kernel.js")
            os.makedirs(os.path.join(sdk_root, "bin"))
            os.makedirs(os.path.join(runtime_assets, "runner"))
            os.makedirs(os.path.join(fex_build, "Bin"))
            os.makedirs(os.path.join(fex_build, "FEXCore", "Source"))
            os.makedirs(os.path.join(fex_source, "Data", "AppConfig"))
            os.makedirs(os.path.join(guest_rootfs, "usr", "lib"))

            def write_file(path, contents, executable=False):
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "wb") as output:
                    output.write(contents)
                if executable:
                    os.chmod(path, 0o755)

            write_file(
                os.path.join(sdk_root, "bin", "wasm-linux-dlopen-cc"),
                b"#!/bin/sh\nset -eu\nout=\n"
                b'printf "%s\\n" "$@" >"${MOCK_FEX_COMPILER_ARGS:-/dev/null}"\n'
                b'while [ $# -gt 0 ]; do\n  if [ "$1" = -o ]; then out=$2; shift 2; else shift; fi\ndone\n[ -n "$out" ]\nprintf \'%s\\n\' \'mock launcher\' >"$out"\nchmod 755 "$out"\n'
                b'if [ "${MOCK_FEX_COMPILER_NOISE:-0}" = 1 ]; then echo mock compiler diagnostic; fi\n',
                executable=True,
            )
            write_file(
                os.path.join(runtime_assets, "node"),
                b'#!/bin/sh\nprintf "mock-runner: %s\\n" "$@"\nexit "${MOCK_FEX_RUNNER_STATUS:-0}"\n',
                executable=True,
            )
            write_file(
                os.path.join(runtime_assets, "cpio"),
                b'#!/bin/sh\ncat >/dev/null\nif [ "${MOCK_FEX_EMPTY_CPIO:-0}" = 0 ]; then printf mock-cpio; fi\n',
                executable=True,
            )
            for name in ("run-test.js", "protocol.js", "shutdown.js"):
                write_file(os.path.join(runtime_assets, "runner", name), b"// mock\n")
            write_file(kernel_js, b"// mock kernel\n")

            fex_binary = os.path.join(fex_build, "Bin", "FEX")
            fex_server = os.path.join(fex_build, "Bin", "FEXServer")
            core_library = os.path.join(fex_build, "FEXCore", "Source", "libFEXCore.so")
            write_file(fex_binary, b"mock FEX", executable=True)
            write_file(fex_server, b"mock FEXServer", executable=True)
            write_file(core_library, b"mock core")
            write_file(os.path.join(fex_source, "Data", "ThunksDB.json"), b"{}")
            write_file(
                os.path.join(fex_source, "Data", "AppConfig", "client.json"), b"{}"
            )
            write_file(
                os.path.join(fex_source, "Data", "AppConfig", "steamwebhelper.json"),
                b"{}",
            )
            write_file(
                os.path.join(fex_build, "CMakeCache.txt"),
                (
                    f"FEX_WASM64_SDK_ROOT:PATH={sdk_root}\n"
                    "CMAKE_INSTALL_PREFIX:PATH=/lib/fex-stage\n"
                    f"FEX_SOURCE_DIR:PATH={fex_source}\n"
                ).encode(),
            )

            dynamic_source = os.path.join(temp, "dynamic.c")
            dynamic_elf = os.path.join(temp, "dynamic.elf")
            write_file(dynamic_source, b"int main(void) { return 0; }\n")
            subprocess.run(["cc", dynamic_source, "-o", dynamic_elf], check=True)
            program_headers = subprocess.check_output(
                ["readelf", "-l", dynamic_elf], text=True
            )
            interpreter_match = re.search(
                r"Requesting program interpreter: ([^]]+)", program_headers
            )
            self.assertIsNotNone(interpreter_match)
            interpreter = interpreter_match.group(1)
            self.assertTrue(interpreter.startswith(("/lib/", "/lib64/")), interpreter)
            interpreter_relative = interpreter.split("/", 2)[2]
            loader_destination = os.path.join(
                guest_rootfs, "usr", "lib", interpreter_relative
            )
            os.makedirs(os.path.dirname(loader_destination), exist_ok=True)
            shutil.copy2(os.path.realpath(interpreter), loader_destination)
            hardlink_source = os.path.join(
                guest_rootfs, "usr", "lib", "hardlink-source"
            )
            hardlink_alias = os.path.join(
                guest_rootfs, "usr", "lib", "hardlink-alias"
            )
            write_file(hardlink_source, b"hardlink content")
            os.link(hardlink_source, hardlink_alias)

            os.symlink("/usr/lib", os.path.join(guest_rootfs, "lib"))
            os.symlink("/lib", os.path.join(guest_rootfs, "lib64"))
            host_fex = os.path.join(temp, "host-fex")
            host_init = os.path.join(temp, "host-init")
            host_arguments = os.path.join(temp, "host-arguments")
            write_file(host_fex, b"host FEX sentinel")
            write_file(host_init, b"host init sentinel")
            write_file(host_arguments, b"host arguments sentinel")
            os.symlink(host_fex, os.path.join(guest_rootfs, "FEX"))
            os.symlink(host_init, os.path.join(guest_rootfs, "init"))
            os.symlink(
                host_arguments, os.path.join(guest_rootfs, ".fex-test-arguments")
            )

            disk_image = os.path.join(temp, "input disk.img")
            disk_bytes = b"disk fixture".ljust(512, b"\0")
            write_file(disk_image, disk_bytes)
            runner_path = os.path.join(runtime_assets, "runner", "run-test.js")

            def mock_runner_args(result):
                prefix = "mock-runner: "
                return [
                    line[len(prefix) :]
                    for line in result.stdout.splitlines()
                    if line.startswith(prefix)
                ]

            run_script = os.path.join(os.path.dirname(__file__), "run-linux-fex.sh")
            env = {
                **os.environ,
                "MOCK_FEX_RUNNER_STATUS": "0",
                "MOCK_FEX_COMPILER_NOISE": "0",
                "MOCK_FEX_EMPTY_CPIO": "0",
            }
            runner_args = [
                run_script,
                "--sdk-root",
                sdk_root,
                "--runtime-assets",
                runtime_assets,
                "--kernel-js",
                kernel_js,
                "--fex-build",
                fex_build,
                "--work-dir",
                work_dir,
                "--guest-elf",
                dynamic_elf,
                "--guest-rootfs",
                guest_rootfs,
                "--guest-arg",
                "",
                "--guest-arg",
                "two words",
                "--guest-arg",
                "line one\nline two",
                "--timeout-seconds",
                "5",
            ]
            work_dir_arg = runner_args.index("--work-dir") + 1
            result = subprocess.run(
                [*runner_args, "--cpus", "0002", "--disk-image", disk_image],
                text=True,
                capture_output=True,
                env=env,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(
                mock_runner_args(result),
                [
                    runner_path,
                    "--cpus",
                    "0002",
                    "--snapshot-first-disk",
                    kernel_js,
                    os.path.realpath(os.path.join(work_dir, "initramfs.cpio")),
                    disk_image,
                ],
            )

            staged_root = os.path.join(work_dir, "rootfs")
            self.assertEqual(os.readlink(os.path.join(staged_root, "lib")), "/usr/lib")
            self.assertEqual(os.readlink(os.path.join(staged_root, "lib64")), "/lib")
            self.assertTrue(
                os.path.isfile(
                    os.path.join(staged_root, "usr", "lib", "ld-linux-x86-64.so.2")
                )
                or os.path.isfile(
                    os.path.join(staged_root, "usr", "lib", interpreter_relative)
                )
            )
            staged_hardlink_source = os.path.join(
                staged_root, "usr", "lib", "hardlink-source"
            )
            staged_hardlink_alias = os.path.join(
                staged_root, "usr", "lib", "hardlink-alias"
            )
            self.assertEqual(
                os.stat(staged_hardlink_source).st_ino,
                os.stat(staged_hardlink_alias).st_ino,
            )
            self.assertEqual(
                os.stat(hardlink_source).st_ino, os.stat(hardlink_alias).st_ino
            )
            self.assertFalse(os.path.islink(os.path.join(staged_root, "init")))
            self.assertFalse(os.path.islink(os.path.join(staged_root, "FEX")))
            self.assertFalse(os.path.islink(os.path.join(staged_root, "FEXServer")))
            with open(
                os.path.join(staged_root, ".fex-test-arguments"), "rb"
            ) as argument_file:
                self.assertEqual(
                    argument_file.read(), b"\0two words\0line one\nline two\0"
                )
            with open(
                os.path.join(
                    staged_root, "usr", "lib", "fex-stage", "lib", "libFEXCore.so"
                ),
                "rb",
            ) as core:
                self.assertEqual(core.read(), b"mock core")
            self.assertTrue(
                os.path.isfile(
                    os.path.join(
                        staged_root,
                        "usr",
                        "lib",
                        "fex-stage",
                        "share",
                        "fex-emu",
                        "ThunksDB.json",
                    )
                )
            )
            self.assertEqual(os.readlink(os.path.join(guest_rootfs, "FEX")), host_fex)
            self.assertEqual(os.readlink(os.path.join(guest_rootfs, "init")), host_init)
            self.assertEqual(
                os.readlink(os.path.join(guest_rootfs, ".fex-test-arguments")),
                host_arguments,
            )
            with open(host_fex, "rb") as host_file:
                self.assertEqual(host_file.read(), b"host FEX sentinel")
            with open(host_init, "rb") as host_file:
                self.assertEqual(host_file.read(), b"host init sentinel")
            with open(host_arguments, "rb") as host_file:
                self.assertEqual(host_file.read(), b"host arguments sentinel")

            static_args = [
                run_script,
                "--sdk-root",
                sdk_root,
                "--runtime-assets",
                runtime_assets,
                "--kernel-js",
                kernel_js,
                "--fex-build",
                fex_build,
                "--work-dir",
                os.path.join(temp, "static-work"),
                "--timeout-seconds",
                "5",
            ]
            static_result = subprocess.run(
                static_args,
                text=True,
                capture_output=True,
                env=env,
            )
            self.assertEqual(
                static_result.returncode, 0, static_result.stdout + static_result.stderr
            )
            static_work = os.path.join(temp, "static-work")
            self.assertEqual(
                mock_runner_args(static_result),
                [
                    runner_path,
                    "--cpus",
                    "1",
                    kernel_js,
                    os.path.join(static_work, "initramfs.cpio"),
                ],
            )
            static_root = os.path.join(static_work, "rootfs")
            self.assertTrue(os.path.isfile(os.path.join(static_root, "init")))
            static_guest = os.path.join(static_root, "x86-write-exit.elf")
            self.assertTrue(os.path.isfile(static_guest))
            self.assertFalse(
                os.path.lexists(os.path.join(static_root, ".fex-test-program"))
            )

            for mode, base_args, source in (
                ((), [*static_args, "--guest-elf", static_guest], static_guest),
                (("--binfmt-misc",), runner_args, dynamic_elf),
            ):
                with self.subTest(named_launcher=mode):
                    named_work = os.path.join(temp, f"named-work-{bool(mode)}")
                    compiler_args = os.path.join(named_work, "compiler-args")
                    named_args = list(base_args)
                    named_args[work_dir_arg] = named_work
                    named_result = subprocess.run(
                        [
                            *named_args,
                            "--prepare-only",
                            "--guest-name",
                            "busybox",
                            *mode,
                        ],
                        text=True,
                        capture_output=True,
                        env={**env, "MOCK_FEX_COMPILER_ARGS": compiler_args},
                    )
                    self.assertEqual(named_result.returncode, 0, named_result.stderr)
                    named_root = os.path.join(named_work, "rootfs")
                    named_guest = os.path.join(
                        named_root, ".fex-test-program", "busybox"
                    )
                    with (
                        open(named_guest, "rb") as staged,
                        open(source, "rb") as original,
                    ):
                        self.assertEqual(staged.read(), original.read())
                    self.assertEqual(stat.S_IMODE(os.stat(named_guest).st_mode), 0o755)
                    self.assertFalse(
                        os.path.lexists(os.path.join(named_root, "x86-write-exit.elf"))
                    )
                    with open(compiler_args) as arguments:
                        self.assertIn(
                            '-DFEX_TEST_GUEST_PATH="/.fex-test-program/busybox"',
                            arguments.read().splitlines(),
                        )

            for name in (
                "",
                ".",
                "..",
                "../busybox",
                "a/b",
                'a"b',
                "a b",
                "é",
                "a" * 256,
            ):
                with self.subTest(invalid_guest_name=name):
                    invalid = subprocess.run(
                        [run_script, "--guest-elf", dynamic_elf, "--guest-name", name],
                        text=True,
                        capture_output=True,
                        env=env,
                    )
                    self.assertEqual(invalid.returncode, 2)
                    self.assertIn(
                        "--guest-name requires a safe ASCII basename", invalid.stderr
                    )

            missing_elf = subprocess.run(
                [run_script, "--guest-name", "busybox"],
                text=True,
                capture_output=True,
                env=env,
            )
            self.assertEqual(missing_elf.returncode, 2)
            self.assertIn("--guest-name requires --guest-elf", missing_elf.stderr)

            reserved = os.path.join(guest_rootfs, ".fex-test-program")
            os.symlink("/", reserved)
            try:
                collision_args = list(runner_args)
                collision_args[work_dir_arg] = os.path.join(temp, "collision-work")
                collision = subprocess.run(
                    [*collision_args, "--prepare-only", "--guest-name", "init"],
                    text=True,
                    capture_output=True,
                    env=env,
                )
                self.assertEqual(collision.returncode, 2)
                self.assertIn(
                    "cannot create private guest program directory", collision.stderr
                )
                self.assertEqual(os.readlink(reserved), "/")
            finally:
                os.unlink(reserved)

            writable_work = os.path.join(temp, "writable-work")
            writable_args = list(static_args)
            writable_args[work_dir_arg] = writable_work
            writable_result = subprocess.run(
                [*writable_args, "--cpus", "4294967295", "--data-ext4", disk_image],
                text=True,
                capture_output=True,
                env={**env, "MOCK_FEX_RUNNER_STATUS": "37"},
            )
            writable_disk = os.path.join(writable_work, "data-ext4.img")
            self.assertEqual(writable_result.returncode, 37, writable_result.stderr)
            self.assertEqual(
                mock_runner_args(writable_result),
                [
                    runner_path,
                    "--cpus",
                    "4294967295",
                    kernel_js,
                    os.path.join(writable_work, "initramfs.cpio"),
                    writable_disk,
                ],
            )
            self.assertFalse(os.path.samefile(writable_disk, disk_image))
            with open(writable_disk, "rb") as disk:
                self.assertEqual(disk.read(), disk_bytes)
            with open(disk_image, "rb") as disk:
                self.assertEqual(disk.read(), disk_bytes)

            prepare_args = [
                *static_args,
                "--prepare-only",
                "--expected-exit",
                "007",
                "--guest-arg",
                "prepared argument",
            ]
            for mode in (None, "--disk-image", "--data-ext4"):
                with self.subTest(prepare_disk=mode):
                    prepared_work = os.path.join(temp, f"prepared {mode or 'no disk'}")
                    prepare_args[work_dir_arg] = prepared_work
                    prepared = subprocess.run(
                        [*prepare_args, *([mode, disk_image] if mode else [])],
                        text=True,
                        capture_output=True,
                        env={
                            **env,
                            "MOCK_FEX_RUNNER_STATUS": "37",
                            "MOCK_FEX_COMPILER_NOISE": "1",
                        },
                    )
                    self.assertEqual(prepared.returncode, 0, prepared.stderr)
                    self.assertIn("mock compiler diagnostic", prepared.stderr)
                    self.assertNotIn("mock-runner:", prepared.stderr)
                    archive = os.path.join(prepared_work, "initramfs.cpio")
                    output_paths = [archive]
                    if mode == "--data-ext4":
                        prepared_disk = os.path.join(prepared_work, "data-ext4.img")
                        self.assertFalse(os.path.samefile(prepared_disk, disk_image))
                        with open(prepared_disk, "rb") as disk:
                            self.assertEqual(disk.read(), disk_bytes)
                        output_paths.append(prepared_disk)
                    elif mode == "--disk-image":
                        output_paths.append(disk_image)
                    self.assertEqual(prepared.stdout.splitlines(), output_paths)
                    with open(archive, "rb") as cpio:
                        self.assertEqual(cpio.read(), b"mock-cpio")
                    prepared_root = os.path.join(prepared_work, "rootfs")
                    self.assertTrue(os.path.isfile(os.path.join(prepared_root, "FEX")))
                    self.assertEqual(
                        os.path.exists(
                            os.path.join(prepared_root, ".fex-test-data-ext4")
                        ),
                        mode == "--data-ext4",
                    )
                    with open(
                        os.path.join(prepared_root, ".fex-test-expected-exit")
                    ) as marker:
                        self.assertEqual(marker.read(), "7\n")
                    with open(
                        os.path.join(prepared_root, ".fex-test-arguments"), "rb"
                    ) as marker:
                        self.assertEqual(marker.read(), b"prepared argument\0")

            prepare_args[work_dir_arg] = os.path.join(temp, "prepared empty archive")
            empty = subprocess.run(
                prepare_args,
                text=True,
                capture_output=True,
                env={**env, "MOCK_FEX_EMPTY_CPIO": "1"},
            )
            self.assertEqual(empty.returncode, 2)
            self.assertIn("assembled initramfs is empty", empty.stderr)
            self.assertEqual(empty.stdout, "")
            self.assertNotIn("mock-runner:", empty.stderr)

            bad_work = os.path.join(temp, "invalid-cpus-work")
            invalid_args = list(static_args)
            invalid_args[work_dir_arg] = bad_work
            for invalid in (
                "",
                "0",
                "-2",
                "1.5",
                "0x2",
                "4294967296",
                "18446744073709551618",
            ):
                with self.subTest(cpus=invalid):
                    invalid_result = subprocess.run(
                        [*invalid_args, "--cpus", invalid],
                        text=True,
                        capture_output=True,
                        env=env,
                    )
                    self.assertEqual(invalid_result.returncode, 2)
                    self.assertIn(
                        "--cpus must be a decimal integer", invalid_result.stderr
                    )
                    self.assertEqual(mock_runner_args(invalid_result), [])
                    self.assertFalse(os.path.exists(bad_work))

            alias_to_nonempty = os.path.join(temp, "nonempty-work-alias")
            os.symlink(work_dir, alias_to_nonempty)
            alias_args = list(runner_args)
            alias_args[work_dir_arg] = alias_to_nonempty
            alias_result = subprocess.run(alias_args, text=True, capture_output=True)
            self.assertEqual(alias_result.returncode, 2)
            self.assertIn("work directory must be empty", alias_result.stderr)

            relative_args = list(runner_args)
            relative_args[work_dir_arg] = "relative-work"
            relative_result = subprocess.run(
                relative_args, text=True, capture_output=True
            )
            self.assertEqual(relative_result.returncode, 2)
            self.assertIn("work-dir must be an absolute path", relative_result.stderr)

            root_args = list(runner_args)
            root_args[work_dir_arg] = "/"
            root_result = subprocess.run(root_args, text=True, capture_output=True)
            self.assertEqual(root_result.returncode, 2)
            self.assertIn("work-dir must not be /", root_result.stderr)
            with open(
                os.path.join(static_root, ".fex-test-arguments"), "rb"
            ) as argument_file:
                self.assertEqual(argument_file.read(), b"")
            static_headers = subprocess.check_output(
                ["readelf", "-h", os.path.join(static_root, "x86-write-exit.elf")],
                text=True,
            )
            self.assertRegex(static_headers, r"Type:\s+DYN")
            self.assertNotIn(
                "INTERP",
                subprocess.check_output(
                    ["readelf", "-l", os.path.join(static_root, "x86-write-exit.elf")],
                    text=True,
                ),
            )


if __name__ == "__main__":
    unittest.main()
