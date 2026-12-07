#include <stddef.h>
#include <stdint.h>

#ifndef D3D9_NO_DRAW
#define D3D9_NO_DRAW 0
#endif

#ifndef D3D9_HOLD_MS
#define D3D9_HOLD_MS 0
#endif

#ifndef D3D9_WINDOW_SIZE
#define D3D9_WINDOW_SIZE 256
#endif

#ifndef D3D9_DYNAMIC_VB
#define D3D9_DYNAMIC_VB 0
#endif

typedef int32_t HRESULT;
typedef int32_t BOOL;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uint8_t BYTE;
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

int _fltused = 1;

void* memset(void* dst, int c, size_t n) {
  volatile unsigned char* p = (volatile unsigned char*)dst;
  for (size_t i = 0; i < n; ++i) {
    p[i] = (unsigned char)c;
  }
  return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
  volatile unsigned char* d = (volatile unsigned char*)dst;
  const volatile unsigned char* s = (const volatile unsigned char*)src;
  for (size_t i = 0; i < n; ++i) {
    d[i] = s[i];
  }
  return dst;
}

static float my_sinf(float x) {
  const float pi = 3.14159265358979323846f;
  const float two_pi = 6.28318530717958647692f;
  while (x > pi) x -= two_pi;
  while (x < -pi) x += two_pi;
  float x2 = x * x;
  return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f * (1.0f - x2 / 72.0f))));
}

static float my_cosf(float x) {
  return my_sinf(x + 1.57079632679489661923f);
}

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

typedef struct {
  UINT BackBufferWidth;
  UINT BackBufferHeight;
  UINT BackBufferFormat;
  UINT BackBufferCount;
  UINT MultiSampleType;
  DWORD MultiSampleQuality;
  UINT SwapEffect;
  HWND hDeviceWindow;
  BOOL Windowed;
  BOOL EnableAutoDepthStencil;
  UINT AutoDepthStencilFormat;
  DWORD Flags;
  UINT FullScreen_RefreshRateInHz;
  UINT PresentationInterval;
} D3DPRESENT_PARAMETERS;

typedef struct {
  int Pitch;
  void* pBits;
} D3DLOCKED_RECT;

typedef struct {
  float m[4][4];
} D3DMATRIX;

typedef struct {
  float px, py, pz;
  uint32_t color;
  float u, v;
} D3D9CubeVertex;

typedef struct IDirect3D9 IDirect3D9;
typedef struct IDirect3DDevice9 IDirect3DDevice9;
typedef struct IDirect3DTexture9 IDirect3DTexture9;
typedef struct IDirect3DVertexBuffer9 IDirect3DVertexBuffer9;
typedef struct IDirect3DIndexBuffer9 IDirect3DIndexBuffer9;

typedef struct IDirect3D9Vtbl {
  HRESULT (*QueryInterface)(IDirect3D9*, const void*, void**);        /* 0 */
  uint32_t (*AddRef)(IDirect3D9*);                                     /* 1 */
  uint32_t (*Release)(IDirect3D9*);                                    /* 2 */
  void* RegisterSoftwareDevice;                                        /* 3 */
  void* GetAdapterCount;                                               /* 4 */
  void* GetAdapterIdentifier;                                          /* 5 */
  void* GetAdapterModeCount;                                           /* 6 */
  void* EnumAdapterModes;                                              /* 7 */
  void* GetAdapterDisplayMode;                                         /* 8 */
  void* CheckDeviceType;                                               /* 9 */
  void* CheckDeviceFormat;                                             /* 10 */
  void* CheckDeviceMultiSampleType;                                    /* 11 */
  void* CheckDepthStencilMatch;                                        /* 12 */
  void* CheckDeviceFormatConversion;                                   /* 13 */
  void* GetDeviceCaps;                                                 /* 14 */
  void* GetAdapterMonitor;                                             /* 15 */
  HRESULT (*CreateDevice)(IDirect3D9*, UINT, UINT, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**); /* 16 */
} IDirect3D9Vtbl;
struct IDirect3D9 { const IDirect3D9Vtbl* lpVtbl; };

