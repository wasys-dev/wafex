#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Out-of-tree wasm64 L2 wineserver SDK probe and cross-build driver."""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import urllib.request


REPO_ROOT = Path(__file__).resolve().parent.parent
WINE_VERSION = "9.0"
WINE_SOURCE_URL = f"https://dl.winehq.org/wine/source/{WINE_VERSION}/wine-{WINE_VERSION}.tar.xz"
REQUIRED_IPC_HEADERS = (
    "sys/epoll.h",
    "sys/eventfd.h",
    "sys/signalfd.h",
    "sys/socket.h",
)
PROBE_SOURCE = (
    "#include <sys/epoll.h>\n"
    "#include <sys/eventfd.h>\n"
    "#include <sys/signalfd.h>\n"
    "#include <sys/socket.h>\n"
    "#ifndef SCM_RIGHTS\n"
    "#error missing SCM_RIGHTS\n"
    "#endif\n"
)


def is_safe_out_of_tree_dir(path: Path) -> bool:
    resolved = path.resolve()
    swarm_tmp = (REPO_ROOT / ".swarm-tmp").resolve()
    if resolved == swarm_tmp or swarm_tmp in resolved.parents:
        return True
    if resolved != REPO_ROOT and REPO_ROOT not in resolved.parents:
        return True
    return False


def find_sdk_compiler(sdk_root: Path) -> Path | None:
    for rel in (
        "bin/wasm-linux-dlopen-cc",
        "usr/bin/wasm-linux-dlopen-cc",
        "wasm-linux-dlopen-cc",
    ):
        candidate = sdk_root / rel
        if candidate.is_file():
            return candidate
    return None


def find_sysroot_include_dirs(sdk_root: Path):
    candidates = [
        sdk_root / "include",
        sdk_root / "sysroot" / "usr" / "include",
        sdk_root / "usr" / "include",
        sdk_root / "wasm64-linux-musl" / "include",
    ]
    return [d for d in candidates if d.is_dir()]


