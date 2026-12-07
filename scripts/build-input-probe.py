#!/usr/bin/env python3
import argparse
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import tempfile

KERNEL32_DEF = """LIBRARY KERNEL32.dll
EXPORTS
  ExitProcess
  FlushFileBuffers
  GetCurrentProcess
  GetModuleHandleA
  GetStdHandle
  GetTickCount64
  Sleep
  TerminateProcess
  WriteFile
"""

USER32_DEF = """LIBRARY USER32.dll
EXPORTS
  CreateWindowExA
  DefWindowProcA
  DestroyWindow
  DispatchMessageA
  PeekMessageA
  PostMessageA
  RegisterClassExA
  SetFocus
  SetForegroundWindow
  ShowWindow
  TranslateMessage
  UpdateWindow
"""

INPUT_PROBE_C = r"""#include <stddef.h>
#include <stdint.h>

#ifndef INPUT_PROBE_HOLD_MS
#define INPUT_PROBE_HOLD_MS 0
#endif

#ifndef INPUT_PROBE_SELF_POST
#define INPUT_PROBE_SELF_POST 1
#endif

#ifndef INPUT_PROBE_TIMEOUT_MS
#define INPUT_PROBE_TIMEOUT_MS 15000
#endif

typedef int32_t BOOL;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM;
typedef intptr_t LRESULT;
typedef void* HANDLE;
typedef void* HINSTANCE;
typedef void* HWND;
typedef void* HICON;
typedef void* HCURSOR;
typedef void* HBRUSH;
typedef void* HMENU;
typedef const char* LPCSTR;

typedef struct {
  int32_t x;
  int32_t y;
} POINT;

typedef struct {
  HWND hwnd;
  UINT message;
  WPARAM wParam;
  LPARAM lParam;
  DWORD time;
  POINT pt;
} MSG;

typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);

typedef struct {
  UINT cbSize;
  UINT style;
  WNDPROC lpfnWndProc;
  int cbClsExtra;
  int cbWndExtra;
  HINSTANCE hInstance;
  HICON hIcon;
  HCURSOR hCursor;
  HBRUSH hbrBackground;
  LPCSTR lpszMenuName;
  LPCSTR lpszClassName;
  HICON hIconSm;
} WNDCLASSEXA;

__declspec(dllimport) void ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE GetCurrentProcess(void);
__declspec(dllimport) HINSTANCE GetModuleHandleA(LPCSTR lpModuleName);
__declspec(dllimport) HANDLE GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) uint64_t GetTickCount64(void);
__declspec(dllimport) void Sleep(DWORD dwMilliseconds);
__declspec(dllimport) BOOL TerminateProcess(HANDLE hProcess, UINT uExitCode);
__declspec(dllimport) BOOL WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

__declspec(dllimport) WORD RegisterClassExA(const WNDCLASSEXA* lpwcx);
__declspec(dllimport) HWND CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void* lpParam);
__declspec(dllimport) LRESULT DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) BOOL DestroyWindow(HWND hWnd);
__declspec(dllimport) BOOL PeekMessageA(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg);
__declspec(dllimport) BOOL PostMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) HWND SetFocus(HWND hWnd);
__declspec(dllimport) BOOL SetForegroundWindow(HWND hWnd);
__declspec(dllimport) BOOL ShowWindow(HWND hWnd, int nCmdShow);
__declspec(dllimport) BOOL TranslateMessage(const MSG* lpMsg);
__declspec(dllimport) BOOL UpdateWindow(HWND hWnd);
__declspec(dllimport) LRESULT DispatchMessageA(const MSG* lpMsg);

void* memset(void* dst, int c, size_t n) {
  volatile unsigned char* p = (volatile unsigned char*)dst;
  for (size_t i = 0; i < n; ++i) {
    p[i] = (unsigned char)c;
  }
  return dst;
}

static void print_lit(const char* msg, DWORD len) {
  HANDLE h = GetStdHandle((DWORD)-11);
  DWORD written = 0;
  WriteFile(h, msg, len, &written, NULL);
  FlushFileBuffers(h);
}

static volatile int g_got_keydown = 0;
static volatile int g_got_mousemove = 0;
static volatile int g_got_lbuttondown = 0;

static LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == 0x0100u /* WM_KEYDOWN */) {
    if (!g_got_keydown) {
      g_got_keydown = 1;
      static const char m[] = "INPUT_KEY_OK\n";
      print_lit(m, (DWORD)(sizeof(m) - 1));
    }
    return 0;
  }
  if (msg == 0x0200u /* WM_MOUSEMOVE */) {
    if (!g_got_mousemove) {
      g_got_mousemove = 1;
      static const char m[] = "INPUT_MOUSE_MOVE_OK\n";
      print_lit(m, (DWORD)(sizeof(m) - 1));
    }
    return 0;
  }
  if (msg == 0x0201u /* WM_LBUTTONDOWN */ || msg == 0x0202u /* WM_LBUTTONUP */) {
    if (!g_got_lbuttondown) {
      g_got_lbuttondown = 1;
      static const char m[] = "INPUT_MOUSE_CLICK_OK\n";
      print_lit(m, (DWORD)(sizeof(m) - 1));
    }
    return 0;
  }
  return DefWindowProcA(hwnd, msg, wp, lp);
}

void mainCRTStartup(void) {
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexInputProbeWnd";

  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = 0x0003u; /* CS_HREDRAW | CS_VREDRAW */
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) {
    static const char fail_msg[] = "INPUT_PROBE_FAIL=register\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }

  HWND hwnd = CreateWindowExA(
      0x00000008u, /* WS_EX_TOPMOST */
      cls_name, "FEX Input Probe",
      0x90000000u, /* WS_POPUP | WS_VISIBLE */
      0, 0, 640, 480,
      NULL, NULL, hinst, NULL);
  if (!hwnd) {
    static const char fail_msg[] = "INPUT_PROBE_FAIL=createwin\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  ShowWindow(hwnd, 1);
  UpdateWindow(hwnd);
  SetForegroundWindow(hwnd);
  SetFocus(hwnd);

#if INPUT_PROBE_SELF_POST
  PostMessageA(hwnd, 0x0100u /* WM_KEYDOWN */, (WPARAM)0x41u, (LPARAM)1);
  PostMessageA(hwnd, 0x0200u /* WM_MOUSEMOVE */, (WPARAM)0, (LPARAM)((48u << 16) | 64u));
  PostMessageA(hwnd, 0x0201u /* WM_LBUTTONDOWN */, (WPARAM)1u, (LPARAM)((48u << 16) | 64u));

  MSG msg;
  for (int iter = 0; iter < 64 && (!g_got_keydown || !g_got_mousemove || !g_got_lbuttondown); ++iter) {
    while (PeekMessageA(&msg, hwnd, 0, 0, 1 /* PM_REMOVE */)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
  }
#else
  static const char ready_msg[] = "INPUT_PROBE_READY\n";
  print_lit(ready_msg, (DWORD)(sizeof(ready_msg) - 1));
  const uint64_t start_ms = GetTickCount64();
  MSG msg;
  while (!g_got_keydown || !g_got_mousemove || !g_got_lbuttondown) {
    while (PeekMessageA(&msg, NULL, 0, 0, 1 /* PM_REMOVE */)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
    if (g_got_keydown && g_got_mousemove && g_got_lbuttondown) break;
    if ((GetTickCount64() - start_ms) >= (uint64_t)INPUT_PROBE_TIMEOUT_MS) break;
    Sleep(10);
  }
#endif

  DestroyWindow(hwnd);

  if (!g_got_keydown || !g_got_mousemove || !g_got_lbuttondown) {
    char state_msg[] = "INPUT_PROBE_STATE=key:0,move:0,click:0\n";
    if (g_got_keydown) state_msg[22] = '1';
    if (g_got_mousemove) state_msg[29] = '1';
    if (g_got_lbuttondown) state_msg[37] = '1';
    print_lit(state_msg, (DWORD)(sizeof(state_msg) - 1));
    static const char fail_msg[] = "INPUT_PROBE_FAIL=timeout\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }

  static const char ok_msg[] = "INPUT_PROBE_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#if INPUT_PROBE_HOLD_MS > 0
  Sleep((DWORD)INPUT_PROBE_HOLD_MS);
#endif
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
"""


