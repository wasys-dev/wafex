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

#ifndef D3D11_DYNAMIC_VB
#define D3D11_DYNAMIC_VB 0
#endif

#ifndef D3D11_USE_BCN
#define D3D11_USE_BCN 0
#endif

#ifndef D3D11_USE_BC3
#define D3D11_USE_BC3 0
#endif

#ifndef D3D11_INTERACTIVE
#define D3D11_INTERACTIVE 0
#endif

#ifndef D3D11_INTERACTIVE_WAIT_MS
#define D3D11_INTERACTIVE_WAIT_MS 45000u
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

typedef struct { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID;
typedef struct { int32_t x; int32_t y; } POINT;
typedef struct { HWND hwnd; UINT message; WPARAM wParam; LPARAM lParam; DWORD time; POINT pt; } MSG;
typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);

typedef struct {
  UINT cbSize; UINT style; WNDPROC lpfnWndProc; int cbClsExtra; int cbWndExtra;
  HINSTANCE hInstance; HICON hIcon; HCURSOR hCursor; HBRUSH hbrBackground;
  LPCSTR lpszMenuName; LPCSTR lpszClassName; HICON hIconSm;
} WNDCLASSEXA;

typedef struct { UINT Numerator; UINT Denominator; } DXGI_RATIONAL;
typedef struct { UINT Width; UINT Height; DXGI_RATIONAL RefreshRate; UINT Format; UINT ScanlineOrdering; UINT Scaling; } DXGI_MODE_DESC;
typedef struct { UINT Count; UINT Quality; } DXGI_SAMPLE_DESC;
typedef struct {
  DXGI_MODE_DESC BufferDesc; DXGI_SAMPLE_DESC SampleDesc; UINT BufferUsage;
  UINT BufferCount; HWND OutputWindow; BOOL Windowed; UINT SwapEffect; UINT Flags;
} DXGI_SWAP_CHAIN_DESC;

typedef struct { UINT ByteWidth; UINT Usage; UINT BindFlags; UINT CPUAccessFlags; UINT MiscFlags; UINT StructureByteStride; } D3D11_BUFFER_DESC;
typedef struct {
  UINT Width; UINT Height; UINT MipLevels; UINT ArraySize; UINT Format;
  DXGI_SAMPLE_DESC SampleDesc; UINT Usage; UINT BindFlags; UINT CPUAccessFlags; UINT MiscFlags;
} D3D11_TEXTURE2D_DESC;
typedef struct { void* pData; UINT RowPitch; UINT DepthPitch; } D3D11_MAPPED_SUBRESOURCE;
typedef struct { const void* pSysMem; UINT SysMemPitch; UINT SysMemSlicePitch; } D3D11_SUBRESOURCE_DATA;
typedef struct { UINT StencilFailOp; UINT StencilDepthFailOp; UINT StencilPassOp; UINT StencilFunc; } D3D11_DEPTH_STENCILOP_DESC;
typedef struct {
  BOOL DepthEnable; UINT DepthWriteMask; UINT DepthFunc; BOOL StencilEnable;
  uint8_t StencilReadMask; uint8_t StencilWriteMask;
  D3D11_DEPTH_STENCILOP_DESC FrontFace; D3D11_DEPTH_STENCILOP_DESC BackFace;
} D3D11_DEPTH_STENCIL_DESC;
typedef struct {
  BOOL BlendEnable; UINT SrcBlend; UINT DestBlend; UINT BlendOp;
  UINT SrcBlendAlpha; UINT DestBlendAlpha; UINT BlendOpAlpha; uint8_t RenderTargetWriteMask;
} D3D11_RENDER_TARGET_BLEND_DESC;
typedef struct {
  BOOL AlphaToCoverageEnable; BOOL IndependentBlendEnable;
  D3D11_RENDER_TARGET_BLEND_DESC RenderTarget[8];
} D3D11_BLEND_DESC;
typedef struct {
  UINT Filter; UINT AddressU; UINT AddressV; UINT AddressW; float MipLODBias;
  UINT MaxAnisotropy; UINT ComparisonFunc; float BorderColor[4]; float MinLOD; float MaxLOD;
} D3D11_SAMPLER_DESC;
typedef struct {
  LPCSTR SemanticName; UINT SemanticIndex; UINT Format; UINT InputSlot;
  UINT AlignedByteOffset; UINT InputSlotClass; UINT InstanceDataStepRate;
} D3D11_INPUT_ELEMENT_DESC;
typedef struct { float TopLeftX; float TopLeftY; float Width; float Height; float MinDepth; float MaxDepth; } D3D11_VIEWPORT;

typedef struct {
  float px, py, pz;
  float nx, ny, nz;
  float u, v;
} SceneVertex;

typedef struct {
  float mvp[16];
  float tint[4];
  float lightDir[4];
} SceneCB;

