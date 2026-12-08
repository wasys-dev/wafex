// SPDX-License-Identifier: MIT
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const REPO_ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const GUEST_RUNNER_C = path.join(REPO_ROOT, "scripts", "dxvk-guest-runner.c");
const D3D11_TRIANGLE_C = path.join(REPO_ROOT, "test", "fixtures", "d3d11-triangle-win64.c");

test("dxvk-guest-runner.c compiles cleanly with gcc -static -O2 -Wall -Wextra -Werror", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-runner-w116-"));
  const outBin = path.join(dir, "dxvk-guest-runner");
  try {
    execFileSync("gcc", ["-static", "-O2", "-Wall", "-Wextra", "-Werror", GUEST_RUNNER_C, "-o", outBin], {
      stdio: "pipe",
    });
    assert.ok(fs.existsSync(outBin));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("dxvk-guest-runner.c keeps d3d9/d3d11 markers consistent, uses line-buffered pipe_reader, and keeps stdout strict", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  const d3d11Src = fs.readFileSync(D3D11_TRIANGLE_C, "utf8");

  assert.match(src, /\{"d3d9-triangle",\s*"C:\\\\windows\\\\system32\\\\d3d9-triangle\.exe",\s*"C:\\\\windows\\\\system32\\\\d3d9_triangle\.exe",\s*"DX9_FRAME0_OK",\s*"DX9_FRAMES_OK"\}/);
  assert.match(src, /\{"d3d11-triangle",\s*"C:\\\\windows\\\\system32\\\\d3d11-triangle\.exe",\s*"C:\\\\windows\\\\system32\\\\d3d11_triangle\.exe",\s*"DX11_SWAPCHAIN_OK",\s*"DX11_FRAMES_OK"\}/);
  assert.match(d3d11Src, /DX11_SWAPCHAIN_OK/);
  assert.match(d3d11Src, /DX11_FRAMES_OK/);

  assert.match(src, /struct pipe_reader/);
  assert.match(src, /flush_pipe_reader\(&app_reader/);
  assert.match(src, /reason=sleep2/);
  assert.match(src, /scrub_stale_tmp_sockets/);
  assert.match(src, /DXVK_TMP_SCRUBBED/);
  assert.match(src, /S_ISSOCK/);
  assert.match(src, /reason=xwayland-exited/);
  assert.match(src, /fputs\("DXVK_RUNNER_PASS\\n", stdout\);/);

  const stdoutRefs = src.match(/\bstdout\b/g) || [];
  assert.equal(stdoutRefs.length, 2, "only fputs/fflush for DXVK_RUNNER_PASS should reference stdout");
});

test("select_existing_pe checks WINEPREFIX/drive_c instead of root /windows/system32", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /\/tmp\/wineprefix/);
  assert.match(src, /%s\/drive_c%s%s/);
  assert.match(src, /win_pe_exists\(prefix,\s*prof->pe_path\)/);
  assert.match(src, /win_pe_exists\(prefix,\s*prof->alt_pe_path\)/);
  assert.match(src, /S_ISREG\(st\.st_mode\)/);
});

test("explorer_is_sleeping checks all explorer.exe processes and uses sub-second monotonic sleep2 timing", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  const fnMatch = src.match(/static int explorer_is_sleeping\(void\)\s*\{[\s\S]*?\n\}/);
  assert.ok(fnMatch, "expected explorer_is_sleeping definition");
  assert.equal(/\bbreak;/.test(fnMatch[0]), false, "explorer_is_sleeping must check all matching processes without breaking early");
  assert.match(src, /sleep_ms >= 2000/);
  assert.match(src, /reason=sleep2/);
});

test("dxvk-guest-runner.c tracks DX11 failure markers, flushes app_reader, and cleans up children/sockets on all early exits", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  for (const marker of [
    "DX11_CREATEWIN_FAIL",
    "DX11_DEVICE_FAIL",
    "DX11_SWAPCHAIN_FAIL",
    "DX11_SHADERS_FAIL",
    "DX11_FRAME0_FAIL",
  ]) {
    assert.ok(src.includes(marker), `missing failure marker ${marker}`);
  }
  const cleanupCalls = src.match(/cleanup_children_and_sockets\(/g) || [];
  assert.ok(cleanupCalls.length >= 8, `expected cleanup_children_and_sockets on all early exits, got ${cleanupCalls.length}`);
  assert.match(src, /fail_marker=%s/);
  assert.match(src, /waitpid\(exp_pid,\s*&st,\s*WNOHANG\)/);
  assert.match(src, /waitpid\(xw_pid,\s*&st,\s*WNOHANG\)/);
});

test("dxvk-guest-runner.c tracks DX11_PRESENT_FAIL and DX9_*_FAIL markers and configures WINEPREFIX/DXVK_STATE_CACHE_PATH", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  for (const marker of [
    "DX11_PRESENT_FAIL",
    "DX9_DEVICE_FAIL",
    "DX9_CLEAR_FAIL",
    "DX9_BEGINSCENE_FAIL",
    "DX9_SETFVF_FAIL",
    "DX9_DRAW_FAIL",
    "DX9_ENDSCENE_FAIL",
    "DX9_PRESENT_FAIL",
  ]) {
    assert.ok(src.includes(marker), `missing failure marker ${marker}`);
  }
  assert.match(src, /setenv\("WINEPREFIX",\s*"\/tmp\/wineprefix",\s*1\)/);
  assert.match(src, /setenv\("DXVK_STATE_CACHE_PATH",\s*"\/tmp\/dxvk-state-cache",\s*0\)/);
});

test("dxvk-guest-runner.c sets non-clobbering DXVK_LOG_LEVEL, WINEESYNC, and WINEDLLOVERRIDES defaults", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /setenv\("WINEESYNC",\s*"0",\s*0\)/);
  assert.match(src, /setenv\("WINEDLLOVERRIDES",[\s\S]*?d3d9,d3d10core,d3d11,dxgi=n[\s\S]*?spoolsv\.exe,iexplore\.exe,tabtip\.exe,winedbg\.exe=[\s\S]*?,\s*0\)/);
  assert.match(src, /setenv\("DXVK_LOG_LEVEL",\s*debug_mode\s*\?\s*"info"\s*:\s*"error",\s*0\)/);
  assert.match(src, /setenv\("DXVK_CONFIG",\s*"dxvk\.enableStateCache = False; dxvk\.numCompilerThreads = 1",\s*0\)/);
  assert.match(src, /setenv\("DXVK_CONFIG_FILE",\s*"\/etc\/dxvk\.conf",\s*0\)/);
});

