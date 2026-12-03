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
  ExitProcess@4
  FlushFileBuffers@4
  GetCurrentProcess@0
  GetModuleHandleA@4
  GetProcAddress@8
  GetStdHandle@4
  LoadLibraryA@4
  TerminateProcess@8
  WriteFile@20
"""

USER32_DEF = """LIBRARY USER32.dll
EXPORTS
  CreateWindowExA@48
  DefWindowProcA@16
  DestroyWindow@4
  RegisterClassExA@4
"""

PROBE_C = r"""#include <stddef.h>
#include <stdint.h>

#ifndef WOW64_GUI
#define WOW64_GUI 0
#endif

#ifndef WOW64_D3D9
#define WOW64_D3D9 0
#endif

#ifndef WOW64_D3D11
#define WOW64_D3D11 0
#endif

typedef int32_t HRESULT;
typedef int32_t BOOL;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM;
typedef intptr_t LRESULT;
typedef void* HANDLE;
typedef void* HMODULE;
typedef void* HINSTANCE;
typedef void* HWND;
typedef void* HICON;
typedef void* HCURSOR;
typedef void* HBRUSH;
typedef void* HMENU;
typedef const char* LPCSTR;

__declspec(dllimport) void __stdcall ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL __stdcall FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE __stdcall GetCurrentProcess(void);
__declspec(dllimport) HINSTANCE __stdcall GetModuleHandleA(LPCSTR lpModuleName);
__declspec(dllimport) void* __stdcall GetProcAddress(HMODULE hModule, LPCSTR lpProcName);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) HMODULE __stdcall LoadLibraryA(LPCSTR lpLibFileName);
__declspec(dllimport) BOOL __stdcall TerminateProcess(HANDLE hProcess, UINT uExitCode);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

#if WOW64_D3D9
typedef struct IDirect3D9 IDirect3D9;
typedef struct IDirect3D9Vtbl {
  HRESULT (__stdcall *QueryInterface)(IDirect3D9*, const void*, void**);
  uint32_t (__stdcall *AddRef)(IDirect3D9*);
  uint32_t (__stdcall *Release)(IDirect3D9*);
} IDirect3D9Vtbl;
struct IDirect3D9 {
  const IDirect3D9Vtbl* lpVtbl;
};
typedef IDirect3D9* (__stdcall *PFN_Direct3DCreate9)(UINT SDKVersion);
#endif

#if WOW64_D3D11
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;
typedef struct IUnknown32Vtbl {
  HRESULT (__stdcall *QueryInterface)(void*, const void*, void**);
  uint32_t (__stdcall *AddRef)(void*);
  uint32_t (__stdcall *Release)(void*);
} IUnknown32Vtbl;
struct ID3D11Device { const IUnknown32Vtbl* lpVtbl; };
struct ID3D11DeviceContext { const IUnknown32Vtbl* lpVtbl; };
typedef HRESULT (__stdcall *PFN_D3D11CreateDevice)(
    void* pAdapter,
    UINT DriverType,
    HMODULE Software,
    UINT Flags,
    const UINT* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    ID3D11Device** ppDevice,
    UINT* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext);
#endif

#if WOW64_GUI
typedef LRESULT (__stdcall *WNDPROC)(HWND, UINT, WPARAM, LPARAM);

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

__declspec(dllimport) WORD __stdcall RegisterClassExA(const WNDCLASSEXA* lpwcx);
__declspec(dllimport) HWND __stdcall CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void* lpParam);
__declspec(dllimport) LRESULT __stdcall DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) BOOL __stdcall DestroyWindow(HWND hWnd);

void* memset(void* dst, int c, size_t n) {
  volatile unsigned char* p = (volatile unsigned char*)dst;
  for (size_t i = 0; i < n; ++i) {
    p[i] = (unsigned char)c;
  }
  return dst;
}

static LRESULT __stdcall wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  return DefWindowProcA(hwnd, msg, wp, lp);
}
#endif

static void print_lit(const char* msg, DWORD len) {
  HANDLE h = GetStdHandle((DWORD)-11);
  DWORD written = 0;
  WriteFile(h, msg, len, &written, NULL);
  FlushFileBuffers(h);
}