typedef struct ID3DBlob ID3DBlob;
typedef struct IDXGISwapChain IDXGISwapChain;
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;
typedef struct ID3D11Texture2D ID3D11Texture2D;
typedef struct ID3D11RenderTargetView ID3D11RenderTargetView;
typedef struct ID3D11DepthStencilView ID3D11DepthStencilView;
typedef struct ID3D11DepthStencilState ID3D11DepthStencilState;
typedef struct ID3D11BlendState ID3D11BlendState;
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
struct ID3DBlob { const ID3DBlobVtbl* lpVtbl; };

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
struct ID3D11BlendState { const ID3D11DeviceChildVtbl* lpVtbl; };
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
struct IDXGISwapChain { const IDXGISwapChainVtbl* lpVtbl; };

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
  HRESULT (*CreateBlendState)(ID3D11Device*, const D3D11_BLEND_DESC*, ID3D11BlendState**); /* 20 */
  HRESULT (*CreateDepthStencilState)(ID3D11Device*, const D3D11_DEPTH_STENCIL_DESC*, ID3D11DepthStencilState**); /* 21 */
  void* CreateRasterizerState;                                          /* 22 */
  HRESULT (*CreateSamplerState)(ID3D11Device*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**); /* 23 */
} ID3D11DeviceVtbl;
struct ID3D11Device { const ID3D11DeviceVtbl* lpVtbl; };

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
  HRESULT (*Map)(ID3D11DeviceContext*, void* pResource, UINT Subresource, UINT MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource);
  void (*Unmap)(ID3D11DeviceContext*, void* pResource, UINT Subresource); /* 14..15 */
  void (*PSSetConstantBuffers)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*); /* 16 */
  void (*IASetInputLayout)(ID3D11DeviceContext*, ID3D11InputLayout*);   /* 17 */
  void (*IASetVertexBuffers)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*); /* 18 */
  void (*IASetIndexBuffer)(ID3D11DeviceContext*, ID3D11Buffer*, UINT Format, UINT Offset); /* 19 */
  void* DrawIndexedInstanced; void* DrawInstanced;                      /* 20..21 */
  void* GSSetConstantBuffers; void* GSSetShader;                        /* 22..23 */
  void (*IASetPrimitiveTopology)(ID3D11DeviceContext*, UINT Topology);  /* 24 */
  void* VSSetShaderResources; void* VSSetSamplers;                      /* 25..26 */
  void* Begin; void* End; void* GetData; void* SetPredication;          /* 27..30 */
  void* GSSetShaderResources; void* GSSetSamplers;                      /* 31..32 */
  void (*OMSetRenderTargets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*); /* 33 */
  void* OMSetRenderTargetsAndUnorderedAccessViews;                      /* 34 */
  void (*OMSetBlendState)(ID3D11DeviceContext*, ID3D11BlendState*, const float BlendFactor[4], UINT SampleMask); /* 35 */
  void (*OMSetDepthStencilState)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT StencilRef); /* 36 */
  void* SOSetTargets; void* DrawAuto;                                   /* 37..38 */
  void* DrawIndexedInstancedIndirect; void* DrawInstancedIndirect;      /* 39..40 */
  void* Dispatch; void* DispatchIndirect; void* RSSetState;             /* 41..43 */
  void (*RSSetViewports)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*); /* 44 */
  void* RSSetScissorRects; void* CopySubresourceRegion; void* CopyResource; /* 45..47 */
  void (*UpdateSubresource)(ID3D11DeviceContext*, void*, UINT, const void*, const void*, UINT, UINT); /* 48 */
  void* CopyStructureCount;                                             /* 49 */
  void (*ClearRenderTargetView)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const float ColorRGBA[4]); /* 50 */
  void* ClearUnorderedAccessViewUint; void* ClearUnorderedAccessViewFloat; /* 51..52 */
  void (*ClearDepthStencilView)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT ClearFlags, float Depth, uint8_t Stencil); /* 53 */
} ID3D11DeviceContextVtbl;
struct ID3D11DeviceContext { const ID3D11DeviceContextVtbl* lpVtbl; };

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
__declspec(dllimport) DWORD GetTickCount(void);

__declspec(dllimport) WORD RegisterClassExA(const WNDCLASSEXA* lpwcx);
__declspec(dllimport) HWND CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void* lpParam);
__declspec(dllimport) LRESULT DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) BOOL ShowWindow(HWND hWnd, int nCmdShow);
__declspec(dllimport) BOOL UpdateWindow(HWND hWnd);
__declspec(dllimport) BOOL SetForegroundWindow(HWND hWnd);
__declspec(dllimport) HWND SetFocus(HWND hWnd);
__declspec(dllimport) BOOL PeekMessageA(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg);
__declspec(dllimport) BOOL TranslateMessage(const MSG* lpMsg);
__declspec(dllimport) LRESULT DispatchMessageA(const MSG* lpMsg);

typedef HRESULT (*PFN_D3D11CreateDeviceAndSwapChain)(
    void*, UINT, HMODULE, UINT, const UINT*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, UINT*, ID3D11DeviceContext**);
typedef HRESULT (*PFN_D3DCompile)(
    const void*, size_t, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
    UINT, UINT, ID3DBlob**, ID3DBlob**);

static size_t cstr_len(const char* s) { size_t n = 0; while (s[n]) ++n; return n; }

static void print_str(const char* s) {
  HANDLE h = GetStdHandle((DWORD)-11);
  DWORD written = 0;
  WriteFile(h, s, (DWORD)cstr_len(s), &written, NULL);
  FlushFileBuffers(h);
}

static void fail_hr(const char* stage, HRESULT hr, UINT exit_code) {
  char buf[96];
  size_t pos = 0;
  const char* pfx = "DX11_SCENE_";
  for (size_t i = 0; pfx[i]; ++i) buf[pos++] = pfx[i];
  for (size_t i = 0; stage[i] && pos < 64; ++i) buf[pos++] = stage[i];
  const char* mid = "_FAIL=0x";
  for (size_t i = 0; mid[i]; ++i) buf[pos++] = mid[i];
  const uint32_t u = (uint32_t)hr;
  const char* hex = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) buf[pos++] = hex[(u >> shift) & 0xfu];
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
          a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
          a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
    }
  }
}