def find_tool(label: str, names: tuple[str, ...], fallbacks: tuple[str, ...] = (), env_var: str = "") -> str:
    if env_var:
        override = os.environ.get(env_var, "").strip()
        if override:
            if pathlib.Path(override).is_file() and os.access(override, os.X_OK):
                return override
            raise RuntimeError(f"{label} not found or not executable: {override}")
    for name in names:
        p = shutil.which(name)
        if p:
            return p
    for fb in fallbacks:
        if pathlib.Path(fb).is_file() and os.access(fb, os.X_OK):
            return fb
    raise RuntimeError(f"{label} not found (tried {', '.join(names)})")


def verify_pe64_header(data: bytes) -> None:
    """Validate that generated bytes form a Win64 AMD64 PE32+ (0x8664 / 0x020b) image."""
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise RuntimeError("Generated executable is missing MZ DOS header")
    e_lfanew = int.from_bytes(data[0x3C:0x40], "little")
    if e_lfanew < 0x40 or e_lfanew + 94 > len(data):
        raise RuntimeError(f"Generated executable has invalid e_lfanew offset: {e_lfanew}")
    if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise RuntimeError("Generated executable is missing PE signature")
    machine = int.from_bytes(data[e_lfanew + 4 : e_lfanew + 6], "little")
    if machine != 0x8664:
        raise RuntimeError(f"Expected PE32+ AMD64 machine 0x8664, got 0x{machine:04x}")
    opt_magic = int.from_bytes(data[e_lfanew + 24 : e_lfanew + 26], "little")
    if opt_magic != 0x020B:
        raise RuntimeError(f"Expected PE32+ optional magic 0x020b, got 0x{opt_magic:04x}")
    subsystem = int.from_bytes(data[e_lfanew + 24 + 68 : e_lfanew + 24 + 70], "little")
    if subsystem != 3:
        raise RuntimeError(f"Expected WINDOWS_CUI subsystem 3, got {subsystem}")