typedef struct IDirect3DTexture9Vtbl {
  HRESULT (*QueryInterface)(void*, const void*, void**);               /* 0 */
  uint32_t (*AddRef)(void*);                                           /* 1 */
  uint32_t (*Release)(void*);                                          /* 2 */
  void* GetDevice; void* SetPrivateData; void* GetPrivateData;         /* 3..5 */
  void* FreePrivateData; void* SetPriority; void* GetPriority;         /* 6..8 */
  void* PreLoad; void* GetType; void* SetLOD; void* GetLOD;            /* 9..12 */
  void* GetLevelCount; void* SetAutoGenFilterType;                     /* 13..14 */
  void* GetAutoGenFilterType; void* GenerateMipSubLevels;              /* 15..16 */
  void* GetLevelDesc;                                                  /* 17 */
  void* GetSurfaceLevel;                                               /* 18 */
  HRESULT (*LockRect)(IDirect3DTexture9*, UINT, D3DLOCKED_RECT*, const void*, DWORD); /* 19 */
  HRESULT (*UnlockRect)(IDirect3DTexture9*, UINT);                     /* 20 */
} IDirect3DTexture9Vtbl;
struct IDirect3DTexture9 { const IDirect3DTexture9Vtbl* lpVtbl; };

typedef struct IDirect3DBuffer9Vtbl {
  HRESULT (*QueryInterface)(void*, const void*, void**);               /* 0 */
  uint32_t (*AddRef)(void*);                                           /* 1 */
  uint32_t (*Release)(void*);                                          /* 2 */
  void* GetDevice; void* SetPrivateData; void* GetPrivateData;         /* 3..5 */
  void* FreePrivateData; void* SetPriority; void* GetPriority;         /* 6..8 */
  void* PreLoad; void* GetType;                                        /* 9..10 */
  HRESULT (*Lock)(void*, UINT, UINT, void**, DWORD);                   /* 11 */
  HRESULT (*Unlock)(void*);                                            /* 12 */
} IDirect3DBuffer9Vtbl;
struct IDirect3DVertexBuffer9 { const IDirect3DBuffer9Vtbl* lpVtbl; };
struct IDirect3DIndexBuffer9 { const IDirect3DBuffer9Vtbl* lpVtbl; };

typedef struct IDirect3DDevice9Vtbl {
  void* s[17];                                                         /* 0..16 */
  HRESULT (*Present)(IDirect3DDevice9*, const void*, const void*, HWND, const void*); /* 17 */
  void* s18_22[5];                                                     /* 18..22 */
  HRESULT (*CreateTexture)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, UINT, UINT, IDirect3DTexture9**, HANDLE*); /* 23 */
  void* s24_25[2];                                                     /* 24..25 */
  HRESULT (*CreateVertexBuffer)(IDirect3DDevice9*, UINT, DWORD, DWORD, UINT, IDirect3DVertexBuffer9**, HANDLE*); /* 26 */
  HRESULT (*CreateIndexBuffer)(IDirect3DDevice9*, UINT, DWORD, UINT, UINT, IDirect3DIndexBuffer9**, HANDLE*); /* 27 */
  void* s28_40[13];                                                    /* 28..40 */
  HRESULT (*BeginScene)(IDirect3DDevice9*);                            /* 41 */
  HRESULT (*EndScene)(IDirect3DDevice9*);                              /* 42 */
  HRESULT (*Clear)(IDirect3DDevice9*, DWORD, const void*, DWORD, DWORD, float, DWORD); /* 43 */
  HRESULT (*SetTransform)(IDirect3DDevice9*, UINT, const D3DMATRIX*);  /* 44 */
  void* s45_56[12];                                                    /* 45..56 */
  HRESULT (*SetRenderState)(IDirect3DDevice9*, UINT, DWORD);           /* 57 */
  void* s58_64[7];                                                     /* 58..64 */
  HRESULT (*SetTexture)(IDirect3DDevice9*, DWORD, void*);              /* 65 */
  void* s66_68[3];                                                     /* 66..68 */
  HRESULT (*SetSamplerState)(IDirect3DDevice9*, DWORD, UINT, DWORD);   /* 69 */
  void* s70_81[12];                                                    /* 70..81 */
  HRESULT (*DrawIndexedPrimitive)(IDirect3DDevice9*, UINT, int, UINT, UINT, UINT, UINT); /* 82 */
  void* s83_88[6];                                                     /* 83..88 */
  HRESULT (*SetFVF)(IDirect3DDevice9*, DWORD);                         /* 89 */
  void* s90_99[10];                                                    /* 90..99 */
  HRESULT (*SetStreamSource)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT); /* 100 */
  void* s101_103[3];                                                   /* 101..103 */
  HRESULT (*SetIndices)(IDirect3DDevice9*, IDirect3DIndexBuffer9*);    /* 104 */
} IDirect3DDevice9Vtbl;
struct IDirect3DDevice9 { const IDirect3DDevice9Vtbl* lpVtbl; };