static void build_mvp(float out[16], float yaw, float pitch, float tx, float tz) {
  float cy = my_cosf(yaw), sy = my_sinf(yaw);
  float cx = my_cosf(pitch), sx = my_sinf(pitch);
  float ry[16] = {cy, 0, -sy, 0, 0, 1, 0, 0, sy, 0, cy, 0, 0, 0, 0, 1};
  float rx[16] = {1, 0, 0, 0, 0, cx, sx, 0, 0, -sx, cx, 0, 0, 0, 0, 1};
  float view[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, tx, 0.0f, tz, 1};
  const float zn = 0.5f, zf = 20.0f, q = zf / (zf - zn);
  float proj[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, q, 1, 0, 0, -zn * q, 0};
  float m1[16], m2[16];
  mat4_mul(m1, ry, rx);
  mat4_mul(m2, m1, view);
  mat4_mul(out, m2, proj);
}

static volatile uint32_t g_interactive_input_seen = 0;
static volatile uint32_t g_interactive_key_count = 0;
static volatile uint32_t g_interactive_move_count = 0;
static volatile uint32_t g_interactive_click_count = 0;

static void append_u32(char* buf, size_t* pos, size_t cap, uint32_t val) {
  char digits[16];
  size_t n = 0;
  if (val == 0) {
    digits[n++] = '0';
  } else {
    while (val > 0 && n < sizeof(digits)) {
      digits[n++] = (char)('0' + (val % 10u));
      val /= 10u;
    }
  }
  while (n > 0 && *pos + 1 < cap) {
    buf[(*pos)++] = digits[--n];
  }
}

static void print_interactive_counts(const char* prefix, uint32_t keys, uint32_t moves, uint32_t clicks) {
  char buf[160];
  size_t pos = 0;
  for (size_t i = 0; prefix[i] && pos + 1 < sizeof(buf); ++i) buf[pos++] = prefix[i];
  const char* k_lbl = " key=";
  for (size_t i = 0; k_lbl[i] && pos + 1 < sizeof(buf); ++i) buf[pos++] = k_lbl[i];
  append_u32(buf, &pos, sizeof(buf), keys);
  const char* m_lbl = " move=";
  for (size_t i = 0; m_lbl[i] && pos + 1 < sizeof(buf); ++i) buf[pos++] = m_lbl[i];
  append_u32(buf, &pos, sizeof(buf), moves);
  const char* c_lbl = " click=";
  for (size_t i = 0; c_lbl[i] && pos + 1 < sizeof(buf); ++i) buf[pos++] = c_lbl[i];
  append_u32(buf, &pos, sizeof(buf), clicks);
  if (pos + 1 < sizeof(buf)) buf[pos++] = '\n';
  buf[pos] = '\0';
  print_str(buf);
}

static LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
#if D3D11_INTERACTIVE
  if (msg == 0x0100u || msg == 0x0102u || msg == 0x0104u) { /* WM_KEYDOWN / WM_CHAR / WM_SYSKEYDOWN */
    ++g_interactive_key_count;
    g_interactive_input_seen = 1;
  } else if (msg == 0x0200u) { /* WM_MOUSEMOVE */
    ++g_interactive_move_count;
    g_interactive_input_seen = 1;
  } else if (msg == 0x0201u || msg == 0x0202u || msg == 0x0204u || msg == 0x0207u) { /* WM_*BUTTON* */
    ++g_interactive_click_count;
    g_interactive_input_seen = 1;
  }
#endif
  return DefWindowProcA(hwnd, msg, wp, lp);
}

void mainCRTStartup(void) {
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexDx11SceneWnd";

  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = 0x0003u;
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);

#if D3D11_INTERACTIVE
  HWND hwnd = CreateWindowExA(
      0x00000008u /* WS_EX_TOPMOST */, cls_name, "FEX D3D11 Scene", 0x90000000u,
      0, 0, 640, 480, NULL, NULL, hinst, NULL);
#else
  HWND hwnd = CreateWindowExA(
      0, cls_name, "FEX D3D11 Scene", 0x90000000u,
      0, 0, D3D11_WINDOW_SIZE, D3D11_WINDOW_SIZE, NULL, NULL, hinst, NULL);
#endif
  if (!hwnd) fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);
  ShowWindow(hwnd, 1);
  UpdateWindow(hwnd);
#if D3D11_INTERACTIVE
  SetForegroundWindow(hwnd);
  SetFocus(hwnd);