def main() -> None:
    parser = argparse.ArgumentParser(description="Build standalone Win64 Win32 input event-loop probe PE32+ executable")
    parser.add_argument("--output", required=True, help="Output .exe path")
    parser.add_argument("--hold-ms", type=int, default=0, help="Sleep N ms after INPUT_PROBE_OK before exiting")
    parser.add_argument("--external", action="store_true", help="Wait for external WM_KEYDOWN/WM_MOUSEMOVE/WM_LBUTTONDOWN instead of self-posting")
    parser.add_argument("--timeout-ms", type=int, default=None, help="Timeout in ms when --external is used (default: 45000 with --external, 15000 otherwise; >= 100)")
    parser.add_argument("--dry-run", action="store_true", help="Plan build and emit manifest without invoking clang/lld-link or writing .exe")
    parser.add_argument("--manifest-out", default="", help="Optional JSON manifest output path")
    args = parser.parse_args()
    if not str(args.output).strip():
        parser.error("--output must be non-empty")
    if args.manifest_out and not str(args.manifest_out).strip():
        parser.error("--manifest-out must be non-empty when provided")
    if args.timeout_ms is None:
        args.timeout_ms = 45000 if args.external else 15000
    if args.hold_ms < 0 or args.hold_ms > 0xFFFFFFFF:
        parser.error("--hold-ms must be between 0 and 4294967295")
    if args.timeout_ms < 100 or args.timeout_ms > 0xFFFFFFFF:
        parser.error("--timeout-ms must be between 100 and 4294967295")

    out_path = pathlib.Path(args.output).resolve()
    if out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    manifest_path = pathlib.Path(args.manifest_out).resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if manifest_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {manifest_path}")

    defines = {
        "INPUT_PROBE_HOLD_MS": int(args.hold_ms),
        "INPUT_PROBE_SELF_POST": 0 if args.external else 1,
        "INPUT_PROBE_TIMEOUT_MS": int(args.timeout_ms),
    }

    out_bytes: bytes | None = None
    if not args.dry_run:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        clang = find_tool("clang", ("clang",), ("/usr/bin/clang",), env_var="CLANG")
        lld_link = find_tool("lld-link", ("lld-link",), ("/usr/bin/lld-link",), env_var="LLD_LINK")
        dlltool = find_tool("llvm-dlltool", ("llvm-dlltool", "llvm-dlltool-18", "llvm-dlltool-22"), env_var="LLVM_DLLTOOL")

        with tempfile.TemporaryDirectory(prefix="input-probe-") as tmp:
            tmp_dir = pathlib.Path(tmp)
            src_path = tmp_dir / "input_probe.c"
            k32_def = tmp_dir / "kernel32.def"
            u32_def = tmp_dir / "user32.def"
            k32_lib = tmp_dir / "kernel32.lib"
            u32_lib = tmp_dir / "user32.lib"
            obj_path = tmp_dir / "input_probe.obj"

            src_path.write_text(INPUT_PROBE_C, encoding="utf-8")
            k32_def.write_text(KERNEL32_DEF, encoding="utf-8")
            u32_def.write_text(USER32_DEF, encoding="utf-8")

            subprocess.run([dlltool, "-m", "i386:x86-64", "-d", str(k32_def), "-l", str(k32_lib)], check=True)
            subprocess.run([dlltool, "-m", "i386:x86-64", "-d", str(u32_def), "-l", str(u32_lib)], check=True)

            compile_cmd = [
                clang,
                "--target=x86_64-pc-windows-msvc",
                "-O2",
                "-ffreestanding",
                "-funwind-tables",
                "-fno-stack-protector",
                "-mno-stack-arg-probe",
                f"-DINPUT_PROBE_HOLD_MS={defines['INPUT_PROBE_HOLD_MS']}",
                f"-DINPUT_PROBE_SELF_POST={defines['INPUT_PROBE_SELF_POST']}",
                f"-DINPUT_PROBE_TIMEOUT_MS={defines['INPUT_PROBE_TIMEOUT_MS']}",
                "-c",
                str(src_path),
                "-o",
                str(obj_path),
            ]
            subprocess.run(compile_cmd, check=True)

            staged_out = tmp_dir / "input_probe.exe"
            link_cmd = [
                lld_link,
                "/Brepro",
                "/subsystem:console",
                "/entry:mainCRTStartup",
                "/nodefaultlib",
                "/stack:0x200000,0x20000",
                f"/out:{staged_out}",
                str(obj_path),
                str(k32_lib),
                str(u32_lib),
            ]
            subprocess.run(link_cmd, check=True)

            out_bytes = staged_out.read_bytes()
            verify_pe64_header(out_bytes)

        fd, tmp_out_name = tempfile.mkstemp(prefix=".input-probe-", dir=out_path.parent)
        tmp_out = pathlib.Path(tmp_out_name)
        try:
            with os.fdopen(fd, "wb") as handle:
                handle.write(out_bytes)
            os.replace(tmp_out, out_path)
        except BaseException:
            tmp_out.unlink(missing_ok=True)
            raise

    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest = {
            "format": "PE32+",
            "machine": "AMD64",
            "subsystem": "WINDOWS_CUI",
            "entryPoint": "mainCRTStartup",
            "marker": "INPUT_PROBE_OK",
            "markers": ["INPUT_KEY_OK", "INPUT_MOUSE_MOVE_OK", "INPUT_MOUSE_CLICK_OK", "INPUT_PROBE_OK"],
            "external": bool(args.external),
            "timeoutMs": int(args.timeout_ms),
            "holdMs": int(args.hold_ms),
            "defines": defines,
            "events": ["WM_KEYDOWN", "WM_MOUSEMOVE", "WM_LBUTTONDOWN"],
            "dryRun": bool(args.dry_run),
            "output": str(out_path),
            "sizeBytes": 0 if out_bytes is None else len(out_bytes),
            "sha256": None if out_bytes is None else hashlib.sha256(out_bytes).hexdigest(),
        }
        manifest_payload = json.dumps(manifest, indent=2) + "\n"
        fd, tmp_m_name = tempfile.mkstemp(prefix=f".{manifest_path.name}.tmp.", dir=manifest_path.parent)
        tmp_manifest = pathlib.Path(tmp_m_name)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                fh.write(manifest_payload)
            os.replace(tmp_manifest, manifest_path)
        except BaseException:
            tmp_manifest.unlink(missing_ok=True)
            raise


if __name__ == "__main__":
    main()