__declspec(dllimport) void ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE GetCurrentProcess(void);
__declspec(dllimport) HANDLE GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) BOOL WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);
__declspec(dllimport) HMODULE LoadLibraryA(LPCSTR lpLibFileName);
__declspec(dllimport) void* GetProcAddress(HMODULE hModule, LPCSTR lpProcName);
__declspec(dllimport) HMODULE GetModuleHandleA(LPCSTR lpModuleName);
__declspec(dllimport) void Sleep(DWORD dwMilliseconds);
__declspec(dllimport) BOOL TerminateProcess(HANDLE hProcess, UINT uExitCode);

__declspec(dllimport) WORD RegisterClassExA(const WNDCLASSEXA* lpwcx);
__declspec(dllimport) HWND CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void* lpParam);
__declspec(dllimport) LRESULT DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) BOOL ShowWindow(HWND hWnd, int nCmdShow);
__declspec(dllimport) BOOL UpdateWindow(HWND hWnd);
__declspec(dllimport) BOOL PeekMessageA(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg);
__declspec(dllimport) BOOL TranslateMessage(const MSG* lpMsg);
__declspec(dllimport) LRESULT DispatchMessageA(const MSG* lpMsg);

typedef IDirect3D9* (*PFN_Direct3DCreate9)(UINT SDKVersion);

static size_t cstr_len(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}

static void print_str(const char* s) {
  HANDLE h = GetStdHandle((DWORD)-11);
  DWORD written = 0;
  WriteFile(h, s, (DWORD)cstr_len(s), &written, NULL);
  FlushFileBuffers(h);
}

static void fail_hr(const char* stage, HRESULT hr, UINT exit_code) {
  char buf[96];
  size_t pos = 0;
  const char* pfx = "DX9_CUBE_";
  for (size_t i = 0; pfx[i]; ++i) buf[pos++] = pfx[i];
  for (size_t i = 0; stage[i] && pos < 64; ++i) buf[pos++] = stage[i];
  const char* mid = "_FAIL=0x";
  for (size_t i = 0; mid[i]; ++i) buf[pos++] = mid[i];
  const uint32_t u = (uint32_t)hr;
  const char* hex = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) {
    buf[pos++] = hex[(u >> shift) & 0xfu];
  }
  buf[pos++] = '\n';
  buf[pos] = '\0';
  print_str(buf);
  TerminateProcess(GetCurrentProcess(), exit_code);
  ExitProcess(exit_code);
}

static void mat4_mul(D3DMATRIX* out, const D3DMATRIX* a, const D3DMATRIX* b) {
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      out->m[r][c] =
          a->m[r][0] * b->m[0][c] +
          a->m[r][1] * b->m[1][c] +
          a->m[r][2] * b->m[2][c] +
          a->m[r][3] * b->m[3][c];
    }
  }
}

static LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  return DefWindowProcA(hwnd, msg, wp, lp);
}