#endif
  print_str("DX11_SCENE_CREATEWIN_OK\n");

  HMODULE d3d11_mod = LoadLibraryA("d3d11.dll");
  if (!d3d11_mod) fail_hr("DEVICE", (HRESULT)0x8007007Eu, 2);
  PFN_D3D11CreateDeviceAndSwapChain pCreateDevSC =
      (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(d3d11_mod, "D3D11CreateDeviceAndSwapChain");
  if (!pCreateDevSC) fail_hr("DEVICE", (HRESULT)0x8007007Fu, 2);

  DXGI_SWAP_CHAIN_DESC scd;
  memset(&scd, 0, sizeof(scd));
  scd.BufferDesc.Width = D3D11_WINDOW_SIZE;
  scd.BufferDesc.Height = D3D11_WINDOW_SIZE;
  scd.BufferDesc.RefreshRate.Numerator = 60;
  scd.BufferDesc.RefreshRate.Denominator = 1;
  scd.BufferDesc.Format = 87; /* DXGI_FORMAT_B8G8R8A8_UNORM */
  scd.SampleDesc.Count = 1;
  scd.BufferUsage = 0x20u;
  scd.BufferCount = 1;
  scd.OutputWindow = hwnd;
  scd.Windowed = 1;

  const UINT feature_levels[2] = {0xb000u, 0xa000u};
  IDXGISwapChain* swapchain = NULL;
  ID3D11Device* dev = NULL;
  ID3D11DeviceContext* ctx = NULL;
  UINT fl = 0;
  HRESULT hr = pCreateDevSC(NULL, 1, NULL, 0, feature_levels, 2, 7, &scd, &swapchain, &dev, &fl, &ctx);
  if (hr < 0) hr = pCreateDevSC(NULL, 5, NULL, 0, feature_levels, 2, 7, &scd, &swapchain, &dev, &fl, &ctx);
  if (hr < 0 || !dev || !ctx || !swapchain) fail_hr("DEVICE", hr, 2);
  print_str("DX11_SCENE_DEVICE_OK\n");

  const GUID iid_tex2d = {0x6f15aaf2u, 0xd208u, 0x4e89u, {0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu}};
  ID3D11Texture2D* backbuffer = NULL;
  hr = swapchain->lpVtbl->GetBuffer(swapchain, 0, &iid_tex2d, (void**)&backbuffer);
  if (hr < 0 || !backbuffer) fail_hr("SWAPCHAIN", hr, 3);
  ID3D11RenderTargetView* rtv = NULL;
  hr = dev->lpVtbl->CreateRenderTargetView(dev, backbuffer, NULL, &rtv);
  backbuffer->lpVtbl->Release(backbuffer);
  if (hr < 0 || !rtv) fail_hr("SWAPCHAIN", hr, 3);
  print_str("DX11_SCENE_SWAPCHAIN_OK\n");

  /* Depth buffer */
  D3D11_TEXTURE2D_DESC depth_desc;
  memset(&depth_desc, 0, sizeof(depth_desc));
  depth_desc.Width = D3D11_WINDOW_SIZE;
  depth_desc.Height = D3D11_WINDOW_SIZE;
  depth_desc.MipLevels = 1;
  depth_desc.ArraySize = 1;
  depth_desc.Format = 40; /* DXGI_FORMAT_D32_FLOAT */
  depth_desc.SampleDesc.Count = 1;
  depth_desc.BindFlags = 0x40u;
  ID3D11Texture2D* depth_tex = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &depth_desc, NULL, &depth_tex);
  if (hr < 0 || !depth_tex) fail_hr("RESOURCES", hr, 4);
  ID3D11DepthStencilView* dsv = NULL;
  hr = dev->lpVtbl->CreateDepthStencilView(dev, depth_tex, NULL, &dsv);
  depth_tex->lpVtbl->Release(depth_tex);
  if (hr < 0 || !dsv) fail_hr("RESOURCES", hr, 4);

  D3D11_DEPTH_STENCIL_DESC ds_desc;
  memset(&ds_desc, 0, sizeof(ds_desc));
  ds_desc.DepthEnable = 1;
  ds_desc.DepthWriteMask = 1;
  ds_desc.DepthFunc = 2; /* LESS */
  ds_desc.StencilReadMask = 0xffu;
  ds_desc.StencilWriteMask = 0xffu;
  ds_desc.FrontFace.StencilFailOp = 1;
  ds_desc.FrontFace.StencilDepthFailOp = 1;
  ds_desc.FrontFace.StencilPassOp = 1;
  ds_desc.FrontFace.StencilFunc = 8;
  ds_desc.BackFace = ds_desc.FrontFace;
  ID3D11DepthStencilState* ds_state = NULL;
  hr = dev->lpVtbl->CreateDepthStencilState(dev, &ds_desc, &ds_state);
  if (hr < 0 || !ds_state) fail_hr("RESOURCES", hr, 4);

  /* Alpha BlendState for translucent foreground object */
  D3D11_BLEND_DESC blend_desc;
  memset(&blend_desc, 0, sizeof(blend_desc));
  blend_desc.RenderTarget[0].BlendEnable = 1;
  blend_desc.RenderTarget[0].SrcBlend = 5; /* SRC_ALPHA */
  blend_desc.RenderTarget[0].DestBlend = 6; /* INV_SRC_ALPHA */
  blend_desc.RenderTarget[0].BlendOp = 1; /* ADD */
  blend_desc.RenderTarget[0].SrcBlendAlpha = 2; /* ONE */
  blend_desc.RenderTarget[0].DestBlendAlpha = 1; /* ZERO */
  blend_desc.RenderTarget[0].BlendOpAlpha = 1; /* ADD */
  blend_desc.RenderTarget[0].RenderTargetWriteMask = 0x0fu;
  ID3D11BlendState* blend_state = NULL;
  hr = dev->lpVtbl->CreateBlendState(dev, &blend_desc, &blend_state);
  if (hr < 0 || !blend_state) fail_hr("RESOURCES", hr, 4);

  /* Pass 1 Offscreen RTT (64x64 R8G8B8A8_UNORM, BIND_RENDER_TARGET | BIND_SHADER_RESOURCE) */
  D3D11_TEXTURE2D_DESC rtt_desc;
  memset(&rtt_desc, 0, sizeof(rtt_desc));
  rtt_desc.Width = 64;
  rtt_desc.Height = 64;
  rtt_desc.MipLevels = 1;
  rtt_desc.ArraySize = 1;
  rtt_desc.Format = 28; /* R8G8B8A8_UNORM */
  rtt_desc.SampleDesc.Count = 1;
  rtt_desc.BindFlags = 0x20u | 0x08u; /* RENDER_TARGET | SHADER_RESOURCE */
  ID3D11Texture2D* rtt_tex = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &rtt_desc, NULL, &rtt_tex);
  if (hr < 0 || !rtt_tex) fail_hr("RESOURCES", hr, 4);
  ID3D11RenderTargetView* rtt_rtv = NULL;
  hr = dev->lpVtbl->CreateRenderTargetView(dev, rtt_tex, NULL, &rtt_rtv);
  if (hr < 0 || !rtt_rtv) fail_hr("RESOURCES", hr, 4);
  ID3D11ShaderResourceView* rtt_srv = NULL;
  hr = dev->lpVtbl->CreateShaderResourceView(dev, rtt_tex, NULL, &rtt_srv);
  rtt_tex->lpVtbl->Release(rtt_tex);
  if (hr < 0 || !rtt_srv) fail_hr("RESOURCES", hr, 4);

