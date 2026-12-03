#include <stddef.h>
#include <stdint.h>

#ifndef D3D11_NO_DRAW
#define D3D11_NO_DRAW 0
#endif

#ifndef D3D11_HOLD_MS
#define D3D11_HOLD_MS 0
#endif

#ifndef D3D11_WINDOW_SIZE
#define D3D11_WINDOW_SIZE 256
#endif

#ifndef D3D11_USE_BCN
#define D3D11_USE_BCN 0
#endif

#ifndef D3D11_USE_BC3
#define D3D11_USE_BC3 0
#endif

#ifndef D3D11_DYNAMIC_VB
#define D3D11_DYNAMIC_VB 0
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
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t Data4[8];
} GUID;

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
  UINT Numerator;
  UINT Denominator;
} DXGI_RATIONAL;

typedef struct {
  UINT Width;
  UINT Height;
  DXGI_RATIONAL RefreshRate;
  UINT Format;
  UINT ScanlineOrdering;
  UINT Scaling;
} DXGI_MODE_DESC;

typedef struct {
  UINT Count;
  UINT Quality;
} DXGI_SAMPLE_DESC;

typedef struct {
  DXGI_MODE_DESC BufferDesc;
  DXGI_SAMPLE_DESC SampleDesc;
  UINT BufferUsage;
  UINT BufferCount;
  HWND OutputWindow;
  BOOL Windowed;
  UINT SwapEffect;
  UINT Flags;
} DXGI_SWAP_CHAIN_DESC;

typedef struct {
  UINT ByteWidth;
  UINT Usage;
  UINT BindFlags;
  UINT CPUAccessFlags;
  UINT MiscFlags;
  UINT StructureByteStride;
} D3D11_BUFFER_DESC;

typedef struct {
  UINT Width;
  UINT Height;
  UINT MipLevels;
  UINT ArraySize;
  UINT Format;
  DXGI_SAMPLE_DESC SampleDesc;
  UINT Usage;
  UINT BindFlags;
  UINT CPUAccessFlags;
  UINT MiscFlags;
} D3D11_TEXTURE2D_DESC;

typedef struct {
  void* pData;
  UINT RowPitch;
  UINT DepthPitch;
} D3D11_MAPPED_SUBRESOURCE;

typedef struct {
  const void* pSysMem;
  UINT SysMemPitch;
  UINT SysMemSlicePitch;
} D3D11_SUBRESOURCE_DATA;

typedef struct {
  UINT StencilFailOp;
  UINT StencilDepthFailOp;
  UINT StencilPassOp;
  UINT StencilFunc;
} D3D11_DEPTH_STENCILOP_DESC;

typedef struct {
  BOOL DepthEnable;
  UINT DepthWriteMask;
  UINT DepthFunc;
  BOOL StencilEnable;
  uint8_t StencilReadMask;
  uint8_t StencilWriteMask;
  D3D11_DEPTH_STENCILOP_DESC FrontFace;
  D3D11_DEPTH_STENCILOP_DESC BackFace;
} D3D11_DEPTH_STENCIL_DESC;

typedef struct {
  UINT Filter;
  UINT AddressU;
  UINT AddressV;
  UINT AddressW;
  float MipLODBias;
  UINT MaxAnisotropy;
  UINT ComparisonFunc;
  float BorderColor[4];
  float MinLOD;
  float MaxLOD;
} D3D11_SAMPLER_DESC;

typedef struct {
  LPCSTR SemanticName;
  UINT SemanticIndex;
  UINT Format;
  UINT InputSlot;
  UINT AlignedByteOffset;
  UINT InputSlotClass;
  UINT InstanceDataStepRate;
} D3D11_INPUT_ELEMENT_DESC;

typedef struct {
  float TopLeftX;
  float TopLeftY;
  float Width;
  float Height;
  float MinDepth;
  float MaxDepth;
} D3D11_VIEWPORT;

typedef struct {
  float px, py, pz;
  float u, v;
  float r, g, b;
} CubeVertex;

/* Forward declarations of COM interfaces */
typedef struct ID3DBlob ID3DBlob;
typedef struct IDXGISwapChain IDXGISwapChain;
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;
typedef struct ID3D11Texture2D ID3D11Texture2D;
typedef struct ID3D11RenderTargetView ID3D11RenderTargetView;
typedef struct ID3D11DepthStencilView ID3D11DepthStencilView;
typedef struct ID3D11DepthStencilState ID3D11DepthStencilState;
typedef struct ID3D11ShaderResourceView ID3D11ShaderResourceView;
typedef struct ID3D11SamplerState ID3D11SamplerState;
typedef struct ID3D11VertexShader ID3D11VertexShader;
typedef struct ID3D11PixelShader ID3D11PixelShader;
typedef struct ID3D11InputLayout ID3D11InputLayout;
typedef struct ID3D11Buffer ID3D11Buffer;

typedef struct ID3DBlobVtbl {
  HRESULT (*QueryInterface)(ID3DBlob*, const GUID*, void**);
  uint32_t (*AddRef)(ID3DBlob*);
  uint32_t (*Release)(ID3DBlob*);
  void* (*GetBufferPointer)(ID3DBlob*);
  size_t (*GetBufferSize)(ID3DBlob*);
} ID3DBlobVtbl;
struct ID3DBlob {
  const ID3DBlobVtbl* lpVtbl;
};