void mainCRTStartup(void) {
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexDx9CubeWnd";

  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = 0x0003u;
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) {
    fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);
  }

  HWND hwnd = CreateWindowExA(
      0, cls_name, "FEX D3D9 Cube",
      0x90000000u, /* WS_POPUP | WS_VISIBLE */
      0, 0, D3D9_WINDOW_SIZE, D3D9_WINDOW_SIZE,
      NULL, NULL, hinst, NULL);
  if (!hwnd) {
    fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);
  }
  ShowWindow(hwnd, 1);
  UpdateWindow(hwnd);
  print_str("DX9_CUBE_CREATEWIN_OK\n");

  HMODULE d3d9_mod = LoadLibraryA("d3d9.dll");
  if (!d3d9_mod) {
    fail_hr("DEVICE", (HRESULT)0x8007007Eu, 2);
  }
  PFN_Direct3DCreate9 pDirect3DCreate9 = (PFN_Direct3DCreate9)GetProcAddress(d3d9_mod, "Direct3DCreate9");
  if (!pDirect3DCreate9) {
    fail_hr("DEVICE", (HRESULT)0x8007007Fu, 2);
  }
  IDirect3D9* d3d9 = pDirect3DCreate9(32u);
  if (!d3d9) {
    fail_hr("CREATE9", (HRESULT)0x80004005u, 2);
  }
  print_str("DX9_CUBE_CREATE9_OK\n");

  D3DPRESENT_PARAMETERS pp;
  memset(&pp, 0, sizeof(pp));
  pp.BackBufferWidth = D3D9_WINDOW_SIZE;
  pp.BackBufferHeight = D3D9_WINDOW_SIZE;
  pp.BackBufferFormat = 21; /* D3DFMT_A8R8G8B8 */
  pp.BackBufferCount = 1;
  pp.SwapEffect = 1; /* D3DSWAPEFFECT_DISCARD */
  pp.hDeviceWindow = hwnd;
  pp.Windowed = 1;
  pp.EnableAutoDepthStencil = 1;
  pp.AutoDepthStencilFormat = 75; /* D3DFMT_D24S8 */
  pp.PresentationInterval = 0x80000000u; /* D3DPRESENT_INTERVAL_IMMEDIATE */

  IDirect3DDevice9* dev = NULL;
  HRESULT hr = d3d9->lpVtbl->CreateDevice(d3d9, 0, 1 /* HAL */, hwnd, 0x40u /* HARDWARE_VP */, &pp, &dev);
  if (hr < 0) {
    hr = d3d9->lpVtbl->CreateDevice(d3d9, 0, 1, hwnd, 0x20u /* SOFTWARE_VP */, &pp, &dev);
  }
  if (hr < 0 || !dev) {
    fail_hr("DEVICE", hr, 2);
  }
  print_str("DX9_CUBE_DEVICE_OK\n");

  static const D3D9CubeVertex verts[24] = {
      /* Front (-Z) */
      {-0.85f,  0.85f, -0.85f, 0xffffffffu, 0.0f, 0.0f},
      { 0.85f,  0.85f, -0.85f, 0xffffffffu, 1.0f, 0.0f},
      { 0.85f, -0.85f, -0.85f, 0xffffffffu, 1.0f, 1.0f},
      {-0.85f, -0.85f, -0.85f, 0xffffffffu, 0.0f, 1.0f},
      /* Back (+Z) */
      { 0.85f,  0.85f,  0.85f, 0xffffffffu, 0.0f, 0.0f},
      {-0.85f,  0.85f,  0.85f, 0xffffffffu, 1.0f, 0.0f},
      {-0.85f, -0.85f,  0.85f, 0xffffffffu, 1.0f, 1.0f},
      { 0.85f, -0.85f,  0.85f, 0xffffffffu, 0.0f, 1.0f},
      /* Left (-X) */
      {-0.85f,  0.85f,  0.85f, 0xffffffffu, 0.0f, 0.0f},
      {-0.85f,  0.85f, -0.85f, 0xffffffffu, 1.0f, 0.0f},
      {-0.85f, -0.85f, -0.85f, 0xffffffffu, 1.0f, 1.0f},
      {-0.85f, -0.85f,  0.85f, 0xffffffffu, 0.0f, 1.0f},
      /* Right (+X) */
      { 0.85f,  0.85f, -0.85f, 0xffffffffu, 0.0f, 0.0f},
      { 0.85f,  0.85f,  0.85f, 0xffffffffu, 1.0f, 0.0f},
      { 0.85f, -0.85f,  0.85f, 0xffffffffu, 1.0f, 1.0f},
      { 0.85f, -0.85f, -0.85f, 0xffffffffu, 0.0f, 1.0f},
      /* Top (+Y) */
      {-0.85f,  0.85f,  0.85f, 0xffffffffu, 0.0f, 0.0f},
      { 0.85f,  0.85f,  0.85f, 0xffffffffu, 1.0f, 0.0f},
      { 0.85f,  0.85f, -0.85f, 0xffffffffu, 1.0f, 1.0f},
      {-0.85f,  0.85f, -0.85f, 0xffffffffu, 0.0f, 1.0f},
      /* Bottom (-Y) */
      {-0.85f, -0.85f, -0.85f, 0xffffffffu, 0.0f, 0.0f},
      { 0.85f, -0.85f, -0.85f, 0xffffffffu, 1.0f, 0.0f},
      { 0.85f, -0.85f,  0.85f, 0xffffffffu, 1.0f, 1.0f},
      {-0.85f, -0.85f,  0.85f, 0xffffffffu, 0.0f, 1.0f},
  };
  static const uint16_t indices[36] = {
       0,  1,  2,   0,  2,  3,
       4,  5,  6,   4,  6,  7,
       8,  9, 10,   8, 10, 11,
      12, 13, 14,  12, 14, 15,
      16, 17, 18,  16, 18, 19,
      20, 21, 22,  20, 22, 23,
  };

  const DWORD fvf = 0x142u; /* D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1 */
  IDirect3DVertexBuffer9* vb = NULL;