void mainCRTStartup(void) {
#if WOW64_GUI
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexWow64GuiProbe";
  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) {
    static const char fail_msg[] = "WOW64_GUI_PROBE_FAIL=register\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  HWND hwnd = CreateWindowExA(0, cls_name, "FEX WoW64 Probe", 0x80000000u, 0, 0, 64, 64, NULL, NULL, hinst, NULL);
  if (!hwnd) {
    static const char fail_msg[] = "WOW64_GUI_PROBE_FAIL=createwin\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  DestroyWindow(hwnd);
  static const char ok_msg[] = "WOW64_GUI_PROBE_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#elif WOW64_D3D9
  HMODULE d3d9_mod = LoadLibraryA("d3d9.dll");
  if (!d3d9_mod) {
    static const char fail_msg[] = "WOW64_D3D9_PROBE_FAIL=loadlibrary\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  PFN_Direct3DCreate9 pDirect3DCreate9 = (PFN_Direct3DCreate9)GetProcAddress(d3d9_mod, "Direct3DCreate9");
  if (!pDirect3DCreate9) {
    static const char fail_msg[] = "WOW64_D3D9_PROBE_FAIL=getproc\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  IDirect3D9* d3d9 = pDirect3DCreate9(32u);
  if (!d3d9) {
    static const char fail_msg[] = "WOW64_D3D9_PROBE_FAIL=create9\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }
  d3d9->lpVtbl->Release(d3d9);
  static const char ok_msg[] = "WOW64_D3D9_PROBE_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#elif WOW64_D3D11
  HMODULE d3d11_mod = LoadLibraryA("d3d11.dll");
  if (!d3d11_mod) {
    static const char fail_msg[] = "WOW64_D3D11_PROBE_FAIL=loadlibrary\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  PFN_D3D11CreateDevice pD3D11CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(d3d11_mod, "D3D11CreateDevice");
  if (!pD3D11CreateDevice) {
    static const char fail_msg[] = "WOW64_D3D11_PROBE_FAIL=getproc\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  const UINT feature_levels[2] = {0xb000u, 0xa000u};
  ID3D11Device* dev = NULL;
  ID3D11DeviceContext* ctx = NULL;
  UINT fl = 0;
  HRESULT hr = pD3D11CreateDevice(NULL, 1u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
  if (hr < 0) {
    hr = pD3D11CreateDevice(NULL, 5u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
  }
  if (hr < 0 || !dev || !ctx) {
    static const char fail_msg[] = "WOW64_D3D11_PROBE_FAIL=createdevice\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }
  ctx->lpVtbl->Release(ctx);
  dev->lpVtbl->Release(dev);
  static const char ok_msg[] = "WOW64_D3D11_PROBE_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#else
  static const char msg[] = "WOW64_PROBE_OK\n";
  print_lit(msg, (DWORD)(sizeof(msg) - 1));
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


def main() -> None:
    parser = argparse.ArgumentParser(description="Build standalone Win32 (i386) PE32 WoW64 probe executable")
    parser.add_argument("--output", required=True, help="Output .exe path")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--gui", action="store_true", help="Include 32-bit user32.dll RegisterClassExA/CreateWindowExA GUI probe")
    mode.add_argument("--d3d9", action="store_true", help="Include 32-bit d3d9.dll Direct3DCreate9(32) probe")
    mode.add_argument("--d3d11", action="store_true", help="Include 32-bit d3d11.dll D3D11CreateDevice probe")
    parser.add_argument("--dry-run", action="store_true", help="Plan build and emit manifest without invoking clang/lld-link or writing .exe")
    parser.add_argument("--manifest-out", default="", help="Optional JSON manifest output path")
    args = parser.parse_args()

    out_path = pathlib.Path(args.output).resolve()
    if not args.dry_run and out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    manifest_path = pathlib.Path(args.manifest_out).resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if not args.dry_run and manifest_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {manifest_path}")

    if not args.dry_run:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        clang = find_tool("clang", ("clang",), ("/usr/bin/clang",), env_var="CLANG")
        lld_link = find_tool("lld-link", ("lld-link",), ("/usr/bin/lld-link",), env_var="LLD_LINK")
        dlltool = find_tool("llvm-dlltool", ("llvm-dlltool", "llvm-dlltool-18", "llvm-dlltool-22"), env_var="LLVM_DLLTOOL")

        with tempfile.TemporaryDirectory(prefix="wow64-probe-") as tmp:
            tmp_dir = pathlib.Path(tmp)
            src_path = tmp_dir / "wow64_probe.c"
            k32_def = tmp_dir / "kernel32.def"
            k32_lib = tmp_dir / "kernel32.lib"
            obj_path = tmp_dir / "wow64_probe.obj"

            src_path.write_text(PROBE_C, encoding="utf-8")
            k32_def.write_text(KERNEL32_DEF, encoding="utf-8")

            subprocess.run([dlltool, "-m", "i386", "-k", "-d", str(k32_def), "-l", str(k32_lib)], check=True)
            libs = [str(k32_lib)]
            if args.gui:
                u32_def = tmp_dir / "user32.def"
                u32_lib = tmp_dir / "user32.lib"
                u32_def.write_text(USER32_DEF, encoding="utf-8")
                subprocess.run([dlltool, "-m", "i386", "-k", "-d", str(u32_def), "-l", str(u32_lib)], check=True)
                libs.append(str(u32_lib))

            compile_cmd = [
                clang,
                "--target=i686-pc-windows-msvc",
                "-O2",
                "-ffreestanding",
                "-fno-stack-protector",
                "-mno-stack-arg-probe",
                f"-DWOW64_GUI={1 if args.gui else 0}",
                f"-DWOW64_D3D9={1 if args.d3d9 else 0}",
                f"-DWOW64_D3D11={1 if args.d3d11 else 0}",
                "-c",
                str(src_path),
                "-o",
                str(obj_path),
            ]
            subprocess.run(compile_cmd, check=True)

            link_cmd = [
                lld_link,
                "/Brepro",
                "/machine:x86",
                "/subsystem:console",
                "/entry:mainCRTStartup",
                "/nodefaultlib",
                "/stack:0x100000,0x10000",
                f"/out:{out_path}",
                str(obj_path),
                *libs,
            ]
            subprocess.run(link_cmd, check=True)

    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        out_bytes = None if args.dry_run else out_path.read_bytes()
        manifest = {
            "format": "PE32",
            "machine": "I386",
            "machineCode": "0x014c",
            "optionalMagic": "0x10b",
            "subsystem": "WINDOWS_CUI",
            "entryPoint": "mainCRTStartup",
            "gui": bool(args.gui),
            "d3d9": bool(args.d3d9),
            "d3d11": bool(args.d3d11),
            "marker": "WOW64_GUI_PROBE_OK" if args.gui else ("WOW64_D3D9_PROBE_OK" if args.d3d9 else ("WOW64_D3D11_PROBE_OK" if args.d3d11 else "WOW64_PROBE_OK")),
            "dryRun": bool(args.dry_run),
            "output": str(out_path),
            "sizeBytes": 0 if out_bytes is None else len(out_bytes),
            "sha256": None if out_bytes is None else hashlib.sha256(out_bytes).hexdigest(),
        }
        manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