typedef struct ID3D11DeviceChildVtbl {
  HRESULT (*QueryInterface)(void*, const GUID*, void**);
  uint32_t (*AddRef)(void*);
  uint32_t (*Release)(void*);
  void (*GetDevice)(void*, ID3D11Device**);
  HRESULT (*GetPrivateData)(void*, const GUID*, UINT*, void*);
  HRESULT (*SetPrivateData)(void*, const GUID*, UINT, const void*);
  HRESULT (*SetPrivateDataInterface)(void*, const GUID*, const void*);
} ID3D11DeviceChildVtbl;

struct ID3D11Texture2D { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11RenderTargetView { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11DepthStencilView { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11DepthStencilState { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11ShaderResourceView { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11SamplerState { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11VertexShader { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11PixelShader { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11InputLayout { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11Buffer { const ID3D11DeviceChildVtbl* lpVtbl; };

typedef struct IDXGISwapChainVtbl {
  HRESULT (*QueryInterface)(IDXGISwapChain*, const GUID*, void**);
  uint32_t (*AddRef)(IDXGISwapChain*);
  uint32_t (*Release)(IDXGISwapChain*);
  HRESULT (*SetPrivateData)(IDXGISwapChain*, const GUID*, UINT, const void*);
  HRESULT (*SetPrivateDataInterface)(IDXGISwapChain*, const GUID*, const void*);
  HRESULT (*GetPrivateData)(IDXGISwapChain*, const GUID*, UINT*, void*);
  HRESULT (*GetParent)(IDXGISwapChain*, const GUID*, void**);
  HRESULT (*GetDevice)(IDXGISwapChain*, const GUID*, void**);
  HRESULT (*Present)(IDXGISwapChain*, UINT SyncInterval, UINT Flags);
  HRESULT (*GetBuffer)(IDXGISwapChain*, UINT Buffer, const GUID* riid, void** ppSurface);
} IDXGISwapChainVtbl;
struct IDXGISwapChain {
  const IDXGISwapChainVtbl* lpVtbl;
};

typedef struct ID3D11DeviceVtbl {
  HRESULT (*QueryInterface)(ID3D11Device*, const GUID*, void**);       /* 0 */
  uint32_t (*AddRef)(ID3D11Device*);                                    /* 1 */
  uint32_t (*Release)(ID3D11Device*);                                   /* 2 */
  HRESULT (*CreateBuffer)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**); /* 3 */
  void* CreateTexture1D;                                                /* 4 */
  HRESULT (*CreateTexture2D)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**); /* 5 */
  void* CreateTexture3D;                                                /* 6 */
  HRESULT (*CreateShaderResourceView)(ID3D11Device*, void* pResource, const void* pDesc, ID3D11ShaderResourceView** ppSRView); /* 7 */
  void* CreateUnorderedAccessView;                                      /* 8 */
  HRESULT (*CreateRenderTargetView)(ID3D11Device*, void* pResource, const void* pDesc, ID3D11RenderTargetView** ppRTView); /* 9 */
  HRESULT (*CreateDepthStencilView)(ID3D11Device*, void* pResource, const void* pDesc, ID3D11DepthStencilView** ppDepthStencilView); /* 10 */
  HRESULT (*CreateInputLayout)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, size_t, ID3D11InputLayout**); /* 11 */
  HRESULT (*CreateVertexShader)(ID3D11Device*, const void*, size_t, void*, ID3D11VertexShader**); /* 12 */
  void* CreateGeometryShader;                                           /* 13 */
  void* CreateGeometryShaderWithStreamOutput;                           /* 14 */
  HRESULT (*CreatePixelShader)(ID3D11Device*, const void*, size_t, void*, ID3D11PixelShader**); /* 15 */
  void* CreateHullShader;                                               /* 16 */
  void* CreateDomainShader;                                             /* 17 */
  void* CreateComputeShader;                                            /* 18 */
  void* CreateClassLinkage;                                             /* 19 */
  void* CreateBlendState;                                               /* 20 */
  HRESULT (*CreateDepthStencilState)(ID3D11Device*, const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**); /* 21 */
  void* CreateRasterizerState;                                          /* 22 */
  HRESULT (*CreateSamplerState)(ID3D11Device*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**); /* 23 */
} ID3D11DeviceVtbl;
struct ID3D11Device {
  const ID3D11DeviceVtbl* lpVtbl;
};

typedef struct ID3D11DeviceContextVtbl {
  HRESULT (*QueryInterface)(ID3D11DeviceContext*, const GUID*, void**); /* 0 */
  uint32_t (*AddRef)(ID3D11DeviceContext*);                             /* 1 */
  uint32_t (*Release)(ID3D11DeviceContext*);                            /* 2 */
  void (*GetDevice)(ID3D11DeviceContext*, ID3D11Device**);              /* 3 */
  HRESULT (*GetPrivateData)(ID3D11DeviceContext*, const GUID*, UINT*, void*); /* 4 */
  HRESULT (*SetPrivateData)(ID3D11DeviceContext*, const GUID*, UINT, const void*); /* 5 */
  HRESULT (*SetPrivateDataInterface)(ID3D11DeviceContext*, const GUID*, const void*); /* 6 */
  void (*VSSetConstantBuffers)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*); /* 7 */
  void (*PSSetShaderResources)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*); /* 8 */
  void (*PSSetShader)(ID3D11DeviceContext*, ID3D11PixelShader*, void* const*, UINT); /* 9 */
  void (*PSSetSamplers)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*); /* 10 */
  void (*VSSetShader)(ID3D11DeviceContext*, ID3D11VertexShader*, void* const*, UINT); /* 11 */
  void (*DrawIndexed)(ID3D11DeviceContext*, UINT IndexCount, UINT StartIndexLocation, int BaseVertexLocation); /* 12 */
  void (*Draw)(ID3D11DeviceContext*, UINT VertexCount, UINT StartVertexLocation); /* 13 */
  HRESULT (*Map)(ID3D11DeviceContext*, void* pResource, UINT Subresource, UINT MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource); /* 14 */
  void (*Unmap)(ID3D11DeviceContext*, void* pResource, UINT Subresource); /* 15 */
  void* PSSetConstantBuffers;                                           /* 16 */
  void (*IASetInputLayout)(ID3D11DeviceContext*, ID3D11InputLayout*);   /* 17 */
  void (*IASetVertexBuffers)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*); /* 18 */
  void (*IASetIndexBuffer)(ID3D11DeviceContext*, ID3D11Buffer*, UINT Format, UINT Offset); /* 19 */
  void* DrawIndexedInstanced;                                           /* 20 */
  void* DrawInstanced;                                                  /* 21 */
  void* GSSetConstantBuffers;                                           /* 22 */
  void* GSSetShader;                                                    /* 23 */
  void (*IASetPrimitiveTopology)(ID3D11DeviceContext*, UINT Topology);  /* 24 */
  void* VSSetShaderResources;                                           /* 25 */
  void* VSSetSamplers;                                                  /* 26 */
  void* Begin;                                                          /* 27 */
  void* End;                                                            /* 28 */
  void* GetData;                                                        /* 29 */
  void* SetPredication;                                                 /* 30 */
  void* GSSetShaderResources;                                           /* 31 */
  void* GSSetSamplers;                                                  /* 32 */
  void (*OMSetRenderTargets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*); /* 33 */
  void* OMSetRenderTargetsAndUnorderedAccessViews;                      /* 34 */
  void* OMSetBlendState;                                                /* 35 */
  void (*OMSetDepthStencilState)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT StencilRef); /* 36 */
  void* SOSetTargets;                                                   /* 37 */
  void* DrawAuto;                                                       /* 38 */
  void* DrawIndexedInstancedIndirect;                                   /* 39 */
  void* DrawInstancedIndirect;                                          /* 40 */
  void* Dispatch;                                                       /* 41 */
  void* DispatchIndirect;                                               /* 42 */
  void* RSSetState;                                                     /* 43 */
  void (*RSSetViewports)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*); /* 44 */
  void* RSSetScissorRects;                                              /* 45 */
  void* CopySubresourceRegion;                                          /* 46 */
  void* CopyResource;                                                   /* 47 */
  void (*UpdateSubresource)(ID3D11DeviceContext*, void* pDstResource, UINT DstSubresource, const void* pDstBox, const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch); /* 48 */
  void* CopyStructureCount;                                             /* 49 */
  void (*ClearRenderTargetView)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const float ColorRGBA[4]); /* 50 */
  void* ClearUnorderedAccessViewUint;                                   /* 51 */
  void* ClearUnorderedAccessViewFloat;                                  /* 52 */
  void (*ClearDepthStencilView)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT ClearFlags, float Depth, uint8_t Stencil); /* 53 */
} ID3D11DeviceContextVtbl;
struct ID3D11DeviceContext {
  const ID3D11DeviceContextVtbl* lpVtbl;
};