#if D3D9_DYNAMIC_VB
  hr = dev->lpVtbl->CreateVertexBuffer(dev, sizeof(verts), 0x208u /* D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY */, fvf, 0 /* D3DPOOL_DEFAULT */, &vb, NULL);
  if (hr < 0 || !vb) fail_hr("RESOURCES", hr, 3);
  void* vb_ptr = NULL;
  hr = vb->lpVtbl->Lock(vb, 0, sizeof(verts), &vb_ptr, 0x2000u /* D3DLOCK_DISCARD */);
#else
  hr = dev->lpVtbl->CreateVertexBuffer(dev, sizeof(verts), 0, fvf, 1 /* MANAGED */, &vb, NULL);
  if (hr < 0 || !vb) fail_hr("RESOURCES", hr, 3);
  void* vb_ptr = NULL;
  hr = vb->lpVtbl->Lock(vb, 0, sizeof(verts), &vb_ptr, 0);
#endif
  if (hr < 0 || !vb_ptr) fail_hr("RESOURCES", hr, 3);
  memcpy(vb_ptr, verts, sizeof(verts));
  vb->lpVtbl->Unlock(vb);

  IDirect3DIndexBuffer9* ib = NULL;
  hr = dev->lpVtbl->CreateIndexBuffer(dev, sizeof(indices), 0, 101 /* INDEX16 */, 1 /* MANAGED */, &ib, NULL);
  if (hr < 0 || !ib) fail_hr("RESOURCES", hr, 3);
  void* ib_ptr = NULL;
  hr = ib->lpVtbl->Lock(ib, 0, sizeof(indices), &ib_ptr, 0);
  if (hr < 0 || !ib_ptr) fail_hr("RESOURCES", hr, 3);
  memcpy(ib_ptr, indices, sizeof(indices));
  ib->lpVtbl->Unlock(ib);

  IDirect3DTexture9* tex = NULL;
  hr = dev->lpVtbl->CreateTexture(dev, 64, 64, 1, 0, 21 /* D3DFMT_A8R8G8B8 */, 1 /* MANAGED */, &tex, NULL);
  if (hr < 0 || !tex) fail_hr("RESOURCES", hr, 3);
  D3DLOCKED_RECT lr;
  memset(&lr, 0, sizeof(lr));
  hr = tex->lpVtbl->LockRect(tex, 0, &lr, NULL, 0);
  if (hr < 0 || !lr.pBits || lr.Pitch < 64 * 4) fail_hr("RESOURCES", hr < 0 ? hr : (HRESULT)0x80070057u, 3);
  for (int y = 0; y < 64; ++y) {
    uint8_t* row = (uint8_t*)lr.pBits + y * lr.Pitch;
    for (int x = 0; x < 64; ++x) {
      uint8_t r, g, b;
      if (y < 32 && x < 32) { r = 255; g = 20; b = 20; }
      else if (y < 32 && x >= 32) { r = 20; g = 255; b = 20; }
      else if (y >= 32 && x < 32) { r = 20; g = 20; b = 255; }
      else { r = 255; g = 255; b = 20; }
      row[x * 4 + 0] = b;
      row[x * 4 + 1] = g;
      row[x * 4 + 2] = r;
      row[x * 4 + 3] = 255;
    }
  }
  tex->lpVtbl->UnlockRect(tex, 0);
  print_str("DX9_CUBE_RESOURCES_OK\n");

  const D3DMATRIX view = {{
      {1.0f, 0.0f, 0.0f, 0.0f},
      {0.0f, 1.0f, 0.0f, 0.0f},
      {0.0f, 0.0f, 1.0f, 0.0f},
      {0.0f, 0.0f, 3.0f, 1.0f},
  }};
  const float zn = 0.5f, zf = 20.0f, q = zf / (zf - zn);
  const D3DMATRIX proj = {{
      {2.0f, 0.0f, 0.0f, 0.0f},
      {0.0f, 2.0f, 0.0f, 0.0f},
      {0.0f, 0.0f, q, 1.0f},
      {0.0f, 0.0f, -zn * q, 0.0f},
  }};
  dev->lpVtbl->SetTransform(dev, 2 /* D3DTS_VIEW */, &view);
  dev->lpVtbl->SetTransform(dev, 3 /* D3DTS_PROJECTION */, &proj);
  dev->lpVtbl->SetRenderState(dev, 7 /* D3DRS_ZENABLE */, 1);
  dev->lpVtbl->SetRenderState(dev, 137 /* D3DRS_LIGHTING */, 0);
  dev->lpVtbl->SetRenderState(dev, 22 /* D3DRS_CULLMODE */, 3 /* D3DCULL_CCW */);
  dev->lpVtbl->SetTexture(dev, 0, tex);
  dev->lpVtbl->SetSamplerState(dev, 0, 5 /* MAGFILTER */, 1 /* POINT */);
  dev->lpVtbl->SetSamplerState(dev, 0, 6 /* MINFILTER */, 1 /* POINT */);

  for (int frame = 0; frame < 10; ++frame) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, 1)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }

    float yaw = 0.55f + (float)frame * 0.06f;
    float pitch = 0.42f;
    float cy = my_cosf(yaw), sy = my_sinf(yaw);
    float cx = my_cosf(pitch), sx = my_sinf(pitch);
    D3DMATRIX ry = {{{cy, 0, -sy, 0}, {0, 1, 0, 0}, {sy, 0, cy, 0}, {0, 0, 0, 1}}};
    D3DMATRIX rx = {{{1, 0, 0, 0}, {0, cx, sx, 0}, {0, -sx, cx, 0}, {0, 0, 0, 1}}};
    D3DMATRIX world;
    mat4_mul(&world, &ry, &rx);
    dev->lpVtbl->SetTransform(dev, 256 /* D3DTS_WORLD */, &world);