test("dxvk-guest-runner.c handles DXVK_GUEST_RUNNER_TIMEOUT_MS, DXVK_GUEST_RUNNER_DEBUG, and 128+sig propagation", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /env_flag_enabled\("DXVK_GUEST_RUNNER_DEBUG"\)/);
  assert.match(src, /parse_timeout_sec_from_ms_env\("DXVK_GUEST_RUNNER_TIMEOUT_MS",\s*960\)/);
  assert.match(src, /strcmp\(profile->name,\s*"wow64-probe"\)\s*==\s*0\)\s*\{\s*app_timeout_sec\s*=\s*2100;/);
  assert.match(src, /parse_timeout_sec_from_file\(\s*"\/etc\/dxvk-runner-timeout",\s*app_timeout_sec,\s*timeout_file_max_sec_for_profile\(profile\)\)/);
  assert.match(src, /elapsed >= app_timeout_sec/);
  assert.match(src, /WIFSIGNALED\(st\)/);
  assert.match(src, /if \(app_status < 0\) return 128 \+ \(-app_status\);/);
});

test("custom-app guest timeout files preserve 2350/3600 seconds while other profiles keep the 1800-second cap", () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dxvk-runner-timeout-"));
  const harness = path.join(dir, "timeout-check.c");
  const binary = path.join(dir, "timeout-check");
  const timeoutFile = path.join(dir, "timeout");
  try {
    fs.writeFileSync(
      harness,
      `#define main dxvk_guest_runner_entry\n#include ${JSON.stringify(GUEST_RUNNER_C)}\n#undef main\n` +
        "int main(int argc, char** argv) {\n" +
        "  if (argc != 3) return 2;\n" +
        "  setenv(\"DXVK_RUNNER_PROFILE\", argv[2], 1);\n" +
        "  const struct runner_profile* profile = resolve_runner_profile();\n" +
        "  if (!profile) return 3;\n" +
        "  printf(\"%d\\n\", parse_timeout_sec_from_file(argv[1], 300, timeout_file_max_sec_for_profile(profile)));\n" +
        "  return 0;\n" +
        "}\n",
      "utf8",
    );
    execFileSync("gcc", ["-O2", "-Wall", "-Wextra", "-Werror", harness, "-o", binary], { stdio: "pipe" });
    for (const seconds of [2350, 3600]) {
      fs.writeFileSync(timeoutFile, `${seconds}\n`, "utf8");
      const custom = execFileSync(binary, [timeoutFile, "custom-app"], { encoding: "utf8" }).trim();
      assert.equal(Number(custom), seconds);
    }
    fs.writeFileSync(timeoutFile, "3600\n", "utf8");
    const standard = execFileSync(binary, [timeoutFile, "d3d11-probe"], { encoding: "utf8" }).trim();
    assert.equal(Number(standard), 1800);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test("dxvk-guest-runner.c pre-launches wineserver64 with -f -p and waits for wineserver socket readiness", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /execl\("\/usr\/lib\/wine\/wineserver64",\s*"wineserver64",\s*"-f",\s*"-p",\s*\(char\*\)NULL\)/);
  assert.match(src, /pipe2\(ws_pipe,\s*O_NONBLOCK\)/);
  assert.match(src, /stream_pipe\(&ws_reader,\s*"WINESERVER"/);
  assert.match(src, /has_wineserver_socket\(/);
  assert.match(src, /while \(!ws_ready\)/);
  assert.match(src, /ws_elapsed_s >= 6\.0/);
  assert.match(src, /strncmp\(name,\s*"wine-",\s*5\)/);
  assert.match(src, /dump_wineserver_tmp_dirs\(/);
  assert.match(src, /DXVK_WINESERVER_TMP/);
  assert.match(src, /DXVK_WINESERVER_READY=1/);
  assert.match(src, /DXVK_WINESERVER_SOCK=%s/);
  assert.match(src, /DXVK_WINEPREFIX_STAT/);
  assert.match(src, /DXVK_WINESERVER_DIR_MISMATCH/);
  assert.doesNotMatch(src, /mkdir\("\/tmp\/\.wine-0"/);
  assert.match(src, /DXVK_WINESERVER_RUN_SOCK_OK=1/);
  assert.match(src, /bridge_wineserver_file\(/);
  assert.match(src, /link\(src, dst\)/);
  assert.match(src, /symlink\(src, dst\)/);
  assert.match(src, /dump_wineserver_dir_entries\("\/run\/user\/0\/wine"\)/);
  const wsReadyIdx = src.indexOf("if (ws_ready)");
  const bindCallIdx = src.lastIndexOf("setup_wineserver_run_user_bind(");
  const wsForkIdx = src.indexOf('execl("/usr/lib/wine/wineserver64"');
  assert.ok(wsReadyIdx > wsForkIdx && bindCallIdx > wsReadyIdx, "setup_wineserver_run_user_bind must run only after ws_ready");
});

test("dxvk-guest-runner.c registers wow64-probe and input-probe profiles", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /\{"wow64-probe",\s*"C:\\\\windows\\\\system32\\\\wow64_probe\.exe",\s*"C:\\\\windows\\\\system32\\\\wow64-probe\.exe",\s*"WOW64_PROBE_OK",\s*"WOW64_PROBE_OK"\}/);
  assert.match(src, /\{"input-probe",\s*"C:\\\\windows\\\\system32\\\\input_probe\.exe",\s*"C:\\\\windows\\\\system32\\\\input-probe\.exe",\s*"INPUT_PROBE_OK",\s*"INPUT_PROBE_OK"\}/);
  for (const marker of [
    "WOW64_GUI_PROBE_OK",
    "WOW64_D3D9_PROBE_OK",
    "WOW64_D3D11_PROBE_OK",
    "WOW64_D3D9_DRAW_OK",
    "WOW64_D3D11_DRAW_OK",
    "WOW64_PROBE_FAIL",
    "WOW64_GUI_PROBE_FAIL",
    "WOW64_D3D9_PROBE_FAIL",
    "WOW64_D3D11_PROBE_FAIL",
    "WOW64_D3D9_DRAW_FAIL",
    "WOW64_D3D11_DRAW_FAIL",
  ]) {
    assert.ok(src.includes(marker), `missing wow64 marker ${marker}`);
  }
});

test("dxvk-guest-runner.c registers audio-probe profile and AUDIO_PROBE_*_FAIL markers", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /\{"audio-probe",\s*"C:\\\\windows\\\\system32\\\\audio_probe\.exe",\s*"C:\\\\windows\\\\system32\\\\audio-probe\.exe",\s*"AUDIO_PROBE_OK",\s*"AUDIO_PROBE_OK"\}/,
  );
  for (const marker of [
    "AUDIO_PROBE_OPEN_FAIL",
    "AUDIO_PROBE_PREPARE_FAIL",
    "AUDIO_PROBE_WRITE_FAIL",
    "AUDIO_PROBE_UNPREPARE_FAIL",
    "AUDIO_PROBE_CLOSE_FAIL",
  ]) {
    assert.ok(src.includes(marker), `missing failure marker ${marker}`);
  }
});

test("dxvk-guest-runner.c supports d3d11-scene profile and DX11_SCENE_*_FAIL markers", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /\{"d3d11-scene",\s*"C:\\\\windows\\\\system32\\\\d3d11_scene\.exe",\s*"C:\\\\windows\\\\system32\\\\d3d11-scene\.exe",\s*"DX11_SCENE_SWAPCHAIN_OK",\s*"DX11_SCENE_FRAMES_OK"\}/,
  );
  for (const marker of [
    "DX11_SCENE_CREATEWIN_FAIL",
    "DX11_SCENE_DEVICE_FAIL",
    "DX11_SCENE_SWAPCHAIN_FAIL",
    "DX11_SCENE_RESOURCES_FAIL",
    "DX11_SCENE_SHADERS_FAIL",
    "DX11_SCENE_FRAME0_FAIL",
    "DX11_SCENE_PRESENT_FAIL",
  ]) {
    assert.ok(src.includes(marker), `missing failure marker ${marker}`);
  }
});