#if D3D11_USE_BCN || D3D11_USE_BC3
  static const uint16_t bcn_quad_c0[4] = {
      0xF8A2u, /* (255, 20, 20) */
      0x17E2u, /* (20, 255, 20) */
      0x10BFu, /* (20, 20, 255) */
      0xFFE2u, /* (255, 255, 20) */
  };
  D3D11_TEXTURE2D_DESC bcn_desc;
  memset(&bcn_desc, 0, sizeof(bcn_desc));
  bcn_desc.Width = 64;
  bcn_desc.Height = 64;
  bcn_desc.MipLevels = 1;
  bcn_desc.ArraySize = 1;
  bcn_desc.SampleDesc.Count = 1;
  bcn_desc.BindFlags = 0x08u; /* D3D11_BIND_SHADER_RESOURCE */
  D3D11_SUBRESOURCE_DATA bcn_init;
  memset(&bcn_init, 0, sizeof(bcn_init));
#if D3D11_USE_BC3
  static uint8_t bc3_blocks[16 * 16 * 16];
  for (int by = 0; by < 16; ++by) {
    for (int bx = 0; bx < 16; ++bx) {
      int q = ((by >= 8) ? 2 : 0) | ((bx >= 8) ? 1 : 0);
      uint16_t c0 = bcn_quad_c0[q];
      size_t off = (size_t)(by * 16 + bx) * 16u;
      bc3_blocks[off + 0] = 255u;
      bc3_blocks[off + 1] = 224u;
      bc3_blocks[off + 2] = 0x49u;
      bc3_blocks[off + 3] = 0x92u;
      bc3_blocks[off + 4] = 0x24u;
      bc3_blocks[off + 5] = 0x49u;
      bc3_blocks[off + 6] = 0x92u;
      bc3_blocks[off + 7] = 0x24u;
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
  bcn_desc.Format = 77; /* DXGI_FORMAT_BC3_UNORM */
  bcn_init.pSysMem = bc3_blocks;
  bcn_init.SysMemPitch = 16u * 16u;
#else
  static uint8_t bc1_blocks[16 * 16 * 8];
  for (int by = 0; by < 16; ++by) {
    for (int bx = 0; bx < 16; ++bx) {
      int q = ((by >= 8) ? 2 : 0) | ((bx >= 8) ? 1 : 0);
      uint16_t c0 = bcn_quad_c0[q];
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
  bcn_desc.Format = 71; /* DXGI_FORMAT_BC1_UNORM */
  bcn_init.pSysMem = bc1_blocks;
  bcn_init.SysMemPitch = 16u * 8u;
#endif
  ID3D11Texture2D* bcn_tex = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &bcn_desc, &bcn_init, &bcn_tex);
  if (hr < 0 || !bcn_tex) fail_hr("RESOURCES", hr, 4);
  ID3D11ShaderResourceView* bcn_srv = NULL;
  hr = dev->lpVtbl->CreateShaderResourceView(dev, bcn_tex, NULL, &bcn_srv);
  bcn_tex->lpVtbl->Release(bcn_tex);
  if (hr < 0 || !bcn_srv) fail_hr("RESOURCES", hr, 4);
#endif

  D3D11_SAMPLER_DESC samp_desc;
  memset(&samp_desc, 0, sizeof(samp_desc));
  samp_desc.Filter = 0;
  samp_desc.AddressU = 1;
  samp_desc.AddressV = 1;
  samp_desc.AddressW = 1;
  samp_desc.MaxAnisotropy = 1;
  samp_desc.ComparisonFunc = 1;
  samp_desc.MaxLOD = 3.402823466e+38f;
  ID3D11SamplerState* sampler = NULL;
  hr = dev->lpVtbl->CreateSamplerState(dev, &samp_desc, &sampler);
  if (hr < 0 || !sampler) fail_hr("RESOURCES", hr, 4);

  /* Cube VB + IB + RTT Quad VB + CB */
  static const SceneVertex cube_verts[24] = {
      {-0.7f,  0.7f, -0.7f,  0,  0, -1, 0, 0}, { 0.7f,  0.7f, -0.7f,  0,  0, -1, 1, 0},
      { 0.7f, -0.7f, -0.7f,  0,  0, -1, 1, 1}, {-0.7f, -0.7f, -0.7f,  0,  0, -1, 0, 1},
      { 0.7f,  0.7f,  0.7f,  0,  0,  1, 0, 0}, {-0.7f,  0.7f,  0.7f,  0,  0,  1, 1, 0},
      {-0.7f, -0.7f,  0.7f,  0,  0,  1, 1, 1}, { 0.7f, -0.7f,  0.7f,  0,  0,  1, 0, 1},
      {-0.7f,  0.7f,  0.7f, -1,  0,  0, 0, 0}, {-0.7f,  0.7f, -0.7f, -1,  0,  0, 1, 0},
      {-0.7f, -0.7f, -0.7f, -1,  0,  0, 1, 1}, {-0.7f, -0.7f,  0.7f, -1,  0,  0, 0, 1},
      { 0.7f,  0.7f, -0.7f,  1,  0,  0, 0, 0}, { 0.7f,  0.7f,  0.7f,  1,  0,  0, 1, 0},
      { 0.7f, -0.7f,  0.7f,  1,  0,  0, 1, 1}, { 0.7f, -0.7f, -0.7f,  1,  0,  0, 0, 1},
      {-0.7f,  0.7f,  0.7f,  0,  1,  0, 0, 0}, { 0.7f,  0.7f,  0.7f,  0,  1,  0, 1, 0},
      { 0.7f,  0.7f, -0.7f,  0,  1,  0, 1, 1}, {-0.7f,  0.7f, -0.7f,  0,  1,  0, 0, 1},
      {-0.7f, -0.7f, -0.7f,  0, -1,  0, 0, 0}, { 0.7f, -0.7f, -0.7f,  0, -1,  0, 1, 0},
      { 0.7f, -0.7f,  0.7f,  0, -1,  0, 1, 1}, {-0.7f, -0.7f,  0.7f,  0, -1,  0, 0, 1},
  };
  static const uint16_t indices[36] = {
       0,  1,  2,   0,  2,  3,   4,  5,  6,   4,  6,  7,
       8,  9, 10,   8, 10, 11,  12, 13, 14,  12, 14, 15,
      16, 17, 18,  16, 18, 19,  20, 21, 22,  20, 22, 23,
  };

#if D3D11_DYNAMIC_VB
  D3D11_BUFFER_DESC vb_desc = {sizeof(cube_verts), 2 /* D3D11_USAGE_DYNAMIC */, 1, 0x10000u /* D3D11_CPU_ACCESS_WRITE */, 0, 0};
  D3D11_SUBRESOURCE_DATA vb_init = {cube_verts, 0, 0};
#else
  D3D11_BUFFER_DESC vb_desc = {sizeof(cube_verts), 0, 1, 0, 0, 0};
  D3D11_SUBRESOURCE_DATA vb_init = {cube_verts, 0, 0};
#endif
  ID3D11Buffer* vb = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &vb_desc, &vb_init, &vb);
  if (hr < 0 || !vb) fail_hr("RESOURCES", hr, 4);

  D3D11_BUFFER_DESC ib_desc = {sizeof(indices), 0, 2, 0, 0, 0};
  D3D11_SUBRESOURCE_DATA ib_init = {indices, 0, 0};
  ID3D11Buffer* ib = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &ib_desc, &ib_init, &ib);
  if (hr < 0 || !ib) fail_hr("RESOURCES", hr, 4);

  D3D11_BUFFER_DESC cb_desc = {sizeof(SceneCB), 0, 4, 0, 0, 0};
  ID3D11Buffer* cb = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &cb_desc, NULL, &cb);
  if (hr < 0 || !cb) fail_hr("RESOURCES", hr, 4);
  print_str("DX11_SCENE_RESOURCES_OK\n");

  HMODULE comp_mod = LoadLibraryA("d3dcompiler_47.dll");
  if (!comp_mod) fail_hr("SHADERS", (HRESULT)0x8007007Eu, 5);
  PFN_D3DCompile pD3DCompile = (PFN_D3DCompile)GetProcAddress(comp_mod, "D3DCompile");
  if (!pD3DCompile) fail_hr("SHADERS", (HRESULT)0x8007007Fu, 5);

  const char* vs_src =
      "cbuffer CB0 : register(b0) { row_major float4x4 mvp; float4 tint; float4 lightDir; };\n"
      "struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; float2 uv : TEXCOORD; };\n"
      "struct VSOut { float4 pos : SV_Position; float3 nrm : NORMAL; float2 uv : TEXCOORD; };\n"
      "VSOut main(VSIn i) {\n"
      "  VSOut o;\n"
      "  o.pos = mul(float4(i.pos, 1.0), mvp);\n"
      "  o.nrm = i.nrm;\n"
      "  o.uv = i.uv;\n"
      "  return o;\n"
      "}\n";
  const char* ps_rtt_src =
      "struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; float2 uv : TEXCOORD; };\n"
      "float4 main(PSIn i) : SV_Target {\n"
      "  float2 q = i.uv;\n"
      "  if (q.x < 0.5 && q.y < 0.5) return float4(1.0, 0.1, 0.1, 1.0);\n"
      "  if (q.x >= 0.5 && q.y < 0.5) return float4(0.1, 1.0, 0.1, 1.0);\n"
      "  if (q.x < 0.5 && q.y >= 0.5) return float4(0.1, 0.1, 1.0, 1.0);\n"
      "  return float4(1.0, 1.0, 0.1, 1.0);\n"
      "}\n";
  const char* ps_main_src =
      "cbuffer CB0 : register(b0) { row_major float4x4 mvp; float4 tint; float4 lightDir; };\n"
      "Texture2D tex0 : register(t0);\n"
      "SamplerState smp0 : register(s0);\n"
      "struct PSIn { float4 pos : SV_Position; float3 nrm : NORMAL; float2 uv : TEXCOORD; };\n"
      "float4 main(PSIn i) : SV_Target {\n"
      "  float ndl = max(dot(normalize(i.nrm), normalize(lightDir.xyz)), 0.75);\n"
      "  float4 t = tex0.Sample(smp0, i.uv);\n"
      "  return float4(t.rgb * tint.rgb * ndl, tint.a);\n"
      "}\n";

  ID3DBlob *vs_blob = NULL, *ps_rtt_blob = NULL, *ps_main_blob = NULL, *err = NULL;
  hr = pD3DCompile(vs_src, cstr_len(vs_src), "vs.hlsl", NULL, NULL, "main", "vs_4_0", 0, 0, &vs_blob, &err);
  if (err) { err->lpVtbl->Release(err); err = NULL; }
  if (hr < 0 || !vs_blob) fail_hr("SHADERS", hr, 5);
  hr = pD3DCompile(ps_rtt_src, cstr_len(ps_rtt_src), "ps_rtt.hlsl", NULL, NULL, "main", "ps_4_0", 0, 0, &ps_rtt_blob, &err);
  if (err) { err->lpVtbl->Release(err); err = NULL; }
  if (hr < 0 || !ps_rtt_blob) fail_hr("SHADERS", hr, 5);
  hr = pD3DCompile(ps_main_src, cstr_len(ps_main_src), "ps_main.hlsl", NULL, NULL, "main", "ps_4_0", 0, 0, &ps_main_blob, &err);
  if (err) { err->lpVtbl->Release(err); err = NULL; }
  if (hr < 0 || !ps_main_blob) fail_hr("SHADERS", hr, 5);

  ID3D11VertexShader* vs = NULL;
  ID3D11PixelShader *ps_rtt = NULL, *ps_main = NULL;
  hr = dev->lpVtbl->CreateVertexShader(dev, vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob), NULL, &vs);
  if (hr < 0 || !vs) fail_hr("SHADERS", hr, 5);
  hr = dev->lpVtbl->CreatePixelShader(dev, ps_rtt_blob->lpVtbl->GetBufferPointer(ps_rtt_blob), ps_rtt_blob->lpVtbl->GetBufferSize(ps_rtt_blob), NULL, &ps_rtt);
  if (hr < 0 || !ps_rtt) fail_hr("SHADERS", hr, 5);
  hr = dev->lpVtbl->CreatePixelShader(dev, ps_main_blob->lpVtbl->GetBufferPointer(ps_main_blob), ps_main_blob->lpVtbl->GetBufferSize(ps_main_blob), NULL, &ps_main);
  if (hr < 0 || !ps_main) fail_hr("SHADERS", hr, 5);

  const D3D11_INPUT_ELEMENT_DESC layout_desc[3] = {
      {"POSITION", 0, 6, 0, 0, 0, 0},
      {"NORMAL", 0, 6, 0, 12, 0, 0},
      {"TEXCOORD", 0, 16, 0, 24, 0, 0},
  };
  ID3D11InputLayout* input_layout = NULL;
  hr = dev->lpVtbl->CreateInputLayout(dev, layout_desc, 3, vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob), &input_layout);
  vs_blob->lpVtbl->Release(vs_blob);
  ps_rtt_blob->lpVtbl->Release(ps_rtt_blob);
  ps_main_blob->lpVtbl->Release(ps_main_blob);
  if (hr < 0 || !input_layout) fail_hr("SHADERS", hr, 5);
  print_str("DX11_SCENE_SHADERS_OK\n");

  const float clear_bg[4] = {16.0f / 255.0f, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f};
  const float clear_active[4] = {0.1f, 0.75f, 0.35f, 1.0f};
  const float clear_rtt[4] = {0.2f, 0.2f, 0.2f, 1.0f};
  const D3D11_VIEWPORT rtt_vp = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
  const D3D11_VIEWPORT main_vp = {0.0f, 0.0f, (float)D3D11_WINDOW_SIZE, (float)D3D11_WINDOW_SIZE, 0.0f, 1.0f};
  const UINT stride = sizeof(SceneVertex);
  const UINT offset = 0;