def probe_sdk(sdk_root: Path):
    resolved_sdk = sdk_root.resolve(strict=True)
    compiler = find_sdk_compiler(resolved_sdk)
    include_dirs = find_sysroot_include_dirs(resolved_sdk)

    headers = {}
    scm_rights_found = False
    for hdr in REQUIRED_IPC_HEADERS:
        found_path = None
        for inc_dir in include_dirs:
            candidate = inc_dir / hdr
            if candidate.is_file():
                found_path = candidate
                if hdr == "sys/socket.h":
                    text = candidate.read_text(encoding="utf-8", errors="replace")
                    if "SCM_RIGHTS" in text:
                        scm_rights_found = True
                break
        headers[hdr] = str(found_path) if found_path else None

    all_headers_found = all(headers[h] is not None for h in REQUIRED_IPC_HEADERS)
    if (
        compiler is not None
        and (not all_headers_found or not scm_rights_found)
        and os.access(compiler, os.X_OK)
        and compiler.stat().st_size > 0
    ):
        proc = subprocess.run(
            [str(compiler), "-E", "-x", "c", "-"],
            input=PROBE_SOURCE,
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.returncode == 0:
            scm_rights_found = True
            seen_inc = {str(d) for d in include_dirs}
            marker_re = re.compile(r'^#\s+\d+\s+"([^"]+)"')
            for line in proc.stdout.splitlines():
                match = marker_re.match(line)
                if not match:
                    continue
                inc_path = match.group(1)
                for hdr in REQUIRED_IPC_HEADERS:
                    if headers[hdr] is None and (inc_path.endswith("/" + hdr) or inc_path == hdr):
                        headers[hdr] = inc_path
                        if inc_path.endswith("/" + hdr):
                            inc_root = inc_path[: -(len(hdr) + 1)]
                            if inc_root and inc_root not in seen_inc:
                                seen_inc.add(inc_root)
                                include_dirs.append(Path(inc_root))
            all_headers_found = all(headers[h] is not None for h in REQUIRED_IPC_HEADERS)

    ready = compiler is not None and all_headers_found and scm_rights_found
    return {
        "schemaVersion": 1,
        "sdkRoot": str(resolved_sdk),
        "compiler": str(compiler) if compiler else None,
        "compilerFound": compiler is not None,
        "includeDirs": [str(d) for d in include_dirs],
        "headers": headers,
        "allHeadersFound": all_headers_found,
        "scmRightsFound": scm_rights_found,
        "ready": ready,
    }


def create_patched_wasm64_configure(configure_script: Path, build_dir: Path) -> Path:
    text = configure_script.read_text(encoding="utf-8", errors="replace")
    # Turn -mabi=ms fatal as_fn_error checks into warnings for pure-POSIX wasm64 server builds.
    lines = text.splitlines(keepends=True)
    patched_lines = []
    in_mabi_ms_window = 0
    for line in lines:
        if "mabi=ms" in line:
            in_mabi_ms_window = 12
        if in_mabi_ms_window > 0:
            if "as_fn_error" in line:
                line = re.sub(
                    r"as_fn_error[^\n;]*",
                    'printf "%s\\n" "WARNING: ignoring -mabi=ms for wasm64 server"',
                    line,
                )
                in_mabi_ms_window = 0
            else:
                in_mabi_ms_window -= 1
        patched_lines.append(line)

    patched_path = build_dir / "configure-wasm64"
    patched_path.write_text("".join(patched_lines), encoding="utf-8")
    patched_path.chmod(0o755)
    return patched_path


def prepare_wasm64_server_overlay(wine_src: Path, build_dir: Path, wasm_server_dir: Path) -> Path:
    compat_header = build_dir / "wasm64-server-compat.h"
    compat_header.write_text(
        "#ifndef FEX_WASM64_SERVER_COMPAT_H\n"
        "#define FEX_WASM64_SERVER_COMPAT_H\n"
        "#include <errno.h>\n"
        "#include <stddef.h>\n"
        "#include <sys/types.h>\n"
        "#include <sys/stat.h>\n"
        "#ifdef __wasm__\n"
        "#ifdef __x86_64__\n"
        "#define FEX_WASM64_RESTORE_X86_64 1\n"
        "#undef __x86_64__\n"
        "#endif\n"
        "#include <sys/epoll.h>\n"
        "#ifdef FEX_WASM64_RESTORE_X86_64\n"
        "#define __x86_64__ 1\n"
        "#undef FEX_WASM64_RESTORE_X86_64\n"
        "#endif\n"
        "#include <sys/socket.h>\n"
        "#include <sys/un.h>\n"
        "#include <sys/resource.h>\n"
        "#include <sys/poll.h>\n"
        "#include <sys/statfs.h>\n"
        "#include <sys/time.h>\n"
        "#include <sys/uio.h>\n"
        "#include <signal.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n"
        "#include <sys/mman.h>\n"
        "#include <fcntl.h>\n"
        "#include <time.h>\n"
        "#include <unistd.h>\n"
        "_Static_assert(sizeof(dev_t) >= 4, \"dev_t width for Wine server-<dev>-<ino>\");\n"
        "_Static_assert(sizeof(ino_t) >= 4, \"ino_t width for Wine server-<dev>-<ino>\");\n"
        "_Static_assert(sizeof(off_t) == 8, \"wasm64 off_t must be 64-bit\");\n"
        "_Static_assert(sizeof(struct epoll_event) == 16, \"wasm64 kernel struct epoll_event must be 16 bytes (unpacked)\");\n"
        "_Static_assert(offsetof(struct epoll_event, data) == 8, \"wasm64 kernel struct epoll_event.data must be at offset 8\");\n"
        "_Static_assert(sizeof(struct msghdr) == 56, \"wasm64 LP64 struct msghdr size\");\n"
        "_Static_assert(sizeof(struct cmsghdr) == 16, \"wasm64 LP64 struct cmsghdr size\");\n"
        "_Static_assert(CMSG_LEN(sizeof(int)) == 20, \"SCM_RIGHTS CMSG_LEN(int) must be 20\");\n"
        "_Static_assert(CMSG_SPACE(sizeof(int)) == 24, \"SCM_RIGHTS CMSG_SPACE(int) must be 24\");\n"
        "_Static_assert(sizeof(struct sockaddr_un) == 110, \"wasm64 struct sockaddr_un size\");\n"
        "_Static_assert(offsetof(struct sockaddr_un, sun_path) == 2, \"wasm64 struct sockaddr_un.sun_path offset\");\n"
        "_Static_assert(sizeof(struct ucred) == 12, \"wasm64 struct ucred size\");\n"
        "_Static_assert(sizeof(struct rlimit) == 16, \"wasm64 struct rlimit size\");\n"
        "_Static_assert(sizeof(struct flock) == 32, \"wasm64 struct flock size\");\n"
        "_Static_assert(offsetof(struct flock, l_start) == 8 && offsetof(struct flock, l_len) == 16 && offsetof(struct flock, l_pid) == 24, \"wasm64 struct flock layout\");\n"
        "_Static_assert(sizeof(struct timespec) == 16 && offsetof(struct timespec, tv_nsec) == 8, \"wasm64 struct timespec layout\");\n"
        "#ifndef CLOCK_MONOTONIC\n"
        "#error \"wasm64 sysroot must define CLOCK_MONOTONIC\"\n"
        "#endif\n"
        "#ifndef CLOCK_MONOTONIC_RAW\n"
        "#error \"wasm64 sysroot must define CLOCK_MONOTONIC_RAW\"\n"
        "#endif\n"
        "_Static_assert(sizeof(struct pollfd) == 8 && offsetof(struct pollfd, events) == 4 && offsetof(struct pollfd, revents) == 6, \"wasm64 struct pollfd layout\");\n"
        "_Static_assert(sizeof(struct iovec) == 16 && offsetof(struct iovec, iov_len) == 8, \"wasm64 struct iovec layout\");\n"
        "_Static_assert(sizeof(struct timeval) == 16 && offsetof(struct timeval, tv_usec) == 8, \"wasm64 struct timeval layout\");\n"
        "_Static_assert(sizeof(struct stat) == 144, \"wasm64 struct stat size\");\n"
        "_Static_assert(offsetof(struct stat, st_dev) == 0 && offsetof(struct stat, st_ino) == 8, \"wasm64 struct stat st_dev/st_ino offsets\");\n"
        "_Static_assert(offsetof(struct stat, st_mode) == 16 && offsetof(struct stat, st_nlink) == 24, \"wasm64 struct stat st_mode/st_nlink offsets\");\n"
        "_Static_assert(offsetof(struct stat, st_size) == 56, \"wasm64 struct stat.st_size offset\");\n"
        "_Static_assert(sizeof(struct statfs) == 120, \"wasm64 struct statfs size\");\n"
        "_Static_assert(sizeof(sigset_t) == 128, \"wasm64 sigset_t size\");\n"
        "struct user {\n"
        "  unsigned long int u_debugreg[8];\n"
        "};\n"
        "static inline int fork(void) {\n"
        "  errno = ENOSYS;\n"
        "  return -1;\n"
        "}\n"
        "/* Windows x86_64 PEs use 4 KiB SectionAlignment; returning 64 KiB from sysconf(_SC_PAGESIZE)\n"
        " * forces IMAGE_FLAGS_ImageMappedFlat in server/mapping.c and c000007b in ntdll. */\n"
        "static inline long fex_wasm64_wineserver_sysconf(int name) {\n"
        "  if (name == _SC_PAGESIZE) return 4096L;\n"
        "  return sysconf(name);\n"
        "}\n"
        "#define sysconf(name) fex_wasm64_wineserver_sysconf(name)\n"
        "/* Under !MMU linux-wasm, KUSER_SHARED_DATA MAP_SHARED in wineserver is not coherent across\n"
        " * worker linear memories (and fails with -EINVAL/-ENODEV if mmap(MAP_SHARED) is refused).\n"
        " * Track the KUSER_SHARED_DATA mapping fd/buffer and pwrite updates before epoll_wait/poll. */\n"
        "__attribute__((weak)) int fex_wasm64_user_shared_data_fd = -1;\n"
        "__attribute__((weak)) void *fex_wasm64_user_shared_data_ptr = NULL;\n"
        "__attribute__((weak)) size_t fex_wasm64_user_shared_data_size = 0;\n"
        "__attribute__((weak)) unsigned long long fex_wasm64_user_shared_data_last_ns = 0;\n"
        "__attribute__((weak)) unsigned char fex_wasm64_user_shared_data_shadow[4096];\n"
        "__attribute__((weak)) int fex_wasm64_user_shared_data_shadow_valid = 0;\n"
        "static inline void *fex_wasm64_wineserver_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {\n"
        "  void *ptr = mmap(addr, length, prot, flags, fd, offset);\n"
        "  if (addr == NULL && prot == PROT_WRITE && (flags & MAP_SHARED) && offset == 0 && fd >= 0 && length > 0 && length <= 65536) {\n"
        "    if (ptr == MAP_FAILED) {\n"
        "      ptr = calloc(1, length);\n"
        "      if (!ptr) return MAP_FAILED;\n"
        "    }\n"
        "    fex_wasm64_user_shared_data_fd = fd;\n"
        "    fex_wasm64_user_shared_data_ptr = ptr;\n"
        "    fex_wasm64_user_shared_data_size = length;\n"
        "  }\n"
        "  return ptr;\n"
        "}\n"
        "static inline void fex_wasm64_sync_user_shared_data(int force_flush) {\n"
        "  if (fex_wasm64_user_shared_data_fd < 0 || fex_wasm64_user_shared_data_ptr == NULL || fex_wasm64_user_shared_data_size == 0) {\n"
        "    return;\n"
        "  }\n"
        "  struct timespec ts;\n"
        "  unsigned long long now_ns = 0;\n"
        "  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {\n"
        "    now_ns = (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;\n"
        "    if (fex_wasm64_user_shared_data_shadow_valid &&\n"
        "        fex_wasm64_user_shared_data_last_ns != 0 && now_ns >= fex_wasm64_user_shared_data_last_ns) {\n"
        "      unsigned long long elapsed_ns = now_ns - fex_wasm64_user_shared_data_last_ns;\n"
        "      unsigned long long min_interval_ns = force_flush ? 4000000ULL : 16000000ULL;\n"
        "      if (elapsed_ns < min_interval_ns) {\n"
        "        return;\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "  if (fex_wasm64_user_shared_data_shadow_valid &&\n"
        "      fex_wasm64_user_shared_data_size <= sizeof(fex_wasm64_user_shared_data_shadow) &&\n"
        "      memcmp(fex_wasm64_user_shared_data_shadow, fex_wasm64_user_shared_data_ptr, fex_wasm64_user_shared_data_size) == 0) {\n"
        "    if (now_ns != 0) fex_wasm64_user_shared_data_last_ns = now_ns;\n"
        "    return;\n"
        "  }\n"
        "  if (pwrite(fex_wasm64_user_shared_data_fd, fex_wasm64_user_shared_data_ptr, fex_wasm64_user_shared_data_size, 0) ==\n"
        "      (ssize_t)fex_wasm64_user_shared_data_size) {\n"
        "    if (fex_wasm64_user_shared_data_size <= sizeof(fex_wasm64_user_shared_data_shadow)) {\n"
        "      memcpy(fex_wasm64_user_shared_data_shadow, fex_wasm64_user_shared_data_ptr, fex_wasm64_user_shared_data_size);\n"
        "      fex_wasm64_user_shared_data_shadow_valid = 1;\n"
        "    }\n"
        "    if (now_ns != 0) fex_wasm64_user_shared_data_last_ns = now_ns;\n"
        "  }\n"
        "}\n"
        "static inline int fex_wasm64_wineserver_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout) {\n"
        "  fex_wasm64_sync_user_shared_data(timeout != 0);\n"
        "  return epoll_wait(epfd, events, maxevents, timeout);\n"
        "}\n"
        "static inline int fex_wasm64_wineserver_poll(struct pollfd *fds, nfds_t nfds, int timeout) {\n"
        "  fex_wasm64_sync_user_shared_data(timeout != 0);\n"
        "  return poll(fds, nfds, timeout);\n"
        "}\n"
        "#define mmap(addr, length, prot, flags, fd, offset) fex_wasm64_wineserver_mmap(addr, length, prot, flags, fd, offset)\n"
        "#define epoll_wait(epfd, events, maxevents, timeout) fex_wasm64_wineserver_epoll_wait(epfd, events, maxevents, timeout)\n"
        "#define poll(fds, nfds, timeout) fex_wasm64_wineserver_poll(fds, nfds, timeout)\n"
        "#endif\n"
        "#endif\n",
        encoding="utf-8",
    )

    winnt_src = wine_src / "include" / "winnt.h"
    if winnt_src.is_file():
        src = winnt_src.read_text(encoding="utf-8", errors="replace")
        src = src.replace(
            "#if defined(__x86_64__) || defined(__i386__)\n    for (;;) __asm__",
            "#if defined(__wasm__)\n    __builtin_trap();\n#elif defined(__x86_64__) || defined(__i386__)\n    for (;;) __asm__",
        )
        src = src.replace(
            "#if defined(__x86_64__) && !defined(__arm64ec__)\n    unsigned char ret;\n    __asm__",
            "#if defined(__x86_64__) && !defined(__arm64ec__) && !defined(__wasm__)\n    unsigned char ret;\n    __asm__",
        )
        winnt_dst = wasm_server_dir / "include" / "winnt.h"
        winnt_dst.parent.mkdir(parents=True, exist_ok=True)
        winnt_dst.write_text(src, encoding="utf-8")

    patch_wineserver_process_sigkill(wine_src, wasm_server_dir)

    return compat_header


def patch_wineserver_process_sigkill(
    wine_src: Path,
    wasm_server_dir: Path,
    makefile_path: Path | None = None,
) -> bool:
    """Copy server/process.c to wasm_server_dir with a 30s SIGKILL grace period and update Makefile."""
    src_process_c = wine_src / "server" / "process.c"
    if not src_process_c.is_file():
        return False

    dst_process_c = wasm_server_dir / "server" / "process.c"
    dst_process_c.parent.mkdir(parents=True, exist_ok=True)
    text = src_process_c.read_text(encoding="utf-8", errors="replace")

    old_block = (
        "    process->sigkill_delay *= 2;\n"
        "    if (process->sigkill_delay >= TICKS_PER_SEC / 2)\n"
        "        signal = SIGKILL;\n\n"
        "    if (!kill( process->unix_pid, signal ) && !signal)\n"
        "        process->sigkill_timeout = add_timeout_user( -process->sigkill_delay, process_sigkill, process );"
    )
    new_block = (
        "    if (process->sigkill_delay < TICKS_PER_SEC / 2)\n"
        "        process->sigkill_delay *= 2;\n"
        "    else\n"
        "        process->sigkill_delay += TICKS_PER_SEC / 2;\n"
        "    if (process->sigkill_delay >= (timeout_t)TICKS_PER_SEC * 30)\n"
        "        signal = SIGKILL;\n\n"
        "    if (!kill( process->unix_pid, signal ) && !signal)\n"
        "    {\n"
        "        timeout_t step = process->sigkill_delay < TICKS_PER_SEC / 2 ? process->sigkill_delay : TICKS_PER_SEC / 2;\n"
        "        process->sigkill_timeout = add_timeout_user( -step, process_sigkill, process );\n"
        "    }"
    )

    if old_block in text:
        text = text.replace(old_block, new_block, 1)
        dst_process_c.write_text(text, encoding="utf-8")
    elif "(timeout_t)TICKS_PER_SEC * 30" not in text:
        raise ValueError(f"Unable to locate process_sigkill() block in {src_process_c}")
    elif not dst_process_c.is_file():
        dst_process_c.write_text(text, encoding="utf-8")

    if makefile_path is not None and makefile_path.is_file():
        mk = makefile_path.read_text(encoding="utf-8", errors="replace")
        mk_updated = re.sub(
            r"^(server/process\.o:\s*)(\S*/server/process\.c)$",
            r"\1server/process.c",
            mk,
            flags=re.MULTILINE,
        )
        mk_updated = re.sub(
            r"^(\t\$\(CC\) -c -o \$@ )(\S*/server/process\.c)( \\)$",
            r"\1server/process.c\3",
            mk_updated,
            flags=re.MULTILINE,
        )
        if mk_updated != mk:
            makefile_path.write_text(mk_updated, encoding="utf-8")

    return True


def run_logged(cmd, cwd: Path):
    proc = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True, check=False)
    if proc.returncode == 0:
        return True, None
    combined = ((proc.stdout or "") + "\n" + (proc.stderr or "")).strip()
    lines = combined.splitlines()
    tail = "\n".join(lines[-60:])[-4096:]
    return False, tail


def prepare_downloaded_wine_source(build_dir: Path) -> Path:
    cache_dir = build_dir / "cache"
    src_root = build_dir / "src"
    wine_src = src_root / f"wine-{WINE_VERSION}"
    if (wine_src / "configure").is_file():
        return wine_src
    cache_dir.mkdir(parents=True, exist_ok=True)
    src_root.mkdir(parents=True, exist_ok=True)
    tarball = cache_dir / f"wine-{WINE_VERSION}.tar.xz"
    if not tarball.is_file():
        tmp_tarball = cache_dir / f"wine-{WINE_VERSION}.tar.xz.tmp.{os.getpid()}"
        try:
            urllib.request.urlretrieve(WINE_SOURCE_URL, tmp_tarball)
            tmp_tarball.replace(tarball)
        except Exception:
            tmp_tarball.unlink(missing_ok=True)
            raise
    subprocess.run(["tar", "-xf", str(tarball), "-C", str(src_root)], check=True)
    return wine_src


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-root", type=Path, required=True, help="Path to wasm64 SDK root.")
    parser.add_argument("--dry-run", action="store_true", help="Probe SDK compiler and IPC headers without building.")
    parser.add_argument("--output-json", type=Path, help="Optional JSON report output path.")
    parser.add_argument("--wine-source", type=Path, help="External Wine source directory (outside repo or under .swarm-tmp/).")
    parser.add_argument("--download-wine-source", action="store_true", help=f"Download Wine {WINE_VERSION} source tarball into <build-dir>/cache/.")
    parser.add_argument("--build-dir", type=Path, help="Out-of-tree build directory (under .swarm-tmp/ or outside repo).")
    args = parser.parse_args()

    if args.build_dir is not None and not is_safe_out_of_tree_dir(args.build_dir):
        parser.error("--build-dir must be under .swarm-tmp/ or outside the repository")
    if args.wine_source is not None and not is_safe_out_of_tree_dir(args.wine_source):
        parser.error("--wine-source must be under .swarm-tmp/ or outside the repository")

    probe = probe_sdk(args.sdk_root)
    report = {
        **probe,
        "dryRun": args.dry_run,
        "downloadWineSource": args.download_wine_source,
        "wineSource": str(args.wine_source.resolve()) if args.wine_source else None,
        "buildDir": str(args.build_dir.resolve()) if args.build_dir else None,
        "stages": {
            "hostTools": None,
            "wasm64Server": None,
        },
        "wineserverBinary": None,
        "fileOutput": None,
        "errorTail": None,
        "buildSucceeded": None,
        "serverDirContract": {
            "dirPattern": "/tmp/.wine-<uid>/server-<st_dev>-<st_ino>",
            "fallbackPattern": "/tmp/wine-XXXXXX/server-<st_dev>-<st_ino>",
            "requiredWineDirMode": "0700",
            "symlinkBridge": "/tmp/.wine-<uid>/server-<st_dev>-<st_ino> -> <actual_server_dir>",
            "requiresSocketWaitBeforeClient": True,
        },
        "ipcAbiContract": {
            "epollEventBytes": 16,
            "epollEventDataOffset": 8,
            "msghdrBytes": 56,
            "cmsghdrBytes": 16,
            "scmRightsCmsgLenInt": 20,
            "scmRightsCmsgSpaceInt": 24,
            "wineserverPageSize": 4096,
            "offTBytes": 8,
            "sockaddrUnBytes": 110,
            "ucredBytes": 12,
            "rlimitBytes": 16,
            "flockBytes": 32,
            "timespecBytes": 16,
            "pollfdBytes": 8,
            "iovecBytes": 16,
            "timevalBytes": 16,
            "statBytes": 144,
            "statDevOffset": 0,
            "statInoOffset": 8,
            "statModeOffset": 16,
            "statNlinkOffset": 24,
            "statSizeOffset": 56,
            "statfsBytes": 120,
            "sigsetTBytes": 128,
        },
        "kuserSharedDataContract": {
            "serverMapping": "MAP_SHARED on server dir tmpmap-XXXXXXXX",
            "nommuCrossWorkerCoherent": False,
            "sharedUserDataTimeoutMs": 16,
            "writebackBridge": "pwrite(user_shared_data_fd) >=4ms/16ms throttled + dirty-diff before epoll_wait/poll + calloc fallback on MAP_FAILED",
            "fallbackWhenMmapFails": "user_shared_data=NULL (TickCount/SystemTime frozen)",
        },
        "timestamp": datetime.now(timezone.utc).isoformat(),
    }

    build_failed = False
    if not args.dry_run:
        if not probe["ready"]:
            raise SystemExit("wasm64 SDK probe failed: compiler or required POSIX IPC headers missing")
        if args.build_dir is None or (args.wine_source is None and not args.download_wine_source):
            parser.error("--build-dir and either --wine-source or --download-wine-source are required when not using --dry-run")

        build_dir = args.build_dir.resolve()
        build_dir.mkdir(parents=True, exist_ok=True)
        wine_src = (
            args.wine_source.resolve(strict=True)
            if args.wine_source is not None
            else prepare_downloaded_wine_source(build_dir)
        )
        report["wineSource"] = str(wine_src)
        configure_script = wine_src / "configure"
        if not configure_script.is_file():
            raise SystemExit(f"Missing configure script in {wine_src}")

        jobs = f"-j{os.cpu_count() or 1}"
        host_tools_dir = build_dir / "host-tools"
        host_tools_dir.mkdir(parents=True, exist_ok=True)
        ok, err = run_logged(
            [
                str(configure_script),
                "--enable-win64",
                "--without-x",
                "--without-freetype",
                "--without-mingw",
                "CC=gcc",
            ],
            host_tools_dir,
        )
        if ok:
            ok, err = run_logged(["make", jobs, "__tooldeps__"], host_tools_dir)
            if not ok:
                ok_fb, err_fb = run_logged(["make", jobs, "tools/makedep", "tools/make_requests"], host_tools_dir)
                if ok_fb:
                    ok, err = True, None
                elif err_fb:
                    err = err_fb
        report["stages"]["hostTools"] = {
            "dir": str(host_tools_dir),
            "status": "ok" if ok else "failed",
            "errorTail": err,
        }

        if not ok:
            build_failed = True
            report["errorTail"] = err
            report["stages"]["wasm64Server"] = {"dir": str(build_dir / "wasm64-server"), "status": "skipped", "errorTail": None}
        else:
            wasm_server_dir = build_dir / "wasm64-server"
            wasm_server_dir.mkdir(parents=True, exist_ok=True)
            patched_configure = create_patched_wasm64_configure(configure_script, build_dir)
            compat_header = prepare_wasm64_server_overlay(wine_src, build_dir, wasm_server_dir)
            ok2, err2 = run_logged(
                [
                    str(patched_configure),
                    f"--srcdir={wine_src}",
                    "--host=x86_64-unknown-linux-musl",
                    f"--with-wine-tools={host_tools_dir}",
                    "--enable-win64",
                    "--disable-tests",
                    "--without-capi",
                    "--without-coreaudio",
                    "--without-cups",
                    "--without-dbus",
                    "--without-fontconfig",
                    "--without-gettext",
                    "--without-gphoto",
                    "--without-gnutls",
                    "--without-gssapi",
                    "--without-gstreamer",
                    "--without-krb5",
                    "--without-netapi",
                    "--without-opencl",
                    "--without-opengl",
                    "--without-osmesa",
                    "--without-oss",
                    "--without-pcap",
                    "--without-pcsclite",
                    "--without-pulse",
                    "--without-sane",
                    "--without-sdl",
                    "--without-udev",
                    "--without-unwind",
                    "--without-usb",
                    "--without-v4l2",
                    "--without-vulkan",
                    "--without-wayland",
                    "--without-x",
                    "--without-freetype",
                    "--without-mingw",
                    "ac_cv_func_epoll_create=yes",
                    "ac_cv_func_clock_gettime=yes",
                    "ac_cv_search_clock_gettime=none required",
                    f"CC={probe['compiler']}",
                    f"CFLAGS=-O2 -D_GNU_SOURCE -include {compat_header}",
                ],
                wasm_server_dir,
            )
            if ok2:
                patch_wineserver_process_sigkill(wine_src, wasm_server_dir, wasm_server_dir / "Makefile")
                ok2, err2 = run_logged(["make", "-C", "server", jobs, "wineserver"], wasm_server_dir)
            report["stages"]["wasm64Server"] = {
                "dir": str(wasm_server_dir),
                "status": "ok" if ok2 else "failed",
                "errorTail": err2,
            }
            if not ok2:
                build_failed = True
                report["errorTail"] = err2
            else:
                wineserver_bin = wasm_server_dir / "server" / "wineserver"
                if not wineserver_bin.is_file():
                    build_failed = True
                    report["wasmMagicValid"] = False
                    report["errorTail"] = f"missing wineserver binary: {wineserver_bin}"
                else:
                    report["wineserverBinary"] = str(wineserver_bin)
                    with wineserver_bin.open("rb") as fh:
                        magic = fh.read(8)
                    wasm_valid = magic == b"\x00asm\x01\x00\x00\x00"
                    report["wasmMagicValid"] = wasm_valid
                    file_exe = shutil.which("file")
                    if file_exe:
                        file_proc = subprocess.run(
                            [file_exe, str(wineserver_bin)],
                            text=True,
                            capture_output=True,
                            check=False,
                        )
                        if file_proc.returncode == 0:
                            report["fileOutput"] = file_proc.stdout.strip()
                    if not wasm_valid:
                        build_failed = True
                        report["errorTail"] = (
                            f"wineserver is not a valid WebAssembly v1 binary "
                            f"(magic={magic!r})"
                        )
        report["buildSucceeded"] = not build_failed

    if args.output_json is not None:
        out_path = args.output_json.resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        tmp_json = out_path.with_name(f".{out_path.name}.tmp.{os.getpid()}")
        try:
            tmp_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            os.replace(tmp_json, out_path)
        except BaseException:
            tmp_json.unlink(missing_ok=True)
            raise

    print(json.dumps(report))
    if (args.dry_run and not probe["ready"]) or build_failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