test("dxvk-guest-runner.c supports d3d9-cube profile and DX9_CUBE_*_FAIL markers", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /\{"d3d9-cube",\s*"C:\\\\windows\\\\system32\\\\d3d9_cube\.exe",\s*"C:\\\\windows\\\\system32\\\\d3d9-cube\.exe",\s*"DX9_CUBE_FRAME0_OK",\s*"DX9_CUBE_FRAMES_OK"\}/,
  );
  for (const marker of [
    "DX9_CUBE_CREATEWIN_FAIL",
    "DX9_CUBE_CREATE9_FAIL",
    "DX9_CUBE_DEVICE_FAIL",
    "DX9_CUBE_RESOURCES_FAIL",
    "DX9_CUBE_CLEAR_FAIL",
    "DX9_CUBE_BEGINSCENE_FAIL",
    "DX9_CUBE_DRAW_FAIL",
    "DX9_CUBE_ENDSCENE_FAIL",
    "DX9_CUBE_FRAME0_FAIL",
    "DX9_CUBE_PRESENT_FAIL",
  ]) {
    assert.ok(src.includes(marker), `missing failure marker ${marker}`);
  }
});

test("dxvk-guest-runner.c trims fast-boot startup polling and sleep overhead", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /usleep\(20000\)/);
  assert.match(src, /sleep_ms >= 2000/);
  assert.match(src, /if \(!ws_ready \|\| debug_mode\) \{\s*dump_wineserver_tmp_dirs\(\);\s*\}/);
});

test("dxvk-guest-runner.c supports wineserver-wasm64 prelaunch, bind mount, exit monitoring, and all 9 profiles", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /execl\("\/usr\/local\/bin\/wineserver-wasm64",\s*"wineserver-wasm64",\s*"-f",\s*"-p"/);
  assert.match(src, /DXVK_WINESERVER_BIND_MOUNT=1/);
  assert.match(src, /DXVK_WINESERVER_RUN_SOCK_OK=1/);
  assert.match(src, /DXVK_WINESERVER_EXITED status=%d phase=explorer/);
  assert.match(src, /DXVK_WINESERVER_EXITED status=%d phase=app/);
  for (const prof of [
    "d3d11-probe",
    "d3d9-triangle",
    "d3d9-cube",
    "d3d11-triangle",
    "d3d11-cube",
    "d3d11-scene",
    "wow64-probe",
    "input-probe",
    "audio-probe",
  ]) {
    assert.ok(src.includes(`"${prof}"`), `missing profile ${prof}`);
  }
});

test("dxvk-guest-runner.c emits DXVK_APP_EXIT=0 + DXVK_TIMING on startup-split pass and sets FEX_ALSA_DEBUG=1 for audio-probe", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.ok(src.includes('"startup-split"'));
  assert.match(src, /STARTUP_SPLIT_OK=1 ts_ms=%lld noop_ms=%lld win_ms=%lld/);
  assert.match(src, /DXVK_APP_EXIT=0 elapsed=%ds/);
  assert.match(src, /if \(strcmp\(profile->name, "audio-probe"\) == 0\)\s*\{\s*setenv\("FEX_ALSA_DEBUG", "1", 1\);/);
});

test("dxvk-guest-runner.c dumps explorer/wineserver /proc/<pid>/stat and /proc/<app_pid>/task/*/stat after two zero d_stime watchdog ticks", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /read_proc_stat_fields\(/);
  assert.match(src, /dump_watchdog_stall_state\(elapsed, app_pid, exp_pid, ws_pid\)/);
  assert.match(src, /if \(main_found && mdstime == 0\)/);
  assert.match(src, /app_zero_d_stime_streak >= 2 && !app_stall_watchdog_dumped/);
  assert.match(src, /dump_single_proc_stat\(elapsed, "explorer", exp_pid\)/);
  assert.match(src, /dump_single_proc_stat\(elapsed, "wineserver", ws_pid\)/);
  assert.match(src, /\[WATCHDOG t=%ds\] role=%s pid=%d st=%c utime=%llu stime=%llu/);
  assert.match(src, /\[WATCHDOG-TID t=%ds\] pid=%d tid=%s stat=%s/);
  assert.match(src, /\/proc\/%d\/task\/%s\/stat/);
});

test("dxvk-guest-runner.c enables FEX_WL_DEBUG=1 for Xwayland under input-probe and d3d11-scene", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /if \(debug_mode \|\| strcmp\(profile->name, "input-probe"\) == 0 \|\|\s*strcmp\(profile->name, "d3d11-scene"\) == 0\)\s*\{\s*setenv\("FEX_WL_DEBUG", "1", 1\);/,
  );
});

test("dxvk-guest-runner.c hardens startup-split pe_win.exe check, timeout flush, and 128+sig propagation", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /win_pe_exists\(split_prefix,\s*"C:\\\\windows\\\\system32\\\\pe_win\.exe"\)/);
  assert.match(src, /DXVK_RUNNER_FAIL reason=missing-pe pe=C:\\\\windows\\\\system32\\\\pe_win\.exe/);
  assert.match(src, /DXVK_SPLIT_TIMEOUT step=%d pe=%s elapsed=%ds/);
  assert.match(src, /if \(sp_status < 0\)\s*\{\s*split_rc = 128 \+ \(-sp_status\);/);
  assert.match(src, /dup2\(sp_pipe\[1\], STDOUT_FILENO\);\s*dup2\(sp_pipe\[1\], STDERR_FILENO\);/);
});