#if D3D11_INTERACTIVE
  DWORD interactive_start_ms = 0;
  DWORD first_move_ms = 0;
  int interactive_ready_printed = 0;
  int interactive_done = 0;
  int interactive_active_frames = 0;
  for (int frame = 0; !interactive_done; ++frame) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, 1)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
    if (g_interactive_move_count > 0 && first_move_ms == 0) {
      first_move_ms = GetTickCount();
    }
    const int active = g_interactive_input_seen != 0;
    const float yaw_off = active ? 0.75f : 0.0f;
    const float tx_off = active ? 0.35f : 0.0f;
    const float* cur_clear = active ? clear_active : clear_bg;
#else
  for (int frame = 0; frame < 10; ++frame) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, 1)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
    const float yaw_off = 0.0f;
    const float tx_off = 0.0f;
    const float* cur_clear = clear_bg;
#endif

    SceneCB cb_data;
    cb_data.lightDir[0] = 0.4f; cb_data.lightDir[1] = 0.6f; cb_data.lightDir[2] = -0.8f; cb_data.lightDir[3] = 0.0f;

#if D3D11_DYNAMIC_VB
    {
      D3D11_MAPPED_SUBRESOURCE mapped;
      memset(&mapped, 0, sizeof(mapped));
      hr = ctx->lpVtbl->Map(ctx, vb, 0, 4 /* D3D11_MAP_WRITE_DISCARD */, 0, &mapped);
      if (hr < 0 || !mapped.pData) fail_hr("FRAME", hr, 7);
      memcpy(mapped.pData, cube_verts, sizeof(cube_verts));
      ctx->lpVtbl->Unmap(ctx, vb, 0);
    }