/* Kernel32 & User32 imports */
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

typedef HRESULT (*PFN_D3D11CreateDeviceAndSwapChain)(
    void* pAdapter,
    UINT DriverType,
    HMODULE Software,
    UINT Flags,
    const UINT* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    UINT* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext);

typedef HRESULT (*PFN_D3DCompile)(
    const void* pSrcData,
    size_t SrcDataSize,
    LPCSTR pSourceName,
    const void* pDefines,
    void* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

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
  const char* pfx = "DX11_CUBE_";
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

static void mat4_mul(float out[16], const float a[16], const float b[16]) {
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      out[r * 4 + c] =
          a[r * 4 + 0] * b[0 * 4 + c] +
          a[r * 4 + 1] * b[1 * 4 + c] +
          a[r * 4 + 2] * b[2 * 4 + c] +
          a[r * 4 + 3] * b[3 * 4 + c];
    }
  }
}

static void build_mvp(float out[16], float yaw, float pitch) {
  float cy = my_cosf(yaw), sy = my_sinf(yaw);
  float cx = my_cosf(pitch), sx = my_sinf(pitch);

  /* Row-vector convention: v' = v * R_y * R_x * T * P */
  float ry[16] = {
      cy, 0.0f, -sy, 0.0f,
      0.0f, 1.0f, 0.0f, 0.0f,
      sy, 0.0f, cy, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f,
  };
  float rx[16] = {
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, cx, sx, 0.0f,
      0.0f, -sx, cx, 0.0f,
      0.0f, 0.0f, 0.0f, 1.0f,
  };
  float view[16] = {
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 1.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 1.0f, 0.0f,
      0.0f, 0.0f, 3.0f, 1.0f,
  };
  /* Perspective LH, fovY ~ 53 deg (cot = 2.0), aspect = 1.0, zn = 0.5, zf = 20.0 */
  const float zn = 0.5f;
  const float zf = 20.0f;
  const float q = zf / (zf - zn);
  float proj[16] = {
      2.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 2.0f, 0.0f, 0.0f,
      0.0f, 0.0f, q, 1.0f,
      0.0f, 0.0f, -zn * q, 0.0f,
  };

  float m1[16], m2[16];
  mat4_mul(m1, ry, rx);
  mat4_mul(m2, m1, view);
  mat4_mul(out, m2, proj);
}

static LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  return DefWindowProcA(hwnd, msg, wp, lp);
}

void mainCRTStartup(void) {
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexDx11CubeWnd";

  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = 0x0003u; /* CS_HREDRAW | CS_VREDRAW */
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) {
    fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);
  }

  HWND hwnd = CreateWindowExA(
      0, cls_name, "FEX D3D11 Cube",
      0x90000000u, /* WS_POPUP | WS_VISIBLE */
      0, 0, D3D11_WINDOW_SIZE, D3D11_WINDOW_SIZE,
      NULL, NULL, hinst, NULL);
  if (!hwnd) {
    fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);
  }
  ShowWindow(hwnd, 1);
  UpdateWindow(hwnd);
  print_str("DX11_CUBE_CREATEWIN_OK\n");

  HMODULE d3d11_mod = LoadLibraryA("d3d11.dll");
  if (!d3d11_mod) {
    fail_hr("DEVICE", (HRESULT)0x8007007Eu, 2);
  }
  PFN_D3D11CreateDeviceAndSwapChain pCreateDevSC =
      (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(d3d11_mod, "D3D11CreateDeviceAndSwapChain");
  if (!pCreateDevSC) {
    fail_hr("DEVICE", (HRESULT)0x8007007Fu, 2);
  }

  DXGI_SWAP_CHAIN_DESC scd;
  memset(&scd, 0, sizeof(scd));
  scd.BufferDesc.Width = D3D11_WINDOW_SIZE;
  scd.BufferDesc.Height = D3D11_WINDOW_SIZE;
  scd.BufferDesc.RefreshRate.Numerator = 60;
  scd.BufferDesc.RefreshRate.Denominator = 1;
  scd.BufferDesc.Format = 87; /* DXGI_FORMAT_B8G8R8A8_UNORM */
  scd.SampleDesc.Count = 1;
  scd.SampleDesc.Quality = 0;
  scd.BufferUsage = 0x20u; /* DXGI_USAGE_RENDER_TARGET_OUTPUT */
  scd.BufferCount = 1;
  scd.OutputWindow = hwnd;
  scd.Windowed = 1;
  scd.SwapEffect = 0; /* DXGI_SWAP_EFFECT_DISCARD */

  const UINT feature_levels[2] = {0xb000u, 0xa000u}; /* 11_0, 10_0 */
  IDXGISwapChain* swapchain = NULL;
  ID3D11Device* dev = NULL;
  ID3D11DeviceContext* ctx = NULL;
  UINT fl = 0;

  HRESULT hr = pCreateDevSC(NULL, 1 /* HARDWARE */, NULL, 0, feature_levels, 2, 7 /* SDK_VERSION */,
                            &scd, &swapchain, &dev, &fl, &ctx);
  if (hr < 0) {
    hr = pCreateDevSC(NULL, 5 /* WARP */, NULL, 0, feature_levels, 2, 7,
                      &scd, &swapchain, &dev, &fl, &ctx);
  }
  if (hr < 0 || !dev || !ctx || !swapchain) {
    fail_hr("DEVICE", hr, 2);
  }
  print_str("DX11_CUBE_DEVICE_OK\n");

  const GUID iid_tex2d = {0x6f15aaf2u, 0xd208u, 0x4e89u, {0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu}};
  ID3D11Texture2D* backbuffer = NULL;
  hr = swapchain->lpVtbl->GetBuffer(swapchain, 0, &iid_tex2d, (void**)&backbuffer);
  if (hr < 0 || !backbuffer) {
    fail_hr("SWAPCHAIN", hr, 3);
  }
  ID3D11RenderTargetView* rtv = NULL;
  hr = dev->lpVtbl->CreateRenderTargetView(dev, backbuffer, NULL, &rtv);
  backbuffer->lpVtbl->Release(backbuffer);
  if (hr < 0 || !rtv) {
    fail_hr("SWAPCHAIN", hr, 3);
  }
  print_str("DX11_CUBE_SWAPCHAIN_OK\n");

  /* Depth texture (256x256, DXGI_FORMAT_D32_FLOAT = 40) + DSV + DepthStencilState */
  D3D11_TEXTURE2D_DESC depth_desc;
  memset(&depth_desc, 0, sizeof(depth_desc));
  depth_desc.Width = D3D11_WINDOW_SIZE;
  depth_desc.Height = D3D11_WINDOW_SIZE;
  depth_desc.MipLevels = 1;
  depth_desc.ArraySize = 1;
  depth_desc.Format = 40; /* DXGI_FORMAT_D32_FLOAT */
  depth_desc.SampleDesc.Count = 1;
  depth_desc.SampleDesc.Quality = 0;
  depth_desc.Usage = 0; /* D3D11_USAGE_DEFAULT */
  depth_desc.BindFlags = 0x40u; /* D3D11_BIND_DEPTH_STENCIL */

  ID3D11Texture2D* depth_tex = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &depth_desc, NULL, &depth_tex);
  if (hr < 0 || !depth_tex) {
    fail_hr("RESOURCES", hr, 4);
  }
  ID3D11DepthStencilView* dsv = NULL;
  hr = dev->lpVtbl->CreateDepthStencilView(dev, depth_tex, NULL, &dsv);
  depth_tex->lpVtbl->Release(depth_tex);
  if (hr < 0 || !dsv) {
    fail_hr("RESOURCES", hr, 4);
  }

  D3D11_DEPTH_STENCIL_DESC ds_desc;
  memset(&ds_desc, 0, sizeof(ds_desc));
  ds_desc.DepthEnable = 1;
  ds_desc.DepthWriteMask = 1; /* D3D11_DEPTH_WRITE_MASK_ALL */
  ds_desc.DepthFunc = 2; /* D3D11_COMPARISON_LESS */
  ds_desc.StencilEnable = 0;
  ds_desc.StencilReadMask = 0xffu;
  ds_desc.StencilWriteMask = 0xffu;
  ds_desc.FrontFace.StencilFailOp = 1;
  ds_desc.FrontFace.StencilDepthFailOp = 1;
  ds_desc.FrontFace.StencilPassOp = 1;
  ds_desc.FrontFace.StencilFunc = 8;
  ds_desc.BackFace = ds_desc.FrontFace;

  ID3D11DepthStencilState* ds_state = NULL;
  hr = dev->lpVtbl->CreateDepthStencilState(dev, &ds_desc, &ds_state);
  if (hr < 0 || !ds_state) {
    fail_hr("RESOURCES", hr, 4);
  }