test("dxvk-guest-runner.c stall watchdog scans /proc and logs live child processes with pid/ppid/comm/state/stime", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /read_proc_stat_fields_ex\(/);
  assert.match(src, /\[WATCHDOG-PROC t=%ds\] pid=%d ppid=%d comm=%s state=%c stime=%llu/);
  assert.match(src, /pid == \(int\)app_pid \|\| pid == \(int\)exp_pid \|\| pid == \(int\)ws_pid/);
});

test("dxvk-guest-runner.c registers d3d11-minigame profile and MINIGAME_FAIL marker", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /\{"d3d11-minigame",\s*"C:\\\\windows\\\\system32\\\\d3d11_minigame\.exe",\s*"C:\\\\windows\\\\system32\\\\d3d11-minigame\.exe",\s*"MINIGAME_READY_OK",\s*"MINIGAME_EXIT_OK"\}/,
  );
  assert.ok(src.includes('"MINIGAME_FAIL"'));
});

test("dxvk-guest-runner.c preserves FEX_WASM_TRACE_SPIN when not debug_mode and logs WOW64-CHILD tids", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /setenv\("FEX_WASM_TRACE_SPIN",\s*"0",\s*0\)/);
  assert.match(src, /dump_wow64_child_tids\(elapsed, app_pid\)/);
  assert.match(src, /\[WOW64-CHILD t=%ds\] pid=%d tid=%d st=%c comm=%s stime=%llu d_stime=%llu/);
});

test("dxvk-guest-runner.c detects Wasm magic in /usr/lib/wine/wineserver64 and emits DXVK_WINESERVER_WASM64", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /is_wasm_binary\(const char\* path\)/);
  assert.match(src, /magic\[0\] == 0x00 && magic\[1\] == 'a' && magic\[2\] == 's' && magic\[3\] == 'm'/);
  assert.match(src, /is_wasm_binary\("\/usr\/lib\/wine\/wineserver64"\)/);
  assert.match(src, /DXVK_WINESERVER_WASM64=%d/);
});

test("dxvk-guest-runner.c samples SPLIT-PROC during startup-split step 1 even when debug_mode is off", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /const int split_sample_interval = trace_split_verbose \? 30 : 45;/);
  assert.match(src, /const int trace_split_proc = \(step == 1 \|\| trace_spin_mode\);/);
  assert.match(src, /sample_split_proc\(sp_pid\);/);
});

test("dxvk-guest-runner.c routes vulkan-readback pass through runner_pass so stdout is DXVK_RUNNER_PASS\\n", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.doesNotMatch(src, /DXVK_RUNNER_PASS profile=%s/);
  assert.match(src, /if \(rb_exited && rb_status == 0 && g_saw_present_frames_ok\)\s*\{\s*goto runner_pass;\s*\}/);
});

test("dxvk-guest-runner.c trims teardown and rpcss-ready sleep overhead to 10ms/20ms", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /if \((?:exp_pid > 0 \|\| xw_pid > 0|need_exp \|\| need_xw(?:\s*\|\|\s*need_ws)?)\) \{\s*usleep\(10000\);/);
  assert.match(src, /if \(saw_rpcss && !wait_work_area\) \{\s*usleep\(20000\);/);
});

test("dxvk-guest-runner.c supports DXVK_EXPLORER_WAIT_WORK_AREA and logs SPLIT_WIN_TEARDOWN_MS", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /env_flag_enabled\("DXVK_EXPLORER_WAIT_WORK_AREA"\)/);
  assert.match(src, /SPLIT_WIN_TEARDOWN_MS=%lld/);
});

test("dxvk-guest-runner.c gates explorer work_area on desktop message loop / initialize_display_settings and defaults wait_work_area for startup-split", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /strstr\(line, "desktop message loop starting"\)/);
  assert.match(src, /strstr\(line, "initialize_display_settings"\)/);
  assert.match(src, /strcmp\(profile->name, "startup-split"\) == 0 && app_timeout_sec < 1200/);
  assert.match(src, /: \(strcmp\(profile->name, "startup-split"\) == 0\);/);
});

test("dxvk-guest-runner.c avoids desktop_wnd_proc false positive on saw_rpcss and skips rpcss wait when saw_work_area is set", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.doesNotMatch(src, /desktop_wnd_proc got msg/);
  assert.match(src, /if \(!saw_rpcss && !saw_work_area\)/);
  assert.match(src, /app_status = decode_wait_status\(st\);\s*usleep\(10000\);/);
});

test("dxvk-guest-runner.c launches startup-split PEs directly via wine64 when .fex-x11-ready exists and preserves wine-x11-run fallback", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /static void exec_wine_pe\(const char\* pe_path, const char\* arg1, int allow_direct\)/);
  assert.match(src, /execl\("\/usr\/lib\/wine\/wine64", "wine64"/);
  assert.match(src, /execl\("\/usr\/local\/bin\/wine-x11-run", "wine-x11-run"/);
  assert.match(src, /exec_wine_pe\(split_pes\[step\], NULL, 1\);/);
  assert.match(src, /wineboot\.exe,spoolsv\.exe/);
  assert.match(src, /setenv\("WINEDLLPATH",/);
});

test("dxvk-guest-runner.c logs /proc/meminfo and /dev/kmsg OOM diagnostics on signal kill or timeout, and bypasses wine-x11-run for wow64-probe without WINEDEBUG override", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /dump_oom_diagnostics\(void\)/);
  assert.match(src, /fopen\("\/proc\/meminfo", "r"\)/);
  assert.match(src, /log_meminfo_line\("DXVK_MEMINFO"\)/);
  assert.match(src, /open\("\/dev\/kmsg", O_RDONLY \| O_NONBLOCK\)/);
  assert.match(src, /Out of memory/);
  assert.match(src, /Killed process/);
  assert.match(src, /if \(app_status < 0\) \{\s*dump_oom_diagnostics\(\);/);
  assert.match(src, /wow64_direct/);
});

test("dxvk-guest-runner.c exports DXVK_CONFIG_FILE=/etc/dxvk.conf in main when readable and logs DXVK_MEMINFO_BASELINE", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /if \(access\("\/etc\/dxvk\.conf", R_OK\) == 0\) \{\s*setenv\("DXVK_CONFIG_FILE", "\/etc\/dxvk\.conf", 0\);/);
  assert.match(src, /log_meminfo_line\("DXVK_MEMINFO_BASELINE"\)/);
});

