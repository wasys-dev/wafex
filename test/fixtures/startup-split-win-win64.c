#include <stddef.h>
#include <stdint.h>

typedef int32_t BOOL;
typedef int32_t LONG;
typedef uint16_t ATOM;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM;
typedef intptr_t LRESULT;
typedef void* HANDLE;
typedef void* HINSTANCE;
typedef void* HICON;
typedef void* HCURSOR;
typedef void* HBRUSH;
typedef void* HMENU;
typedef void* HWND;
typedef void* HDC;
typedef const char* LPCSTR;

typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);

typedef struct {
  LONG x;
  LONG y;
} POINT;

typedef struct {
  LONG left;
  LONG top;
  LONG right;
  LONG bottom;
} RECT;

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

typedef struct {
  HWND hwnd;
  UINT message;
  WPARAM wParam;
  LPARAM lParam;
  DWORD time;
  POINT pt;
} MSG;

typedef struct {
  HDC hdc;
  BOOL fErase;
  RECT rcPaint;
  BOOL fRestore;
  BOOL fIncUpdate;
  uint8_t rgbReserved[32];
} PAINTSTRUCT;

#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define WS_OVERLAPPEDWINDOW 0x00CF0000U
#define CW_USEDEFAULT ((int)0x80000000U)
#define SW_SHOW 5
#define PM_REMOVE 0x0001U
#define WM_PAINT 0x000FU

__declspec(dllimport) void ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HINSTANCE GetModuleHandleA(LPCSTR lpModuleName);
__declspec(dllimport) HANDLE GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) BOOL WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

__declspec(dllimport) HDC BeginPaint(HWND hWnd, PAINTSTRUCT* lpPaint);
__declspec(dllimport) HWND CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void* lpParam);
__declspec(dllimport) LRESULT DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) LRESULT DispatchMessageA(const MSG* lpMsg);
__declspec(dllimport) BOOL EndPaint(HWND hWnd, const PAINTSTRUCT* lpPaint);
__declspec(dllimport) BOOL PeekMessageA(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg);
__declspec(dllimport) ATOM RegisterClassExA(const WNDCLASSEXA* lpWndClass);
__declspec(dllimport) BOOL ShowWindow(HWND hWnd, int nCmdShow);
__declspec(dllimport) BOOL TranslateMessage(const MSG* lpMsg);
__declspec(dllimport) BOOL UpdateWindow(HWND hWnd);

void* memset(void* dst, int c, size_t n) {
  volatile unsigned char* p = (volatile unsigned char*)dst;
  for (size_t i = 0; i < n; ++i) {
    p[i] = (unsigned char)c;
  }
  return dst;
}

static volatile int g_saw_paint = 0;

static void write_marker(const char* s, DWORD len) {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD written = 0;
  WriteFile(h, s, len, &written, NULL);
  FlushFileBuffers(h);
}

static LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps;
    BeginPaint(hwnd, &ps);
    EndPaint(hwnd, &ps);
    g_saw_paint = 1;
    return 0;
  }
  return DefWindowProcA(hwnd, msg, wParam, lParam);
}

void mainCRTStartup(void) {
  static const char kEntry[] = "SPLIT_WIN_ENTRY\n";
  static const char kCreateWinOk[] = "SPLIT_WIN_CREATEWIN_OK\n";
  static const char kFirstMsgOk[] = "SPLIT_WIN_FIRST_MSG_OK\n";
  static const char kFailReg[] = "SPLIT_WIN_FAIL stage=REGISTER_CLASS\n";
  static const char kFailCreate[] = "SPLIT_WIN_FAIL stage=CREATE_WINDOW\n";

  write_marker(kEntry, (DWORD)(sizeof(kEntry) - 1));

  HINSTANCE hInst = GetModuleHandleA(NULL);
  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = (UINT)sizeof(WNDCLASSEXA);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInst;
  wc.lpszClassName = "StartupSplitWinClass";

  if (!RegisterClassExA(&wc)) {
    write_marker(kFailReg, (DWORD)(sizeof(kFailReg) - 1));
    ExitProcess(1);
  }

  HWND hwnd = CreateWindowExA(0, "StartupSplitWinClass", "StartupSplitWin", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, 320, 240, NULL, NULL, hInst, NULL);
  if (!hwnd) {
    write_marker(kFailCreate, (DWORD)(sizeof(kFailCreate) - 1));
    ExitProcess(1);
  }

  ShowWindow(hwnd, SW_SHOW);
  UpdateWindow(hwnd);
  write_marker(kCreateWinOk, (DWORD)(sizeof(kCreateWinOk) - 1));

  MSG msg;
  for (int i = 0; i < 64; ++i) {
    if (!PeekMessageA(&msg, hwnd, 0, 0, PM_REMOVE)) {
      break;
    }
    TranslateMessage(&msg);
    DispatchMessageA(&msg);
  }

  write_marker(kFirstMsgOk, (DWORD)(sizeof(kFirstMsgOk) - 1));
  ExitProcess(0);
}