#endif

    /* Pass 1: Render into 64x64 offscreen RTT (map [-0.7, 0.7] front face to full [-1, 1] NDC) */
    const float rtt_mvp[16] = {
        1.0f / 0.7f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f / 0.7f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.5f, 1.0f,
    };
    memcpy(cb_data.mvp, rtt_mvp, sizeof(rtt_mvp));
    cb_data.tint[0] = 1.0f; cb_data.tint[1] = 1.0f; cb_data.tint[2] = 1.0f; cb_data.tint[3] = 1.0f;
    ctx->lpVtbl->UpdateSubresource(ctx, cb, 0, NULL, &cb_data, 0, 0);
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtt_rtv, NULL);
    ctx->lpVtbl->RSSetViewports(ctx, 1, &rtt_vp);
    ctx->lpVtbl->ClearRenderTargetView(ctx, rtt_rtv, clear_rtt);
    ctx->lpVtbl->OMSetBlendState(ctx, NULL, NULL, 0xffffffffu);
    ctx->lpVtbl->IASetInputLayout(ctx, input_layout);
    ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
    ctx->lpVtbl->IASetIndexBuffer(ctx, ib, 57, 0);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, 4);
    ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cb);
    ctx->lpVtbl->PSSetShader(ctx, ps_rtt, NULL, 0);