test("dxvk-guest-runner.c applies /etc/dxvk-log-level with DXVK_LOG_PATH=none and logs raw_st=0x%x + WOW64-CHILD on exit", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /apply_dxvk_log_level_from_file\("\/etc\/dxvk-log-level"\)/);
  assert.match(src, /setenv\("DXVK_LOG_LEVEL", s, 1\);/);
  assert.match(src, /setenv\("DXVK_LOG_PATH", "none", 1\);/);
  assert.match(src, /DXVK_APP_EXIT=%d elapsed=%ds raw_st=0x%x/);
});

test("dxvk-guest-runner.c fast-exits explorer on desktop-loop, propagates conhost.exe=, and enables direct wine64 exec for non-debug GUI/CUI apps", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /g_saw_desktop_msg_loop/);
  assert.match(src, /DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=%ds/);
  assert.match(src, /file_contains_str\("\/usr\/local\/bin\/wine-x11-run", "conhost\.exe="\)/);
  assert.match(src, /const int wow64_direct = !debug_mode &&/);
});

test("dxvk-guest-runner.c uses 20ms polling in probe and main app wait loops", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.doesNotMatch(src, /usleep\(50000\)/);
});

test("dxvk-guest-runner.c triggers desktop-loop on desktop_wnd_proc only after saw_work_area", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /if \(strstr\(line, "desktop message loop starting"\) \|\|\s*\(saw_work_area && \*saw_work_area && strstr\(line, "desktop_wnd_proc"\)\)\)\s*\{\s*g_saw_desktop_msg_loop = 1;/,
  );
  assert.match(src, /int saw_work_area = 0;\s*int saw_rpcss = 0;\s*g_saw_desktop_msg_loop = 0;/);
});

test("dxvk-guest-runner.c logs one-shot EXPLORER_STAGE timestamps for rpcss, display_settings, work_area, desktop_loop, and ready", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /EXPLORER_STAGE=%s dt_ms=%lld/);
  for (const stage of ["rpcss", "display_settings", "work_area", "desktop_loop", "ready"]) {
    assert.match(src, new RegExp(`log_explorer_stage_once\\([^,]+,\\s*"${stage}"\\)`));
  }
  assert.match(src, /if \(explorer_ready\)\s*\{\s*log_explorer_stage_once\(1u << 4, "ready"\);\s*\}/);
});

test("dxvk-guest-runner.c logs saw_rpcss, saw_work_area, and saw_desktop_loop on all DXVK_EXPLORER_READY=1 lines", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  for (const reason of ["desktop-loop", "rpcss", "sleep2"]) {
    assert.match(
      src,
      new RegExp(
        `DXVK_EXPLORER_READY=1 reason=${reason} elapsed=%ds saw_rpcss=%d saw_work_area=%d saw_desktop_loop=%d`,
      ),
    );
  }
});

test("dxvk-guest-runner.c monitors wow64-probe d3d9-draw and d3d11-draw OK/FAIL markers and dumps WOW64-CHILD tids", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  for (const okMarker of [
    "WOW64_GUI_PROBE_OK",
    "WOW64_D3D9_PROBE_OK",
    "WOW64_D3D11_PROBE_OK",
    "WOW64_D3D9_DRAW_OK",
    "WOW64_D3D11_DRAW_OK",
  ]) {
    assert.match(src, new RegExp(`strstr\\(line, "${okMarker}"\\)`));
  }
  for (const failMarker of [
    "WOW64_PROBE_FAIL",
    "WOW64_GUI_PROBE_FAIL",
    "WOW64_D3D9_PROBE_FAIL",
    "WOW64_D3D11_PROBE_FAIL",
    "WOW64_D3D9_DRAW_FAIL",
    "WOW64_D3D11_DRAW_FAIL",
  ]) {
    assert.match(src, new RegExp(`"${failMarker}"`));
  }
  const calls = src.match(/dump_wow64_child_tids\(elapsed, app_pid\);/g) || [];
  assert.equal(calls.length, 2);
});

test("cleanup_children_and_sockets skips usleep for already-reaped children and escalates lingering ones to SIGKILL", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /int need_exp = \(exp_pid > 0 && waitpid\(exp_pid, &st, WNOHANG\) == 0\);/);
  assert.match(src, /int need_xw = \(xw_pid > 0 && waitpid\(xw_pid, &st, WNOHANG\) == 0\);/);
  assert.match(src, /if \(need_exp && waitpid\(exp_pid, &st, WNOHANG\) == 0\)\s*\{\s*kill\(exp_pid, SIGKILL\);/);
  assert.match(src, /if \(need_xw && waitpid\(xw_pid, &st, WNOHANG\) == 0\)\s*\{\s*kill\(xw_pid, SIGKILL\);/);
  assert.doesNotMatch(src, /wineserver\s+-k/);
});

test("dxvk-guest-runner.c logs DXVK_MEMINFO on clean wow64-probe / d3d11-minigame exit and non-zero exits", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /if \(app_status < 0\)\s*\{\s*dump_oom_diagnostics\(\);\s*\}\s*else if \(strcmp\(profile->name, "wow64-probe"\) == 0 \|\|\s*strcmp\(profile->name, "d3d11-minigame"\) == 0 \|\|\s*app_status > 0\)\s*\{\s*log_meminfo_line\("DXVK_MEMINFO"\);\s*\}/,
  );
  assert.match(src, /if \(g_swapchain_marker && strstr\(line, g_swapchain_marker\)\) g_saw_swapchain = 1;/);
  assert.match(src, /if \(g_done_marker && strstr\(line, g_done_marker\)\) g_saw_present_frames_ok = 1;/);
});

test("dxvk-guest-runner.c enables FEX_WASM_TRACE_SPIN and trace_split_proc when /etc/fex-trace-spin exists without enabling WINEDEBUG", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /const int trace_spin_mode =\s*\(debug_mode \|\| env_flag_enabled\("FEX_WASM_TRACE_SPIN"\) \|\| access\("\/etc\/fex-trace-spin", F_OK\) == 0\);/,
  );
  const traceSpinSets = src.match(/if \(trace_spin_mode\) \{\s*setenv\("FEX_WASM_TRACE_SPIN", "1", 1\);/g) || [];
  assert.equal(traceSpinSets.length, 3);
  assert.match(src, /const int trace_split_proc = \(step == 1 \|\| trace_spin_mode\);/);
  assert.match(src, /setenv\("WINEDEBUG", debug_mode \? "err\+all,warn\+vulkan" : "-all", 1\);/);
});