#if D3D11_USE_BCN
  /* 64x64 4-quadrant texture pre-compressed to DXGI_FORMAT_BC1_UNORM (16x16 8-byte blocks) */
  static const uint16_t bc1_quad_c0[4] = {
      0xF8A2u, /* (255, 20, 20) */
      0x17E2u, /* (20, 255, 20) */
      0x10BFu, /* (20, 20, 255) */
      0xFFE2u, /* (255, 255, 20) */
  };
  static uint8_t bc1_blocks[16 * 16 * 8];
  for (int by = 0; by < 16; ++by) {
    for (int bx = 0; bx < 16; ++bx) {
      int q = ((by >= 8) ? 2 : 0) | ((bx >= 8) ? 1 : 0);
      uint16_t c0 = bc1_quad_c0[q];
      size_t off = (size_t)(by * 16 + bx) * 8u;
      bc1_blocks[off + 0] = (uint8_t)(c0 & 0xFFu);
      bc1_blocks[off + 1] = (uint8_t)((c0 >> 8) & 0xFFu);
      bc1_blocks[off + 2] = 0u;
      bc1_blocks[off + 3] = 0u;
      bc1_blocks[off + 4] = 0u;
      bc1_blocks[off + 5] = 0u;
      bc1_blocks[off + 6] = 0u;
      bc1_blocks[off + 7] = 0u;
    }
  }

  D3D11_TEXTURE2D_DESC tex_desc;
  memset(&tex_desc, 0, sizeof(tex_desc));
  tex_desc.Width = 64;
  tex_desc.Height = 64;
  tex_desc.MipLevels = 1;
  tex_desc.ArraySize = 1;
  tex_desc.Format = 71; /* DXGI_FORMAT_BC1_UNORM */
  tex_desc.SampleDesc.Count = 1;
  tex_desc.SampleDesc.Quality = 0;
  tex_desc.Usage = 0; /* D3D11_USAGE_DEFAULT */
  tex_desc.BindFlags = 0x08u; /* D3D11_BIND_SHADER_RESOURCE */

  D3D11_SUBRESOURCE_DATA tex_init;
  memset(&tex_init, 0, sizeof(tex_init));
  tex_init.pSysMem = bc1_blocks;
  tex_init.SysMemPitch = 16u * 8u;