#if !D3D11_NO_DRAW
    ctx->lpVtbl->DrawIndexed(ctx, 6, 0, 0);
#endif

    /* Pass 2: Main 256x256 swapchain + depth + opaque object 1 + alpha-blended object 2 */
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, dsv);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, ds_state, 0);
    ctx->lpVtbl->RSSetViewports(ctx, 1, &main_vp);
    ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, cur_clear);
    ctx->lpVtbl->ClearDepthStencilView(ctx, dsv, 1, 1.0f, 0);
    ctx->lpVtbl->PSSetShader(ctx, ps_main, NULL, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &rtt_srv);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &sampler);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &cb);

    /* Object 1: Opaque background cube */
#if D3D11_USE_BCN || D3D11_USE_BC3
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &bcn_srv);
#endif
    build_mvp(cb_data.mvp, 0.55f + (float)frame * 0.05f + yaw_off, 0.35f, -0.35f + tx_off, 3.2f);
    cb_data.tint[0] = 1.0f; cb_data.tint[1] = 1.0f; cb_data.tint[2] = 1.0f; cb_data.tint[3] = 1.0f;
    ctx->lpVtbl->UpdateSubresource(ctx, cb, 0, NULL, &cb_data, 0, 0);
    ctx->lpVtbl->OMSetBlendState(ctx, NULL, NULL, 0xffffffffu);
#if !D3D11_NO_DRAW
    ctx->lpVtbl->DrawIndexed(ctx, 36, 0, 0);
#endif

    /* Object 2: Alpha-blended foreground cube */
#if D3D11_USE_BCN || D3D11_USE_BC3
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &rtt_srv);
#endif
    build_mvp(cb_data.mvp, -0.45f - (float)frame * 0.04f - yaw_off, 0.25f, 0.45f - tx_off, 2.7f);
    cb_data.tint[0] = 1.0f; cb_data.tint[1] = 1.0f; cb_data.tint[2] = 1.0f; cb_data.tint[3] = 0.65f;
    ctx->lpVtbl->UpdateSubresource(ctx, cb, 0, NULL, &cb_data, 0, 0);
    ctx->lpVtbl->OMSetBlendState(ctx, blend_state, NULL, 0xffffffffu);
#if !D3D11_NO_DRAW
    ctx->lpVtbl->DrawIndexed(ctx, 36, 0, 0);
#endif

    hr = swapchain->lpVtbl->Present(swapchain, 0, 0);
    if (hr < 0) fail_hr("PRESENT", hr, 6);
    if (frame == 0) print_str("DX11_SCENE_FRAME0_OK\n");
#if D3D11_INTERACTIVE
    if (!interactive_ready_printed) {
      print_str("DX11_SCENE_INTERACTIVE_READY\n");
      interactive_ready_printed = 1;
      interactive_start_ms = GetTickCount();
    }
    const int ready_to_exit =
        (g_interactive_key_count > 0 || g_interactive_click_count > 0) ||
        (first_move_ms != 0 && (uint32_t)(GetTickCount() - first_move_ms) >= 250u);
    if (active && ready_to_exit) {
      ++interactive_active_frames;
      if (interactive_active_frames >= 2) {
        print_interactive_counts(
            "DX11_SCENE_INTERACTIVE_INPUT_OK",
            g_interactive_key_count,
            g_interactive_move_count,
            g_interactive_click_count);
        interactive_done = 1;
      } else {
        Sleep(50);
      }
    } else if ((uint32_t)(GetTickCount() - interactive_start_ms) >= (uint32_t)D3D11_INTERACTIVE_WAIT_MS) {
      print_interactive_counts("DX11_SCENE_INTERACTIVE_FAIL=timeout", 0, 0, 0);
      TerminateProcess(GetCurrentProcess(), 1);
      ExitProcess(1);
    } else {
      Sleep(50);
    }
#endif
  }
  print_str("DX11_SCENE_FRAMES_OK\n");

#if D3D11_HOLD_MS > 0
  Sleep((DWORD)D3D11_HOLD_MS);
#endif

  (void)hwnd;
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