#if D3D9_DYNAMIC_VB
    {
      void* dyn_ptr = NULL;
      hr = vb->lpVtbl->Lock(vb, 0, sizeof(verts), &dyn_ptr, 0x2000u /* D3DLOCK_DISCARD */);
      if (hr < 0 || !dyn_ptr) fail_hr("RENDER", hr, 4);
      memcpy(dyn_ptr, verts, sizeof(verts));
      vb->lpVtbl->Unlock(vb);
    }
#endif

    hr = dev->lpVtbl->Clear(dev, 0, NULL, 3 /* TARGET | ZBUFFER */, 0xFF102040u, 1.0f, 0);
    if (hr < 0) fail_hr("RENDER", hr, 4);
    hr = dev->lpVtbl->BeginScene(dev);
    if (hr < 0) fail_hr("RENDER", hr, 4);
    dev->lpVtbl->SetFVF(dev, fvf);
    dev->lpVtbl->SetStreamSource(dev, 0, vb, 0, sizeof(D3D9CubeVertex));
    dev->lpVtbl->SetIndices(dev, ib);
#if !D3D9_NO_DRAW
    dev->lpVtbl->DrawIndexedPrimitive(dev, 4 /* TRIANGLELIST */, 0, 0, 24, 0, 12);
#endif
    dev->lpVtbl->EndScene(dev);
    hr = dev->lpVtbl->Present(dev, NULL, NULL, NULL, NULL);
    if (hr < 0) fail_hr("PRESENT", hr, 5);
    if (frame == 0) {
      print_str("DX9_CUBE_FRAME0_OK\n");
    }
  }
  print_str("DX9_CUBE_FRAMES_OK\n");

#if D3D9_HOLD_MS > 0
  Sleep((DWORD)D3D9_HOLD_MS);
#endif

  (void)hwnd;
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