#elif D3D11_USE_BC3
  /* 64x64 4-quadrant texture pre-compressed to DXGI_FORMAT_BC3_UNORM (16x16 16-byte blocks) */
  static const uint16_t bc3_quad_c0[4] = {
      0xF8A2u, /* (255, 20, 20) */
      0x17E2u, /* (20, 255, 20) */
      0x10BFu, /* (20, 20, 255) */
      0xFFE2u, /* (255, 255, 20) */
  };
  static uint8_t bc3_blocks[16 * 16 * 16];
  for (int by = 0; by < 16; ++by) {
    for (int bx = 0; bx < 16; ++bx) {
      int q = ((by >= 8) ? 2 : 0) | ((bx >= 8) ? 1 : 0);
      uint16_t c0 = bc3_quad_c0[q];
      size_t off = (size_t)(by * 16 + bx) * 16u;
      /* Smooth alpha block (alpha0=255, alpha1=224, 3-bit smooth indices) */
      bc3_blocks[off + 0] = 255u;
      bc3_blocks[off + 1] = 224u;
      bc3_blocks[off + 2] = 0x49u;
      bc3_blocks[off + 3] = 0x92u;
      bc3_blocks[off + 4] = 0x24u;
      bc3_blocks[off + 5] = 0x49u;
      bc3_blocks[off + 6] = 0x92u;
      bc3_blocks[off + 7] = 0x24u;
      /* Color block (BC1 opaque endpoint) */
      bc3_blocks[off + 8] = (uint8_t)(c0 & 0xFFu);
      bc3_blocks[off + 9] = (uint8_t)((c0 >> 8) & 0xFFu);
      bc3_blocks[off + 10] = 0u;
      bc3_blocks[off + 11] = 0u;
      bc3_blocks[off + 12] = 0u;
      bc3_blocks[off + 13] = 0u;
      bc3_blocks[off + 14] = 0u;
      bc3_blocks[off + 15] = 0u;
    }
  }

  D3D11_TEXTURE2D_DESC tex_desc;
  memset(&tex_desc, 0, sizeof(tex_desc));
  tex_desc.Width = 64;
  tex_desc.Height = 64;
  tex_desc.MipLevels = 1;
  tex_desc.ArraySize = 1;
  tex_desc.Format = 77; /* DXGI_FORMAT_BC3_UNORM */
  tex_desc.SampleDesc.Count = 1;
  tex_desc.SampleDesc.Quality = 0;
  tex_desc.Usage = 0; /* D3D11_USAGE_DEFAULT */
  tex_desc.BindFlags = 0x08u; /* D3D11_BIND_SHADER_RESOURCE */

  D3D11_SUBRESOURCE_DATA tex_init;
  memset(&tex_init, 0, sizeof(tex_init));
  tex_init.pSysMem = bc3_blocks;
  tex_init.SysMemPitch = 16u * 16u;
#else
  /* 64x64 4-quadrant RGBA8 texture + SRV + Sampler */
  static uint8_t tex_pixels[64 * 64 * 4];
  for (int y = 0; y < 64; ++y) {
    for (int x = 0; x < 64; ++x) {
      size_t idx = (size_t)(y * 64 + x) * 4u;
      if (y < 32 && x < 32) {
        tex_pixels[idx + 0] = 255; tex_pixels[idx + 1] = 20;  tex_pixels[idx + 2] = 20;  tex_pixels[idx + 3] = 255;
      } else if (y < 32 && x >= 32) {
        tex_pixels[idx + 0] = 20;  tex_pixels[idx + 1] = 255; tex_pixels[idx + 2] = 20;  tex_pixels[idx + 3] = 255;
      } else if (y >= 32 && x < 32) {
        tex_pixels[idx + 0] = 20;  tex_pixels[idx + 1] = 20;  tex_pixels[idx + 2] = 255; tex_pixels[idx + 3] = 255;
      } else {
        tex_pixels[idx + 0] = 255; tex_pixels[idx + 1] = 255; tex_pixels[idx + 2] = 20;  tex_pixels[idx + 3] = 255;
      }
    }
  }

  D3D11_TEXTURE2D_DESC tex_desc;
  memset(&tex_desc, 0, sizeof(tex_desc));
  tex_desc.Width = 64;
  tex_desc.Height = 64;
  tex_desc.MipLevels = 1;
  tex_desc.ArraySize = 1;
  tex_desc.Format = 28; /* DXGI_FORMAT_R8G8B8A8_UNORM */
  tex_desc.SampleDesc.Count = 1;
  tex_desc.SampleDesc.Quality = 0;
  tex_desc.Usage = 0; /* D3D11_USAGE_DEFAULT */
  tex_desc.BindFlags = 0x08u; /* D3D11_BIND_SHADER_RESOURCE */

  D3D11_SUBRESOURCE_DATA tex_init;
  memset(&tex_init, 0, sizeof(tex_init));
  tex_init.pSysMem = tex_pixels;
  tex_init.SysMemPitch = 64u * 4u;