test("dxvk-guest-runner.c uses CLOCK_MONOTONIC for Xwayland and wineserver readiness timing", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /log_line\("DXVK_XWAYLAND_READY=1 elapsed=%.2fs", xwayland_s\);/);
  assert.match(src, /if \(xwayland_s >= 30\.0\) \{\s*break;\s*\}/);
  assert.match(src, /log_line\("DXVK_WINESERVER_READY=1 elapsed=%.2fs", ws_elapsed_s\);/);
  assert.match(src, /if \(ws_elapsed_s >= 6\.0\) \{\s*break;\s*\}/);
  assert.doesNotMatch(src, /i \* 0\.02|ws_i \* 0\.02/);
});

test("dxvk-guest-runner.c scans up to 2048 kmsg records and SIGKILL-escalates lingering app_pid on stall/timeout", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /for \(int i = 0; i < 2048 && matches < 10; \+\+i\)/);
  assert.match(src, /DXVK_RUNNER_STALL_EARLY_EXIT[\s\S]*?log_meminfo_line\("DXVK_MEMINFO"\)/);
  const sigkillCalls = src.match(/kill\(app_pid, SIGKILL\);/g) || [];
  assert.equal(sigkillCalls.length, 2);
});

test("dxvk-guest-runner.c gates sleep2 on saw_work_area or (saw_rpcss && !wait_work_area) and initializes EXPLORER_STAGE timing", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /const int wait_work_area = wait_work_area_env\s*\?\s*env_flag_enabled\("DXVK_EXPLORER_WAIT_WORK_AREA"\)\s*:\s*\(strcmp\(profile->name, "startup-split"\) == 0\);/,
  );
  assert.match(
    src,
    /if \(saw_work_area \|\| \(saw_rpcss && !wait_work_area\)\) \{[\s\S]*?reason=desktop-loop[\s\S]*?reason=rpcss[\s\S]*?explorer_is_sleeping\(\)[\s\S]*?reason=sleep2/,
  );
  assert.match(
    src,
    /g_explorer_t0_ms = \(long long\)exp_t0\.tv_sec \* 1000LL \+ \(long long\)exp_t0\.tv_nsec \/ 1000000LL;\s*g_explorer_stage_mask = 0;/,
  );
});

test("cleanup_children_and_sockets terminates lingering wineserver (g_ws_pid) and detaches /run/user/0/wine", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /static pid_t g_ws_pid = -1;/);
  assert.match(src, /int need_ws = \(g_ws_pid > 0 && waitpid\(g_ws_pid, &st, WNOHANG\) == 0\);/);
  assert.match(src, /if \(need_ws\) kill\(g_ws_pid, SIGTERM\);/);
  assert.match(src, /if \(need_ws && waitpid\(g_ws_pid, &st, WNOHANG\) == 0\)\s*\{\s*kill\(g_ws_pid, SIGKILL\);/);
  assert.match(src, /g_ws_pid = -1;\s*\(void\)umount2\("\/run\/user\/0\/wine", MNT_DETACH\);/);
  assert.match(src, /if \(ws_pid > 0\) \{\s*g_ws_pid = ws_pid;/);
});

test("dxvk-guest-runner.c emits distinct EXPLORER_STAGE bitmasks and sub-second sleep2 polling without extra delay", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /if \(\(g_explorer_stage_mask & bit\) != 0 \|\| g_explorer_t0_ms < 0\) return;/);
  const expectedStages = [
    ["1u << 0", "rpcss"],
    ["1u << 1", "display_settings"],
    ["1u << 2", "work_area"],
    ["1u << 3", "desktop_loop"],
    ["1u << 4", "ready"],
  ];
  for (const [bit, stage] of expectedStages) {
    assert.match(src, new RegExp(`log_explorer_stage_once\\(${bit},\\s*"${stage}"\\)`));
  }
  assert.match(
    src,
    /long long sleep_ms = \(long long\)\(now\.tv_sec - sleep_t0\.tv_sec\) \* 1000LL \+\s*\(long long\)\(now\.tv_nsec - sleep_t0\.tv_nsec\) \/ 1000000LL;\s*if \(sleep_ms >= 2000\)/,
  );
  assert.match(src, /if \(e >= 720\) \{\s*log_line\("DXVK_EXPLORER_READY=0 timeout=%ds saw_work_area=%d", e, saw_work_area\);\s*break;\s*\}\s*usleep\(20000\);/);
});

test("dxvk-guest-runner.c flushes log_line/pipes before DXVK_TIMING and DXVK_RUNNER_PASS across all profiles", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /if \(g_console_fd >= 0\) \{\s*\(void\)!write\(g_console_fd, buf, \(size_t\)n\);\s*\} else \{\s*fwrite\(buf, 1, \(size_t\)n, stderr\);\s*fflush\(stderr\);\s*\}/,
  );
  const timingCalls = src.match(/log_line\("DXVK_TIMING xwayland_s=%\.3f explorer_s=%\.3f app_s=%\.3f"/g) || [];
  assert.equal(timingCalls.length, 4, "expected DXVK_TIMING on startup-split, stall, timeout, and main app exit");
  assert.match(
    src,
    /runner_pass:\s*log_line\("DXVK_RUNNER_PASS"\);\s*fputs\("DXVK_RUNNER_PASS\\n", stdout\);\s*fflush\(stdout\);\s*return 0;/,
  );
});

test("dxvk-guest-runner.c fires EXPLORER_STAGE=ready on desktop-loop/sleep2 and keeps startup-split pe_noop->pe_win transition sleep-free", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  for (const reason of ["desktop-loop", "rpcss", "sleep2"]) {
    assert.match(
      src,
      new RegExp(`reason=${reason}[^;]*;\\s*explorer_ready = 1;\\s*break;`),
    );
  }
  assert.match(
    src,
    /if \(explorer_ready\) \{\s*log_explorer_stage_once\(1u << 4, "ready"\);\s*\}/,
  );
  assert.match(
    src,
    /log_meminfo_line\("DXVK_MEMINFO_BASELINE"\);\s*if \(strcmp\(profile->name, "startup-split"\) == 0\)/,
  );
  const passBlock = src.match(/runner_pass:[\s\S]*?return 0;/);
  assert.ok(passBlock, "expected runner_pass block");
  assert.doesNotMatch(passBlock[0], /usleep\(/);
});

test("dxvk-guest-runner.c retries EINTR in stream_pipe and probe_pipe reads and guards null/closed pipe_reader", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  const streamFn = src.match(/static void stream_pipe\([\s\S]*?\n\}/);
  assert.ok(streamFn, "expected stream_pipe definition");
  assert.match(streamFn[0], /if \(!pr \|\| pr->fd < 0\) return;/);
  assert.match(streamFn[0], /if \(n < 0\) \{\s*if \(errno == EINTR\) continue;\s*break;\s*\}/);
  assert.match(src, /static void flush_pipe_reader\([^)]*\)\s*\{\s*if \(!pr\) return;\s*if \(pr->fd >= 0\) stream_pipe\(/);
  assert.match(src, /pn = read\(probe_pipe\[0\], pbuf, sizeof\(pbuf\) - 1\);\s*if \(pn < 0\) \{\s*if \(errno == EINTR\) continue;\s*break;\s*\}/);
});

