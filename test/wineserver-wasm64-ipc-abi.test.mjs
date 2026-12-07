import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { execFileSync } from "node:child_process";

const REPO_ROOT = path.resolve(import.meta.dirname, "..");
const SCRIPT_PATH = path.join(REPO_ROOT, "scripts/build-l2-wineserver-wasm64.py");

test("build-l2-wineserver-wasm64.py enforces unpacked 16-byte epoll_event and LP64 SCM_RIGHTS ABI in compat header and report", () => {
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), "w139-ws-abi-"));
  try {
    const sdkRoot = path.join(tmpDir, "sdk");
    const incDir = path.join(sdkRoot, "include/sys");
    fs.mkdirSync(path.join(sdkRoot, "bin"), { recursive: true });
    fs.mkdirSync(incDir, { recursive: true });
    fs.writeFileSync(path.join(sdkRoot, "bin/wasm-linux-dlopen-cc"), "#!/bin/sh\nexit 0\n", { mode: 0o755 });
    for (const hdr of ["epoll.h", "eventfd.h", "signalfd.h", "socket.h"]) {
      fs.writeFileSync(path.join(incDir, hdr), hdr === "socket.h" ? "#define SCM_RIGHTS 1\n" : "/* ok */\n");
    }

    const dryJson = JSON.parse(
      execFileSync("python3", [SCRIPT_PATH, "--sdk-root", sdkRoot, "--dry-run"], { encoding: "utf8" }),
    );
    assert.deepEqual(dryJson.ipcAbiContract, {
      epollEventBytes: 16,
      epollEventDataOffset: 8,
      msghdrBytes: 56,
      cmsghdrBytes: 16,
      scmRightsCmsgLenInt: 20,
      scmRightsCmsgSpaceInt: 24,
      wineserverPageSize: 4096,
      offTBytes: 8,
      sockaddrUnBytes: 110,
      ucredBytes: 12,
      rlimitBytes: 16,
      flockBytes: 32,
      timespecBytes: 16,
      pollfdBytes: 8,
      iovecBytes: 16,
      timevalBytes: 16,
      statBytes: 144,
      statDevOffset: 0,
      statInoOffset: 8,
      statModeOffset: 16,
      statNlinkOffset: 24,
      statSizeOffset: 56,
      statfsBytes: 120,
      sigsetTBytes: 128,
    });
    assert.deepEqual(dryJson.kuserSharedDataContract, {
      serverMapping: "MAP_SHARED on server dir tmpmap-XXXXXXXX",
      nommuCrossWorkerCoherent: false,
      sharedUserDataTimeoutMs: 16,
      writebackBridge: "pwrite(user_shared_data_fd) >=4ms/16ms throttled + dirty-diff before epoll_wait/poll + calloc fallback on MAP_FAILED",
      fallbackWhenMmapFails: "user_shared_data=NULL (TickCount/SystemTime frozen)",
    });

    const compatCheck = execFileSync(
      "python3",
      [
        "-c",
        [
          "import importlib.util, pathlib, tempfile",
          `spec = importlib.util.spec_from_file_location('b', ${JSON.stringify(SCRIPT_PATH)})`,
          "mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)",
          "with tempfile.TemporaryDirectory() as td:",
          "  p = pathlib.Path(td)",
          "  hdr = mod.prepare_wasm64_server_overlay(p / 'wine', p, p / 'out')",
          "  print(hdr.read_text())",
        ].join("\n"),
      ],
      { encoding: "utf8" },
    );
    assert.match(compatCheck, /#ifdef __x86_64__\s+#define FEX_WASM64_RESTORE_X86_64 1\s+#undef __x86_64__/);
    assert.match(compatCheck, /#include <sys\/epoll\.h>\s+#ifdef FEX_WASM64_RESTORE_X86_64\s+#define __x86_64__ 1/);
    assert.match(compatCheck, /sizeof\(struct epoll_event\) == 16/);
    assert.match(compatCheck, /offsetof\(struct epoll_event, data\) == 8/);
    assert.match(compatCheck, /sizeof\(struct msghdr\) == 56/);
    assert.match(compatCheck, /sizeof\(struct cmsghdr\) == 16/);
    assert.match(compatCheck, /CMSG_LEN\(sizeof\(int\)\) == 20/);
    assert.match(compatCheck, /CMSG_SPACE\(sizeof\(int\)\) == 24/);
    assert.match(compatCheck, /sizeof\(off_t\) == 8/);
    assert.match(compatCheck, /sizeof\(struct sockaddr_un\) == 110/);
    assert.match(compatCheck, /offsetof\(struct sockaddr_un, sun_path\) == 2/);
    assert.match(compatCheck, /sizeof\(struct ucred\) == 12/);
    assert.match(compatCheck, /sizeof\(struct rlimit\) == 16/);
    assert.match(compatCheck, /sizeof\(struct flock\) == 32/);
    assert.match(compatCheck, /sizeof\(struct timespec\) == 16/);
    assert.match(compatCheck, /sizeof\(struct pollfd\) == 8/);
    assert.match(compatCheck, /sizeof\(struct iovec\) == 16/);
    assert.match(compatCheck, /sizeof\(struct timeval\) == 16/);
    assert.match(compatCheck, /sizeof\(struct stat\) == 144/);
    assert.match(compatCheck, /offsetof\(struct stat, st_dev\) == 0 && offsetof\(struct stat, st_ino\) == 8/);
    assert.match(compatCheck, /offsetof\(struct stat, st_mode\) == 16 && offsetof\(struct stat, st_nlink\) == 24/);
    assert.match(compatCheck, /offsetof\(struct stat, st_size\) == 56/);
    assert.match(compatCheck, /sizeof\(struct statfs\) == 120/);
    assert.match(compatCheck, /sizeof\(sigset_t\) == 128/);
    assert.match(compatCheck, /#ifndef CLOCK_MONOTONIC\s+#error/);
    assert.match(compatCheck, /#ifndef CLOCK_MONOTONIC_RAW\s+#error/);
    assert.match(compatCheck, /if \(name == _SC_PAGESIZE\) return 4096L;/);
    assert.match(compatCheck, /#define sysconf\(name\) fex_wasm64_wineserver_sysconf\(name\)/);
    assert.match(compatCheck, /fex_wasm64_wineserver_mmap/);
    assert.match(compatCheck, /4000000ULL/);
    assert.match(compatCheck, /16000000ULL/);
    assert.match(compatCheck, /memcmp\(fex_wasm64_user_shared_data_shadow, fex_wasm64_user_shared_data_ptr, fex_wasm64_user_shared_data_size\) == 0/);
    assert.match(compatCheck, /pwrite\(fex_wasm64_user_shared_data_fd, fex_wasm64_user_shared_data_ptr, fex_wasm64_user_shared_data_size, 0\)/);
    assert.match(compatCheck, /#define mmap\(addr, length, prot, flags, fd, offset\) fex_wasm64_wineserver_mmap/);
    assert.match(compatCheck, /#define epoll_wait\(epfd, events, maxevents, timeout\) fex_wasm64_wineserver_epoll_wait/);
    assert.match(compatCheck, /#define poll\(fds, nfds, timeout\) fex_wasm64_wineserver_poll/);

    // Verify Stage 2 configure receives ac_cv_func_epoll_create=yes
    const wineSrc = path.join(tmpDir, "wine-src");
    fs.mkdirSync(wineSrc, { recursive: true });
    const configurePath = path.join(wineSrc, "configure");
    fs.writeFileSync(
      configurePath,
      [
        "#!/bin/sh",
        'echo "$*" >> configure_args.log',
        "mkdir -p server",
        "printf '__tooldeps__:\\n\\ttouch tools_ready\\n' > Makefile",
        "printf 'wineserver:\\n\\tprintf \"\\\\000asm\\\\001\\\\000\\\\000\\\\000\" > wineserver\\n' > server/Makefile",
      ].join("\n") + "\n",
      { mode: 0o755 },
    );
    const buildDir = path.join(tmpDir, "build");
    execFileSync(
      "python3",
      [SCRIPT_PATH, "--sdk-root", sdkRoot, "--wine-source", wineSrc, "--build-dir", buildDir],
      { encoding: "utf8" },
    );
    const stage2Args = fs.readFileSync(path.join(buildDir, "wasm64-server/configure_args.log"), "utf8");
    assert.match(stage2Args, /\bac_cv_func_epoll_create=yes\b/);
    assert.match(stage2Args, /\bac_cv_func_clock_gettime=yes\b/);
    assert.match(stage2Args, /\bac_cv_search_clock_gettime=none required\b/);
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
});