#endif

  ID3D11Texture2D* tex = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &tex_desc, &tex_init, &tex);
  if (hr < 0 || !tex) {
    fail_hr("RESOURCES", hr, 4);
  }
  ID3D11ShaderResourceView* srv = NULL;
  hr = dev->lpVtbl->CreateShaderResourceView(dev, tex, NULL, &srv);
  tex->lpVtbl->Release(tex);
  if (hr < 0 || !srv) {
    fail_hr("RESOURCES", hr, 4);
  }

  D3D11_SAMPLER_DESC samp_desc;
  memset(&samp_desc, 0, sizeof(samp_desc));
  samp_desc.Filter = 0; /* D3D11_FILTER_MIN_MAG_MIP_POINT */
  samp_desc.AddressU = 1; /* D3D11_TEXTURE_ADDRESS_WRAP */
  samp_desc.AddressV = 1;
  samp_desc.AddressW = 1;
  samp_desc.MaxAnisotropy = 1;
  samp_desc.ComparisonFunc = 1; /* D3D11_COMPARISON_NEVER */
  samp_desc.MaxLOD = 3.402823466e+38f;

  ID3D11SamplerState* sampler = NULL;
  hr = dev->lpVtbl->CreateSamplerState(dev, &samp_desc, &sampler);
  if (hr < 0 || !sampler) {
    fail_hr("RESOURCES", hr, 4);
  }

  /* 24 cube vertices (6 faces * 4 corners) + 36 uint16 indices (CW front-facing in LH) */
  static const CubeVertex verts[24] = {
      /* Front (-Z) */
      {-0.85f,  0.85f, -0.85f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f,  0.85f, -0.85f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f, -0.85f, -0.85f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f, -0.85f, -0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      /* Back (+Z) */
      { 0.85f,  0.85f,  0.85f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f,  0.85f,  0.85f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f, -0.85f,  0.85f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f, -0.85f,  0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      /* Left (-X) */
      {-0.85f,  0.85f,  0.85f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f,  0.85f, -0.85f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f, -0.85f, -0.85f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f, -0.85f,  0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      /* Right (+X) */
      { 0.85f,  0.85f, -0.85f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f,  0.85f,  0.85f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f, -0.85f,  0.85f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f, -0.85f, -0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      /* Top (+Y) */
      {-0.85f,  0.85f,  0.85f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f,  0.85f,  0.85f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f,  0.85f, -0.85f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f,  0.85f, -0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      /* Bottom (-Y) */
      {-0.85f, -0.85f, -0.85f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f, -0.85f, -0.85f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f},
      { 0.85f, -0.85f,  0.85f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
      {-0.85f, -0.85f,  0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f},
  };
  static const uint16_t indices[36] = {
       0,  1,  2,   0,  2,  3,
       4,  5,  6,   4,  6,  7,
       8,  9, 10,   8, 10, 11,
      12, 13, 14,  12, 14, 15,
      16, 17, 18,  16, 18, 19,
      20, 21, 22,  20, 22, 23,
  };

  D3D11_BUFFER_DESC vb_desc;
  memset(&vb_desc, 0, sizeof(vb_desc));
  vb_desc.ByteWidth = sizeof(verts);
#if D3D11_DYNAMIC_VB
  vb_desc.Usage = 2; /* D3D11_USAGE_DYNAMIC */
  vb_desc.BindFlags = 1; /* D3D11_BIND_VERTEX_BUFFER */
  vb_desc.CPUAccessFlags = 0x10000u; /* D3D11_CPU_ACCESS_WRITE */
#else
  vb_desc.Usage = 0;
  vb_desc.BindFlags = 1; /* D3D11_BIND_VERTEX_BUFFER */
#endif
  D3D11_SUBRESOURCE_DATA vb_init = {verts, 0, 0};
  ID3D11Buffer* vb = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &vb_desc, &vb_init, &vb);
  if (hr < 0 || !vb) {
    fail_hr("RESOURCES", hr, 4);
  }

  D3D11_BUFFER_DESC ib_desc;
  memset(&ib_desc, 0, sizeof(ib_desc));
  ib_desc.ByteWidth = sizeof(indices);
  ib_desc.Usage = 0;
  ib_desc.BindFlags = 2; /* D3D11_BIND_INDEX_BUFFER */
  D3D11_SUBRESOURCE_DATA ib_init = {indices, 0, 0};
  ID3D11Buffer* ib = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &ib_desc, &ib_init, &ib);
  if (hr < 0 || !ib) {
    fail_hr("RESOURCES", hr, 4);
  }

  D3D11_BUFFER_DESC cb_desc;
  memset(&cb_desc, 0, sizeof(cb_desc));
  cb_desc.ByteWidth = 64;
  cb_desc.Usage = 0;
  cb_desc.BindFlags = 4; /* D3D11_BIND_CONSTANT_BUFFER */
  ID3D11Buffer* cb = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &cb_desc, NULL, &cb);
  if (hr < 0 || !cb) {
    fail_hr("RESOURCES", hr, 4);
  }
  print_str("DX11_CUBE_RESOURCES_OK\n");

  HMODULE comp_mod = LoadLibraryA("d3dcompiler_47.dll");
  if (!comp_mod) {
    fail_hr("SHADERS", (HRESULT)0x8007007Eu, 5);
  }
  PFN_D3DCompile pD3DCompile = (PFN_D3DCompile)GetProcAddress(comp_mod, "D3DCompile");
  if (!pD3DCompile) {
    fail_hr("SHADERS", (HRESULT)0x8007007Fu, 5);
  }

  const char* vs_src =
      "cbuffer CB0 : register(b0) { row_major float4x4 mvp; };\n"
      "struct VSIn { float3 pos : POSITION; float2 uv : TEXCOORD; float3 col : COLOR; };\n"
      "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD; float3 col : COLOR; };\n"
      "VSOut main(VSIn i) {\n"
      "  VSOut o;\n"
      "  o.pos = mul(float4(i.pos, 1.0), mvp);\n"
      "  o.uv = i.uv;\n"
      "  o.col = i.col;\n"
      "  return o;\n"
      "}\n";
  const char* ps_src =
      "Texture2D tex0 : register(t0);\n"
      "SamplerState smp0 : register(s0);\n"
      "struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD; float3 col : COLOR; };\n"
      "float4 main(PSIn i) : SV_Target {\n"
      "  float4 t = tex0.Sample(smp0, i.uv);\n"
      "  return float4(t.rgb * i.col, 1.0);\n"
      "}\n";

  ID3DBlob* vs_blob = NULL;
  ID3DBlob* ps_blob = NULL;
  ID3DBlob* err_blob = NULL;
  hr = pD3DCompile(vs_src, cstr_len(vs_src), "vs.hlsl", NULL, NULL, "main", "vs_4_0", 0, 0, &vs_blob, &err_blob);
  if (err_blob) {
    err_blob->lpVtbl->Release(err_blob);
    err_blob = NULL;
  }
  if (hr < 0 || !vs_blob) {
    fail_hr("SHADERS", hr, 5);
  }
  hr = pD3DCompile(ps_src, cstr_len(ps_src), "ps.hlsl", NULL, NULL, "main", "ps_4_0", 0, 0, &ps_blob, &err_blob);
  if (err_blob) {
    err_blob->lpVtbl->Release(err_blob);
    err_blob = NULL;
  }
  if (hr < 0 || !ps_blob) {
    fail_hr("SHADERS", hr, 5);
  }

  ID3D11VertexShader* vs = NULL;
  hr = dev->lpVtbl->CreateVertexShader(
      dev, vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob), NULL, &vs);
  if (hr < 0 || !vs) {
    fail_hr("SHADERS", hr, 5);
  }
  ID3D11PixelShader* ps = NULL;
  hr = dev->lpVtbl->CreatePixelShader(
      dev, ps_blob->lpVtbl->GetBufferPointer(ps_blob), ps_blob->lpVtbl->GetBufferSize(ps_blob), NULL, &ps);
  if (hr < 0 || !ps) {
    fail_hr("SHADERS", hr, 5);
  }

  const D3D11_INPUT_ELEMENT_DESC layout_desc[3] = {
      {"POSITION", 0, 6 /* R32G32B32_FLOAT */, 0, 0, 0, 0},
      {"TEXCOORD", 0, 16 /* R32G32_FLOAT */, 0, 12, 0, 0},
      {"COLOR", 0, 6 /* R32G32B32_FLOAT */, 0, 20, 0, 0},
  };
  ID3D11InputLayout* input_layout = NULL;
  hr = dev->lpVtbl->CreateInputLayout(
      dev, layout_desc, 3,
      vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob),
      &input_layout);
  vs_blob->lpVtbl->Release(vs_blob);
  ps_blob->lpVtbl->Release(ps_blob);
  if (hr < 0 || !input_layout) {
    fail_hr("SHADERS", hr, 5);
  }
  print_str("DX11_CUBE_SHADERS_OK\n");

  const float clear_color[4] = {16.0f / 255.0f, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f};
  const D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)D3D11_WINDOW_SIZE, (float)D3D11_WINDOW_SIZE, 0.0f, 1.0f};
  const UINT stride = sizeof(CubeVertex);
  const UINT offset = 0;

  for (int frame = 0; frame < 10; ++frame) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, 1 /* PM_REMOVE */)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }

    float mvp[16];
    build_mvp(mvp, 0.55f + (float)frame * 0.06f, 0.42f);
    ctx->lpVtbl->UpdateSubresource(ctx, cb, 0, NULL, mvp, 0, 0);