test("dxvk-guest-runner.c closes pipe readers on exit/stall and guards fork() < 0 against waitpid(-1)", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /static void close_pipe_reader\(struct pipe_reader\* pr\)/);
  assert.match(src, /if \(probe_pid < 0\) \{\s*close\(probe_pipe\[0\]\);/);
  assert.match(src, /if \(sp_pid < 0\) \{\s*close\(sp_pipe\[0\]\);/);
  assert.match(src, /if \(app_pid < 0\) \{\s*close\(app_pipe\[0\]\);/);
  assert.match(src, /close_pipe_reader\(&app_reader\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);/);
});

test("dxvk-guest-runner.c emits EXPLORER_STAGE unconditionally under fast-boot (-all,trace+explorer)", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /setenv\("WINEDEBUG", debug_mode \? "err\+all,warn\+x11drv,trace\+explorer" : "-all,trace\+explorer", 1\);[\s\S]*?exec_wine_pe\("C:\\\\windows\\\\system32\\\\explorer\.exe", "\/desktop", 1\);/,
  );
  const stageFn = src.match(/static void log_explorer_stage_once\([\s\S]*?\n\}/);
  assert.ok(stageFn, "expected log_explorer_stage_once definition");
  assert.doesNotMatch(stageFn[0], /debug_mode/);
  assert.match(stageFn[0], /log_line\("EXPLORER_STAGE=%s dt_ms=%lld", stage, now_ms - g_explorer_t0_ms\);/);
});

test("dxvk-guest-runner.c guards log_meminfo_line, breaks early on MemTotal+MemAvailable, and formats DXVK_APP_EXIT/DXVK_TIMING", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  const memFn = src.match(/static void log_meminfo_line\([\s\S]*?\n\}/);
  assert.ok(memFn, "expected log_meminfo_line definition");
  assert.match(memFn[0], /if \(!tag\) return;/);
  assert.match(memFn[0], /char mem_total\[256\] = "unknown";\s*char mem_avail\[256\] = "unknown";/);
  assert.match(memFn[0], /if \(saw_total && saw_avail\) break;/);
  assert.match(memFn[0], /log_line\("%s MemTotal=%s MemAvailable=%s", tag, mem_total, mem_avail\);/);
  assert.match(src, /log_line\("DXVK_APP_EXIT=0 elapsed=%ds", \(int\)split_app_s\);/);
  assert.match(src, /log_line\("DXVK_APP_EXIT=%d elapsed=%ds raw_st=0x%x", app_status, elapsed, \(unsigned int\)st\);/);
});

test("dxvk-guest-runner.c closes all pipe readers on DXVK_RUNNER_TIMEOUT and escalates startup-split timeout to SIGKILL", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /DXVK_RUNNER_TIMEOUT elapsed=%ds timeout_s=%d[\s\S]*?kill\(app_pid, SIGKILL\);[\s\S]*?cleanup_children_and_sockets\(exp_pid, xw_pid\);\s*close_pipe_reader\(&app_reader\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);[\s\S]*?reason=timeout[\s\S]*?return 124;/,
  );
  assert.match(
    src,
    /kill\(sp_pid, SIGTERM\);[\s\S]*?kill\(sp_pid, SIGKILL\);[\s\S]*?DXVK_SPLIT_TIMEOUT[\s\S]*?split_rc = 124;/,
  );
});

test("dxvk-guest-runner.c logs EXPLORER_STAGE launch, first_trace, and desktop_create milestones before display_settings", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /g_explorer_t0_ms = \(long long\)exp_t0\.tv_sec \* 1000LL \+ \(long long\)exp_t0\.tv_nsec \/ 1000000LL;\s*g_explorer_stage_mask = 0;\s*log_explorer_stage_once\(1u << 5, "launch"\);/,
  );
  assert.match(
    src,
    /if \(is_explorer\) \{\s*log_explorer_stage_once\(1u << 6, "first_trace"\);[\s\S]*?if \(is_trace_explorer\) \{\s*if \(strstr\(line, "manage_desktop"\) \|\| strstr\(line, "desktop_wnd_proc"\)\) \{\s*log_explorer_stage_once\(1u << 7, "desktop_create"\);\s*\}/,
  );
});