#if D3D11_DYNAMIC_VB
    {
      D3D11_MAPPED_SUBRESOURCE mapped;
      memset(&mapped, 0, sizeof(mapped));
      hr = ctx->lpVtbl->Map(ctx, vb, 0, 4 /* D3D11_MAP_WRITE_DISCARD */, 0, &mapped);
      if (hr < 0 || !mapped.pData) {
        fail_hr("PRESENT", hr, 6);
      }
      memcpy(mapped.pData, verts, sizeof(verts));
      ctx->lpVtbl->Unmap(ctx, vb, 0);
    }
#endif

    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, dsv);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, ds_state, 0);
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear_color);
    ctx->lpVtbl->ClearDepthStencilView(ctx, dsv, 1 /* D3D11_CLEAR_DEPTH */, 1.0f, 0);
    ctx->lpVtbl->IASetInputLayout(ctx, input_layout);
    ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
    ctx->lpVtbl->IASetIndexBuffer(ctx, ib, 57 /* DXGI_FORMAT_R16_UINT */, 0);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, 4 /* D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST */);
    ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cb);
    ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &srv);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &sampler);
#if !D3D11_NO_DRAW
    ctx->lpVtbl->DrawIndexed(ctx, 36, 0, 0);
#endif
    hr = swapchain->lpVtbl->Present(swapchain, 0, 0);
    if (hr < 0) {
      fail_hr("PRESENT", hr, 6);
    }
    if (frame == 0) {
      print_str("DX11_CUBE_FRAME0_OK\n");
    }
  }
  print_str("DX11_CUBE_FRAMES_OK\n");

#if D3D11_HOLD_MS > 0
  Sleep((DWORD)D3D11_HOLD_MS);
#endif

  (void)hwnd;
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