test("dxvk-guest-runner.c assigns unique bitmasks to all 10 EXPLORER_STAGE stages and guards exp_pid < 0", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  const matches = [...src.matchAll(/log_explorer_stage_once\((1u << \d+),\s*"([^"]+)"\)/g)];
  assert.equal(matches.length, 10);
  const bits = new Set(matches.map((m) => m[1]));
  const stages = new Set(matches.map((m) => m[2]));
  assert.equal(bits.size, 10, "every EXPLORER_STAGE must use a distinct bit");
  assert.equal(stages.size, 10, "every EXPLORER_STAGE name must be unique");
  assert.match(src, /if \(exp_pid < 0\) \{\s*close\(exp_pipe\[0\]\);/);
});

test("dxvk-guest-runner.c guards xw_pid < 0 and logs DXVK_WINESERVER_STAGE=ready dt_ms from wineserver fork", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /if \(xw_pid < 0\) \{\s*close\(xw_pipe\[0\]\);/);
  assert.match(src, /if \(ws_pid > 0\) \{\s*g_ws_pid = ws_pid;\s*clock_gettime\(CLOCK_MONOTONIC, &ws_launch_t0\);/);
  assert.match(src, /log_line\("DXVK_WINESERVER_STAGE=ready dt_ms=%lld", ws_total_ms\);/);
});

test("dxvk-guest-runner.c guards rb_pid < 0, closes startup-split pipe readers, and covers x86_64/wasm64 wineserver stage", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /if \(rb_pid < 0\) \{\s*close\(rb_pipe\[0\]\);/);
  assert.match(
    src,
    /STARTUP_SPLIT_OK=1[\s\S]*?cleanup_children_and_sockets\(exp_pid, xw_pid\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*goto runner_pass;/,
  );
  assert.match(
    src,
    /STARTUP_SPLIT_OK=0[\s\S]*?cleanup_children_and_sockets\(exp_pid, xw_pid\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*return split_rc != 0 \? split_rc : 2;/,
  );
  assert.match(
    src,
    /if \(has_local_wasm64\) \{\s*execl\("\/usr\/local\/bin\/wineserver-wasm64",[\s\S]*?execl\("\/usr\/lib\/wine\/wineserver64",[\s\S]*?DXVK_WINESERVER_STAGE=ready dt_ms=%lld/,
  );
});

test("dxvk-guest-runner.c suppresses EXPLORER_STAGE after ready and supports opt-in x11drv_init tracing", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  const stageFn = src.match(/static void log_explorer_stage_once\([\s\S]*?\n\}/);
  assert.ok(stageFn, "expected log_explorer_stage_once definition");
  assert.match(stageFn[0], /if \(\(g_explorer_stage_mask & \(1u << 4\)\) != 0\) return;/);
  assert.match(
    src,
    /env_flag_enabled\("DXVK_EXPLORER_X11_TRACE"\) \|\| access\("\/etc\/fex-explorer-x11-trace", F_OK\) == 0/,
  );
  assert.match(src, /"-all,trace\+explorer,trace\+x11drv"/);
  assert.match(src, /if \(is_trace_x11drv\) log_explorer_stage_once\(1u << 8, "x11drv_init"\);/);
});

test("dxvk-guest-runner.c flushes exp_reader on explorer-exited and keeps sleep2/ready ordering invariants", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /if \(waitpid\(exp_pid, &exp_st, WNOHANG\) == exp_pid\) \{\s*flush_pipe_reader\(&exp_reader, "EXPLORER", &saw_work_area, &saw_rpcss, 0\);\s*log_line\("DXVK_EXPLORER_READY=0 reason=explorer-exited/,
  );
  assert.match(
    src,
    /if \(saw_work_area \|\| \(saw_rpcss && !wait_work_area\)\) \{[\s\S]*?if \(g_saw_desktop_msg_loop\) \{[\s\S]*?reason=desktop-loop[\s\S]*?if \(explorer_is_sleeping\(\)\) \{[\s\S]*?sleep_ms >= 2000[\s\S]*?reason=sleep2[\s\S]*?if \(explorer_ready\) \{\s*log_explorer_stage_once\(1u << 4, "ready"\);/,
  );
});

test("dxvk-guest-runner.c scopes explorer stages to trace:explorer: and logs systray_init", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /const int is_trace_explorer = \(is_explorer && strstr\(line, "trace:explorer:"\) != NULL\);/);
  assert.match(src, /const int is_trace_x11drv = \(is_explorer && strstr\(line, "trace:x11drv:"\) != NULL\);/);
  assert.match(
    src,
    /if \(strstr\(line, "initialize_systray"\) \|\| strstr\(line, "systray"\)\) \{\s*log_explorer_stage_once\(1u << 9, "systray_init"\);\s*\}/,
  );
});

test("dxvk-guest-runner.c closes pipe readers on missing-pe/pipe-app errors, flushes ws_reader in startup-split, and zero-inits run_sock", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /char run_sock\[512\] = \{0\};/);
  assert.match(
    src,
    /reason=missing-pe[\s\S]*?cleanup_children_and_sockets\(exp_pid, xw_pid\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*return 2;/,
  );
  assert.match(
    src,
    /if \(waitpid\(sp_pid, &st, WNOHANG\) == sp_pid\) \{[\s\S]*?if \(ws_reader\.fd >= 0\) flush_pipe_reader\(&ws_reader, "WINESERVER", NULL, NULL, 0\);/,
  );
  assert.match(
    src,
    /if \(pipe2\(app_pipe, O_NONBLOCK\) != 0\) \{[\s\S]*?cleanup_children_and_sockets\(exp_pid, xw_pid\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*log_line\("DXVK_RUNNER_FAIL reason=pipe-app"\);/,
  );
});

test("dxvk-guest-runner.c closes pipe readers on xwayland/pipe-explorer/wine-not-ready errors and SIGKILL-escalates probe timeout", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(
    src,
    /cleanup_children_and_sockets\(-1, xw_pid\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*log_line\("DXVK_RUNNER_FAIL reason=xwayland-exited/,
  );
  assert.match(
    src,
    /cleanup_children_and_sockets\(-1, xw_pid\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*log_line\("DXVK_RUNNER_FAIL reason=xwayland-socket-timeout"\);/,
  );
  assert.match(
    src,
    /cleanup_children_and_sockets\(-1, xw_pid\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*log_line\("DXVK_RUNNER_FAIL reason=pipe-explorer"\);/,
  );
  assert.match(
    src,
    /if \(ws_reader\.fd >= 0\) flush_pipe_reader\(&ws_reader, "WINESERVER", NULL, NULL, 0\);\s*cleanup_children_and_sockets\(exp_pid, xw_pid\);\s*close_pipe_reader\(&exp_reader\);\s*close_pipe_reader\(&xw_reader\);\s*close_pipe_reader\(&ws_reader\);\s*log_line\("DXVK_RUNNER_FAIL reason=wine-not-ready"\);/,
  );
  assert.match(
    src,
    /WINE_READY_PROBE_DONE exit=timeout[\s\S]*?kill\(probe_pid, SIGKILL\);/,
  );
});

test("dxvk-guest-runner.c uses O(1) has_wineserver_socket_fast and adaptive 5ms->20ms socket-wait polling", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /static int has_wineserver_socket_fast\(/);
  assert.match(src, /usleep\(xwayland_s < 1\.0 \? 5000 : 20000\);/);
  assert.match(src, /usleep\(ws_elapsed_s < 1\.0 \? 5000 : 20000\);/);
  const preStatIdx = src.indexOf("stat(\"/tmp/wineprefix\", &wp_st)");
  const wsLoopIdx = src.indexOf("while (!ws_ready)");
  assert.notEqual(preStatIdx, -1);
  assert.notEqual(wsLoopIdx, -1);
  assert.ok(preStatIdx < wsLoopIdx, "expected_server_dir stat must precede while (!ws_ready)");
});

test("dxvk-guest-runner.c matches custom-app PE basename, logs wchan in WOW64-CHILD, and inspects timeout diag dirs", () => {
  const src = fs.readFileSync(GUEST_RUNNER_C, "utf8");
  assert.match(src, /set_custom_app_match_from_pe\(target_pe\);/);
  assert.match(src, /strcasestr_ascii\(comm, g_custom_app_match\)/);
  assert.match(src, /\/proc\/%d\/task\/%s\/wchan/);
  assert.match(src, /\[WOW64-CHILD t=%ds\] pid=%d tid=%d st=%c comm=%s stime=%llu d_stime=%llu wchan=%s/);
  assert.match(src, /dump_custom_app_diag_dirs\(\);/);
  assert.match(src, /\[CUSTOM-DIAG-DIR\] dir=%s entry=%s/);
});
