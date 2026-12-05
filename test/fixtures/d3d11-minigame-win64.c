// SPDX-License-Identifier: MIT
#include <stddef.h>
#include <stdint.h>

#ifndef MINIGAME_TIMEOUT_MS
#define MINIGAME_TIMEOUT_MS 0
#endif

#ifndef MINIGAME_HOLD_MS
#define MINIGAME_HOLD_MS 0
#endif

#ifndef MINIGAME_USE_D3DCOMPILE
#define MINIGAME_USE_D3DCOMPILE 0
#endif

#define WINDOW_WIDTH 640
#define WINDOW_HEIGHT 480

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

typedef struct {
  int32_t x;
  int32_t y;
} POINT;

typedef struct {
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t Data4[8];
} GUID;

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
  const void* pSysMem;
  UINT SysMemPitch;
  UINT SysMemSlicePitch;
} D3D11_SUBRESOURCE_DATA;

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
  float x, y;
  float r, g, b, a;
} GameVertex;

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
  UINT FillMode;
  UINT CullMode;
  BOOL FrontCounterClockwise;
  int32_t DepthBias;
  float DepthBiasClamp;
  float SlopeScaledDepthBias;
  BOOL DepthClipEnable;
  BOOL ScissorEnable;
  BOOL MultisampleEnable;
  BOOL AntialiasedLineEnable;
} D3D11_RASTERIZER_DESC;

typedef struct IDXGISwapChain IDXGISwapChain;
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;
typedef struct ID3D11Texture2D ID3D11Texture2D;
typedef struct ID3D11RenderTargetView ID3D11RenderTargetView;
typedef struct ID3D11VertexShader ID3D11VertexShader;
#if MINIGAME_USE_D3DCOMPILE
typedef struct ID3DBlob ID3DBlob;
typedef struct ID3DBlobVtbl {
  HRESULT (*QueryInterface)(ID3DBlob*, const GUID*, void**);
  uint32_t (*AddRef)(ID3DBlob*);
  uint32_t (*Release)(ID3DBlob*);
  void* (*GetBufferPointer)(ID3DBlob*);
  size_t (*GetBufferSize)(ID3DBlob*);
} ID3DBlobVtbl;
struct ID3DBlob { const ID3DBlobVtbl* lpVtbl; };
#endif
typedef struct ID3D11PixelShader ID3D11PixelShader;
typedef struct ID3D11InputLayout ID3D11InputLayout;
typedef struct ID3D11Buffer ID3D11Buffer;
typedef struct ID3D11RasterizerState ID3D11RasterizerState;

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
struct ID3D11VertexShader { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11PixelShader { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11InputLayout { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11Buffer { const ID3D11DeviceChildVtbl* lpVtbl; };
struct ID3D11RasterizerState { const ID3D11DeviceChildVtbl* lpVtbl; };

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
  HRESULT (*QueryInterface)(ID3D11Device*, const GUID*, void**);                                                   /* 0 */
  uint32_t (*AddRef)(ID3D11Device*);                                                                                /* 1 */
  uint32_t (*Release)(ID3D11Device*);                                                                               /* 2 */
  HRESULT (*CreateBuffer)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);  /* 3 */
  void* CreateTexture1D;                                                                                            /* 4 */
  HRESULT (*CreateTexture2D)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**); /* 5 */
  void* CreateTexture3D;                                                                                            /* 6 */
  void* CreateShaderResourceView;                                                                                   /* 7 */
  void* CreateUnorderedAccessView;                                                                                  /* 8 */
  HRESULT (*CreateRenderTargetView)(ID3D11Device*, void* pResource, const void* pDesc, ID3D11RenderTargetView**);   /* 9 */
  void* CreateDepthStencilView;                                                                                     /* 10 */
  HRESULT (*CreateInputLayout)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, size_t, ID3D11InputLayout**); /* 11 */
  HRESULT (*CreateVertexShader)(ID3D11Device*, const void*, size_t, void*, ID3D11VertexShader**);                   /* 12 */
  void* CreateGeometryShader;                                                                                       /* 13 */
  void* CreateGeometryShaderWithStreamOutput;                                                                       /* 14 */
  HRESULT (*CreatePixelShader)(ID3D11Device*, const void*, size_t, void*, ID3D11PixelShader**);                     /* 15 */
  void* CreateHullShader;                                                                                           /* 16 */
  void* CreateDomainShader;                                                                                         /* 17 */
  void* CreateComputeShader;                                                                                        /* 18 */
  void* CreateClassLinkage;                                                                                         /* 19 */
  void* CreateBlendState;                                                                                           /* 20 */
  void* CreateDepthStencilState;                                                                                    /* 21 */
  HRESULT (*CreateRasterizerState)(ID3D11Device*, const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**);           /* 22 */
} ID3D11DeviceVtbl;
struct ID3D11Device {
  const ID3D11DeviceVtbl* lpVtbl;
};

typedef struct ID3D11DeviceContextVtbl {
  HRESULT (*QueryInterface)(ID3D11DeviceContext*, const GUID*, void**);                                             /* 0 */
  uint32_t (*AddRef)(ID3D11DeviceContext*);                                                                         /* 1 */
  uint32_t (*Release)(ID3D11DeviceContext*);                                                                        /* 2 */
  void (*GetDevice)(ID3D11DeviceContext*, ID3D11Device**);                                                          /* 3 */
  HRESULT (*GetPrivateData)(ID3D11DeviceContext*, const GUID*, UINT*, void*);                                       /* 4 */
  HRESULT (*SetPrivateData)(ID3D11DeviceContext*, const GUID*, UINT, const void*);                                  /* 5 */
  HRESULT (*SetPrivateDataInterface)(ID3D11DeviceContext*, const GUID*, const void*);                               /* 6 */
  void* VSSetConstantBuffers;                                                                                       /* 7 */
  void* PSSetShaderResources;                                                                                       /* 8 */
  void (*PSSetShader)(ID3D11DeviceContext*, ID3D11PixelShader*, void* const*, UINT);                                /* 9 */
  void* PSSetSamplers;                                                                                              /* 10 */
  void (*VSSetShader)(ID3D11DeviceContext*, ID3D11VertexShader*, void* const*, UINT);                               /* 11 */
  void* DrawIndexed;                                                                                                /* 12 */
  void (*Draw)(ID3D11DeviceContext*, UINT VertexCount, UINT StartVertexLocation);                                   /* 13 */
  HRESULT (*Map)(ID3D11DeviceContext*, void* pResource, UINT Subresource, UINT MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource); /* 14 */
  void (*Unmap)(ID3D11DeviceContext*, void* pResource, UINT Subresource);                                           /* 15 */
  void* PSSetConstantBuffers;                                                                                       /* 16 */
  void (*IASetInputLayout)(ID3D11DeviceContext*, ID3D11InputLayout*);                                               /* 17 */
  void (*IASetVertexBuffers)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);     /* 18 */
  void* IASetIndexBuffer;                                                                                           /* 19 */
  void* DrawIndexedInstanced;                                                                                       /* 20 */
  void* DrawInstanced;                                                                                              /* 21 */
  void* GSSetConstantBuffers;                                                                                       /* 22 */
  void* GSSetShader;                                                                                                /* 23 */
  void (*IASetPrimitiveTopology)(ID3D11DeviceContext*, UINT Topology);                                              /* 24 */
  void* VSSetShaderResources;                                                                                       /* 25 */
  void* VSSetSamplers;                                                                                              /* 26 */
  void* Begin;                                                                                                      /* 27 */
  void* End;                                                                                                        /* 28 */
  void* GetData;                                                                                                    /* 29 */
  void* SetPredication;                                                                                             /* 30 */
  void* GSSetShaderResources;                                                                                       /* 31 */
  void* GSSetSamplers;                                                                                              /* 32 */
  void (*OMSetRenderTargets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, void*);                    /* 33 */
  void* OMSetRenderTargetsAndUnorderedAccessViews;                                                                  /* 34 */
  void* OMSetBlendState;                                                                                            /* 35 */
  void* OMSetDepthStencilState;                                                                                     /* 36 */
  void* SOSetTargets;                                                                                               /* 37 */
  void* DrawAuto;                                                                                                   /* 38 */
  void* DrawIndexedInstancedIndirect;                                                                               /* 39 */
  void* DrawInstancedIndirect;                                                                                      /* 40 */
  void* Dispatch;                                                                                                   /* 41 */
  void* DispatchIndirect;                                                                                           /* 42 */
  void (*RSSetState)(ID3D11DeviceContext*, ID3D11RasterizerState*);                                                 /* 43 */
  void (*RSSetViewports)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);                                        /* 44 */
  void* RSSetScissorRects;                                                                                          /* 45 */
  void* CopySubresourceRegion;                                                                                      /* 46 */
  void (*CopyResource)(ID3D11DeviceContext*, void* pDstResource, void* pSrcResource);                               /* 47 */
  void (*UpdateSubresource)(ID3D11DeviceContext*, void* pDstResource, UINT DstSubresource, const void* pDstBox, const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch); /* 48 */
  void* CopyStructureCount;                                                                                         /* 49 */
  void (*ClearRenderTargetView)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const float ColorRGBA[4]);           /* 50 */
  void* ClearUnorderedAccessViewUint;                                                                               /* 51 */
  void* ClearUnorderedAccessViewFloat;                                                                              /* 52 */
  void* ClearDepthStencilView;                                                                                      /* 53 */
  void* GenerateMips;                                                                                               /* 54 */
  void* SetResourceMinLOD;                                                                                          /* 55 */
  void* GetResourceMinLOD;                                                                                          /* 56 */
  void* ResolveSubresource;                                                                                         /* 57 */
  void* ExecuteCommandList;                                                                                         /* 58 */
  void* HSSetShaderResources;                                                                                       /* 59 */
  void* HSSetShader;                                                                                                /* 60 */
  void* HSSetSamplers;                                                                                              /* 61 */
  void* HSSetConstantBuffers;                                                                                       /* 62 */
  void* DSSetShaderResources;                                                                                       /* 63 */
  void* DSSetShader;                                                                                                /* 64 */
  void* DSSetSamplers;                                                                                              /* 65 */
  void* DSSetConstantBuffers;                                                                                       /* 66 */
  void* CSSetShaderResources;                                                                                       /* 67 */
  void* CSSetUnorderedAccessViews;                                                                                  /* 68 */
  void* CSSetShader;                                                                                                /* 69 */
  void* CSSetSamplers;                                                                                              /* 70 */
  void* CSSetConstantBuffers;                                                                                       /* 71 */
  void* VSGetConstantBuffers;                                                                                       /* 72 */
  void* PSGetShaderResources;                                                                                       /* 73 */
  void* PSGetShader;                                                                                                /* 74 */
  void* PSGetSamplers;                                                                                              /* 75 */
  void* VSGetShader;                                                                                                /* 76 */
  void* PSGetConstantBuffers;                                                                                       /* 77 */
  void* IAGetInputLayout;                                                                                           /* 78 */
  void* IAGetVertexBuffers;                                                                                         /* 79 */
  void* IAGetIndexBuffer;                                                                                           /* 80 */
  void* GSGetConstantBuffers;                                                                                       /* 81 */
  void* GSGetShader;                                                                                                /* 82 */
  void* IAGetPrimitiveTopology;                                                                                     /* 83 */
  void* VSGetShaderResources;                                                                                       /* 84 */
  void* VSGetSamplers;                                                                                              /* 85 */
  void* GetPredication;                                                                                             /* 86 */
  void* GSGetShaderResources;                                                                                       /* 87 */
  void* GSGetSamplers;                                                                                              /* 88 */
  void* OMGetRenderTargets;                                                                                         /* 89 */
  void* OMGetRenderTargetsAndUnorderedAccessViews;                                                                  /* 90 */
  void* OMGetBlendState;                                                                                            /* 91 */
  void* OMGetDepthStencilState;                                                                                     /* 92 */
  void* SOGetTargets;                                                                                               /* 93 */
  void* RSGetState;                                                                                                 /* 94 */
  void* RSGetViewports;                                                                                             /* 95 */
  void* RSGetScissorRects;                                                                                          /* 96 */
  void* HSGetShaderResources;                                                                                       /* 97 */
  void* HSGetShader;                                                                                                /* 98 */
  void* HSGetSamplers;                                                                                              /* 99 */
  void* HSGetConstantBuffers;                                                                                       /* 100 */
  void* DSGetShaderResources;                                                                                       /* 101 */
  void* DSGetShader;                                                                                                /* 102 */
  void* DSGetSamplers;                                                                                              /* 103 */
  void* DSGetConstantBuffers;                                                                                       /* 104 */
  void* CSGetShaderResources;                                                                                       /* 105 */
  void* CSGetUnorderedAccessViews;                                                                                  /* 106 */
  void* CSGetShader;                                                                                                /* 107 */
  void* CSGetSamplers;                                                                                              /* 108 */
  void* CSGetConstantBuffers;                                                                                       /* 109 */
  void* ClearState;                                                                                                 /* 110 */
  void (*Flush)(ID3D11DeviceContext*);                                                                              /* 111 */
} ID3D11DeviceContextVtbl;
struct ID3D11DeviceContext {
  const ID3D11DeviceContextVtbl* lpVtbl;
};

__declspec(dllimport) void ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE GetCurrentProcess(void);
__declspec(dllimport) HMODULE GetModuleHandleA(LPCSTR lpModuleName);
__declspec(dllimport) HANDLE GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) uint64_t GetTickCount64(void);
__declspec(dllimport) HMODULE LoadLibraryA(LPCSTR lpLibFileName);
__declspec(dllimport) void* GetProcAddress(HMODULE hModule, LPCSTR lpProcName);
__declspec(dllimport) void Sleep(DWORD dwMilliseconds);
__declspec(dllimport) BOOL TerminateProcess(HANDLE hProcess, UINT uExitCode);
__declspec(dllimport) BOOL WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

__declspec(dllimport) WORD RegisterClassExA(const WNDCLASSEXA* lpwcx);
__declspec(dllimport) HWND CreateWindowExA(DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle, int X, int Y, int nWidth, int nHeight, HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void* lpParam);
__declspec(dllimport) LRESULT DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) BOOL DestroyWindow(HWND hWnd);
__declspec(dllimport) BOOL PeekMessageA(MSG* lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg);
__declspec(dllimport) HWND SetFocus(HWND hWnd);
__declspec(dllimport) BOOL SetForegroundWindow(HWND hWnd);
__declspec(dllimport) BOOL ShowWindow(HWND hWnd, int nCmdShow);
__declspec(dllimport) BOOL TranslateMessage(const MSG* lpMsg);
__declspec(dllimport) BOOL UpdateWindow(HWND hWnd);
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

#if MINIGAME_USE_D3DCOMPILE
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
#endif

/* Precompiled DXBC vs_4_0: float2 POSITION + float4 COLOR -> SV_Position + COLOR */
static const uint8_t k_vs_dxbc[356] = {
    0x44, 0x58, 0x42, 0x43, 0xb4, 0xd8, 0xdc, 0xfa, 0x24, 0x0c, 0xda, 0xbf, 0x57, 0xe0, 0xa8, 0x22,
    0xc1, 0xa7, 0xbf, 0x89, 0x01, 0x00, 0x00, 0x00, 0x64, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x2c, 0x00, 0x00, 0x00, 0x7c, 0x00, 0x00, 0x00, 0xd0, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4e,
    0x48, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x03, 0x00, 0x00, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x0f, 0x00, 0x00, 0x50, 0x4f, 0x53, 0x49,
    0x54, 0x49, 0x4f, 0x4e, 0x00, 0x43, 0x4f, 0x4c, 0x4f, 0x52, 0x00, 0xab, 0x4f, 0x53, 0x47, 0x4e,
    0x4c, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5f, 0x50,
    0x6f, 0x73, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x43, 0x4f, 0x4c, 0x4f, 0x52, 0x00, 0xab, 0xab,
    0x53, 0x48, 0x44, 0x52, 0x8c, 0x00, 0x00, 0x00, 0x40, 0x00, 0x01, 0x00, 0x23, 0x00, 0x00, 0x00,
    0x6a, 0x08, 0x00, 0x01, 0x5f, 0x00, 0x00, 0x03, 0x32, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x5f, 0x00, 0x00, 0x03, 0xf2, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x67, 0x00, 0x00, 0x04,
    0xf2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03,
    0xf2, 0x20, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x32, 0x20, 0x10, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x46, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x08,
    0xc2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3f, 0x36, 0x00, 0x00, 0x05,
    0xf2, 0x20, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x46, 0x1e, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x3e, 0x00, 0x00, 0x01,
};

/* Precompiled DXBC ps_4_0: linear COLOR -> SV_Target */
static const uint8_t k_ps_dxbc[248] = {
    0x44, 0x58, 0x42, 0x43, 0x37, 0x2e, 0xd8, 0x43, 0x5c, 0x21, 0xaf, 0x20, 0xb4, 0x2f, 0xb6, 0x78,
    0xff, 0xf5, 0xb6, 0xce, 0x01, 0x00, 0x00, 0x00, 0xf8, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x2c, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0xb4, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4e,
    0x4c, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x0f, 0x00, 0x00, 0x53, 0x56, 0x5f, 0x50,
    0x6f, 0x73, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x43, 0x4f, 0x4c, 0x4f, 0x52, 0x00, 0xab, 0xab,
    0x4f, 0x53, 0x47, 0x4e, 0x2c, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
    0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5f, 0x54, 0x61, 0x72, 0x67, 0x65,
    0x74, 0x00, 0xab, 0xab, 0x53, 0x48, 0x44, 0x52, 0x3c, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
    0x0f, 0x00, 0x00, 0x00, 0x6a, 0x08, 0x00, 0x01, 0x62, 0x10, 0x00, 0x03, 0xf2, 0x10, 0x10, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xf2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x36, 0x00, 0x00, 0x05, 0xf2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x1e, 0x10, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x3e, 0x00, 0x00, 0x01,
};

static size_t cstr_len(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}

static void print_str(const char* s) {
  HANDLE h = GetStdHandle((DWORD)-11);
  if (!h || h == (HANDLE)(intptr_t)-1) {
    return;
  }
  DWORD written = 0;
  WriteFile(h, s, (DWORD)cstr_len(s), &written, NULL);
  FlushFileBuffers(h);
}

static size_t append_str(char* buf, size_t pos, size_t cap, const char* s) {
  for (size_t i = 0; s[i] && pos + 1 < cap; ++i) {
    buf[pos++] = s[i];
  }
  return pos;
}

static size_t append_u32(char* buf, size_t pos, size_t cap, uint32_t v) {
  char tmp[16];
  size_t n = 0;
  do {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0u && n < sizeof(tmp));
  while (n > 0 && pos + 1 < cap) {
    buf[pos++] = tmp[--n];
  }
  return pos;
}

static size_t append_hex32(char* buf, size_t pos, size_t cap, uint32_t v) {
  const char* hex = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) {
    if (pos + 1 < cap) {
      buf[pos++] = hex[(v >> shift) & 0xfu];
    }
  }
  return pos;
}

static size_t append_fixed2(char* buf, size_t pos, size_t cap, float v) {
  int32_t scaled = (int32_t)(v >= 0.0f ? (v * 100.0f + 0.5f) : (v * 100.0f - 0.5f));
  if (scaled < 0) {
    if (pos + 1 < cap) buf[pos++] = '-';
    scaled = -scaled;
  }
  const uint32_t whole = (uint32_t)(scaled / 100);
  const uint32_t frac = (uint32_t)(scaled % 100);
  pos = append_u32(buf, pos, cap, whole);
  if (pos + 1 < cap) buf[pos++] = '.';
  if (pos + 1 < cap) buf[pos++] = (char)('0' + (frac / 10u));
  if (pos + 1 < cap) buf[pos++] = (char)('0' + (frac % 10u));
  return pos;
}

static void fail_hr(const char* stage, HRESULT hr, UINT exit_code) {
  char buf[96];
  size_t pos = 0;
  const char* pfx = "MINIGAME_";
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

typedef struct {
  float player_x;
  float player_y;
  float target_x;
  float target_y;
  uint32_t target_color_idx;
  uint32_t score;
  float prev_player_x;
  float prev_player_y;
  float prev_target_x;
  float prev_target_y;
  uint32_t prev_target_color_idx;
  uint32_t prev_score;
  int dirty;
  int input_changed;
  int emitted_input_ok;
  int should_exit;
} GameState;

static GameState g_state = {
    -0.35f,
    -0.55f,
    0.35f,
    0.20f,
    0u,
    0u,
    -0.35f,
    -0.55f,
    0.35f,
    0.20f,
    0u,
    0u,
    1,
    0,
    0,
    0,
};

static float clampf(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static void advance_target(float nx, float ny) {
  static const float k_presets[4][2] = {
      {0.45f, 0.30f},
      {-0.45f, 0.25f},
      {0.25f, -0.10f},
      {-0.20f, 0.45f},
  };
  const float old_tx = g_state.target_x;
  const float old_ty = g_state.target_y;
  float cand_x = clampf(nx, -0.78f, 0.78f);
  float cand_y = clampf(ny, -0.72f, 0.62f);
  float dx = cand_x - old_tx;
  float dy = cand_y - old_ty;
  if (dx * dx + dy * dy < 0.01f) {
    const uint32_t idx = (g_state.target_color_idx + 1u) & 3u;
    cand_x = k_presets[idx][0];
    cand_y = k_presets[idx][1];
  }
  g_state.target_x = cand_x;
  g_state.target_y = cand_y;
  g_state.target_color_idx = (g_state.target_color_idx + 1u) & 3u;
  g_state.score += 1u;
}

static void check_player_target_hit(void) {
  float dx = g_state.player_x - g_state.target_x;
  float dy = g_state.player_y - g_state.target_y;
  if (dx < 0.0f) dx = -dx;
  if (dy < 0.0f) dy = -dy;
  if (dx < 0.20f && dy < 0.16f) {
    advance_target(-g_state.target_x * 0.85f, -g_state.target_y * 0.85f + 0.15f);
  }
}

static int apply_move_key(WPARAM key, int is_char) {
  const float step = 0.12f;
  if ((!is_char && (key == 0x1Bu /* VK_ESCAPE */ || key == 0x51u /* 'Q' */)) ||
      (is_char && (key == 'q' || key == 'Q'))) {
    g_state.should_exit = 1;
    return 1;
  }
  int moved = 0;
  if ((!is_char && (key == 0x25u /* VK_LEFT */ || key == 0x41u /* 'A' */)) ||
      (is_char && (key == 'a' || key == 'A'))) {
    g_state.player_x = clampf(g_state.player_x - step, -0.82f, 0.82f);
    moved = 1;
  } else if ((!is_char && (key == 0x27u /* VK_RIGHT */ || key == 0x44u /* 'D' */)) ||
             (is_char && (key == 'd' || key == 'D'))) {
    g_state.player_x = clampf(g_state.player_x + step, -0.82f, 0.82f);
    moved = 1;
  } else if ((!is_char && (key == 0x26u /* VK_UP */ || key == 0x57u /* 'W' */)) ||
             (is_char && (key == 'w' || key == 'W'))) {
    g_state.player_y = clampf(g_state.player_y + step, -0.78f, 0.65f);
    moved = 1;
  } else if ((!is_char && (key == 0x28u /* VK_DOWN */ || key == 0x53u /* 'S' */)) ||
             (is_char && (key == 's' || key == 'S'))) {
    g_state.player_y = clampf(g_state.player_y - step, -0.78f, 0.65f);
    moved = 1;
  }
  if (moved) {
    check_player_target_hit();
    g_state.dirty = 1;
    g_state.input_changed = 1;
  }
  return moved;
}

static LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == 0x0100u /* WM_KEYDOWN */) {
    apply_move_key(wp, 0);
    return 0;
  }
  if (msg == 0x0102u /* WM_CHAR */) {
    apply_move_key(wp, 1);
    return 0;
  }
  if (msg == 0x0201u /* WM_LBUTTONDOWN */) {
    const int16_t cx = (int16_t)(lp & 0xFFFF);
    const int16_t cy = (int16_t)((lp >> 16) & 0xFFFF);
    const float ndc_x = ((float)cx / (float)WINDOW_WIDTH) * 2.0f - 1.0f;
    const float ndc_y = 1.0f - ((float)cy / (float)WINDOW_HEIGHT) * 2.0f;
    advance_target(ndc_x, ndc_y);
    g_state.dirty = 1;
    g_state.input_changed = 1;
    return 0;
  }
  if (msg == 0x0010u /* WM_CLOSE */ || msg == 0x0002u /* WM_DESTROY */) {
    g_state.should_exit = 1;
    return 0;
  }
  return DefWindowProcA(hwnd, msg, wp, lp);
}

static void print_frame_state(void) {
  char buf[96];
  size_t pos = 0;
  pos = append_str(buf, pos, sizeof(buf), "MINIGAME_FRAME_STATE=px:");
  pos = append_fixed2(buf, pos, sizeof(buf), g_state.player_x);
  pos = append_str(buf, pos, sizeof(buf), ",py:");
  pos = append_fixed2(buf, pos, sizeof(buf), g_state.player_y);
  pos = append_str(buf, pos, sizeof(buf), ",score:");
  pos = append_u32(buf, pos, sizeof(buf), g_state.score);
  if (pos + 1 < sizeof(buf)) buf[pos++] = '\n';
  buf[pos] = '\0';
  print_str(buf);
}

static void print_input_delta_and_pixel_change(void) {
  const float dx = g_state.player_x - g_state.prev_player_x;
  const float dy = g_state.player_y - g_state.prev_player_y;
  const uint32_t dscore = g_state.score - g_state.prev_score;
  const int pixel_changed =
      (g_state.player_x != g_state.prev_player_x ||
       g_state.player_y != g_state.prev_player_y ||
       g_state.target_x != g_state.prev_target_x ||
       g_state.target_y != g_state.prev_target_y ||
       g_state.target_color_idx != g_state.prev_target_color_idx ||
       g_state.score != g_state.prev_score)
          ? 1
          : 0;

  char buf[128];
  size_t pos = 0;
  pos = append_str(buf, pos, sizeof(buf), "MINIGAME_INPUT_DELTA=dx:");
  pos = append_fixed2(buf, pos, sizeof(buf), dx);
  pos = append_str(buf, pos, sizeof(buf), ",dy:");
  pos = append_fixed2(buf, pos, sizeof(buf), dy);
  pos = append_str(buf, pos, sizeof(buf), ",dscore:");
  pos = append_u32(buf, pos, sizeof(buf), dscore);
  if (pos + 1 < sizeof(buf)) buf[pos++] = '\n';
  buf[pos] = '\0';
  print_str(buf);

  print_str(pixel_changed ? "MINIGAME_PIXEL_CHANGE=1\n" : "MINIGAME_PIXEL_CHANGE=0\n");

  g_state.prev_player_x = g_state.player_x;
  g_state.prev_player_y = g_state.player_y;
  g_state.prev_target_x = g_state.target_x;
  g_state.prev_target_y = g_state.target_y;
  g_state.prev_target_color_idx = g_state.target_color_idx;
  g_state.prev_score = g_state.score;
}

static int clamp_coord(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static void readback_and_log_pixels(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging_tex) {
  static int g_has_prev_readback = 0;
  static uint32_t g_prev_bg_px = 0;
  static uint32_t g_prev_player_px = 0;
  static int g_prev_px_x = 0;
  static int g_prev_px_y = 0;

  D3D11_MAPPED_SUBRESOURCE mapped;
  memset(&mapped, 0, sizeof(mapped));
  HRESULT hr = ctx->lpVtbl->Map(ctx, staging_tex, 0, 1 /* D3D11_MAP_READ */, 0, &mapped);
  if (hr < 0 || !mapped.pData || mapped.RowPitch < (UINT)(WINDOW_WIDTH * 4)) {
    char buf[96];
    size_t pos = 0;
    pos = append_str(buf, pos, sizeof(buf), "MINIGAME_READBACK_MAP_FAIL=0x");
    pos = append_hex32(buf, pos, sizeof(buf), (uint32_t)hr);
    pos = append_str(buf, pos, sizeof(buf), ",rowPitch:");
    pos = append_u32(buf, pos, sizeof(buf), (uint32_t)mapped.RowPitch);
    if (pos + 1 < sizeof(buf)) buf[pos++] = '\n';
    buf[pos] = '\0';
    print_str(buf);
    return;
  }

  const uint8_t* base = (const uint8_t*)mapped.pData;
  const int bg_x = 4;
  const int bg_y = 120;
  const int px_x = clamp_coord((int)(((g_state.player_x + 1.0f) * 0.5f) * (float)WINDOW_WIDTH), 0, WINDOW_WIDTH - 1);
  const int px_y = clamp_coord((int)(((1.0f - g_state.player_y) * 0.5f) * (float)WINDOW_HEIGHT), 0, WINDOW_HEIGHT - 1);

  const uint32_t bg_px = *(const uint32_t*)(base + (size_t)bg_y * mapped.RowPitch + (size_t)bg_x * 4u);
  const uint32_t player_px = *(const uint32_t*)(base + (size_t)px_y * mapped.RowPitch + (size_t)px_x * 4u);
  uint32_t old_pos_px = player_px;
  if (g_has_prev_readback) {
    old_pos_px = *(const uint32_t*)(base + (size_t)g_prev_px_y * mapped.RowPitch + (size_t)g_prev_px_x * 4u);
  }
  ctx->lpVtbl->Unmap(ctx, staging_tex, 0);

  const int changed = (g_has_prev_readback &&
                       (bg_px != g_prev_bg_px ||
                        player_px != g_prev_player_px ||
                        old_pos_px != g_prev_player_px))
                          ? 1
                          : 0;

  g_has_prev_readback = 1;
  g_prev_bg_px = bg_px;
  g_prev_player_px = player_px;
  g_prev_px_x = px_x;
  g_prev_px_y = px_y;

  char buf[128];
  size_t pos = 0;
  pos = append_str(buf, pos, sizeof(buf), "MINIGAME_PIXEL_READBACK=bg:0x");
  pos = append_hex32(buf, pos, sizeof(buf), bg_px);
  pos = append_str(buf, pos, sizeof(buf), ",player:0x");
  pos = append_hex32(buf, pos, sizeof(buf), player_px);
  pos = append_str(buf, pos, sizeof(buf), ",changed:");
  pos = append_u32(buf, pos, sizeof(buf), (uint32_t)changed);
  if (pos + 1 < sizeof(buf)) buf[pos++] = '\n';
  buf[pos] = '\0';
  print_str(buf);
}

static size_t emit_quad(
    GameVertex* out,
    size_t offset,
    float cx,
    float cy,
    float hx,
    float hy,
    float r,
    float g,
    float b,
    float a) {
  const float x0 = cx - hx;
  const float x1 = cx + hx;
  const float y0 = cy - hy;
  const float y1 = cy + hy;
  out[offset + 0] = (GameVertex){x0, y1, r, g, b, a};
  out[offset + 1] = (GameVertex){x1, y1, r, g, b, a};
  out[offset + 2] = (GameVertex){x1, y0, r, g, b, a};
  out[offset + 3] = (GameVertex){x0, y1, r, g, b, a};
  out[offset + 4] = (GameVertex){x1, y0, r, g, b, a};
  out[offset + 5] = (GameVertex){x0, y0, r, g, b, a};
  return offset + 6;
}

#define MAX_HUD_PIPS 8
#define MAX_QUADS (3 + MAX_HUD_PIPS)
#define MAX_VERTS (MAX_QUADS * 6)

static UINT build_scene_vertices(GameVertex* verts) {
  static const float k_target_colors[4][3] = {
      {1.0f, 0.55f, 0.12f},
      {0.95f, 0.22f, 0.65f},
      {1.0f, 0.90f, 0.18f},
      {0.35f, 0.95f, 0.35f},
  };
  size_t count = 0;

  /* HUD top bar background */
  count = emit_quad(verts, count, 0.0f, 0.88f, 0.94f, 0.08f, 0.12f, 0.18f, 0.28f, 1.0f);

  /* HUD activity/score pips */
  const uint32_t pips = (g_state.score % MAX_HUD_PIPS) + 1u;
  for (uint32_t i = 0; i < MAX_HUD_PIPS; ++i) {
    const float px = -0.82f + (float)i * 0.14f;
    if (i < pips) {
      count = emit_quad(verts, count, px, 0.88f, 0.05f, 0.045f, 0.95f, 0.85f, 0.25f, 1.0f);
    } else {
      count = emit_quad(verts, count, px, 0.88f, 0.05f, 0.045f, 0.24f, 0.30f, 0.42f, 1.0f);
    }
  }

  /* Target block */
  const float* tc = k_target_colors[g_state.target_color_idx & 3u];
  count = emit_quad(verts, count, g_state.target_x, g_state.target_y, 0.09f, 0.11f, tc[0], tc[1], tc[2], 1.0f);

  /* Player paddle/cursor */
  count = emit_quad(verts, count, g_state.player_x, g_state.player_y, 0.14f, 0.06f, 0.15f, 0.92f, 0.95f, 1.0f);

  return (UINT)count;
}

void mainCRTStartup(void) {
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexDx11MinigameWnd";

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
      0,
      cls_name,
      "FEX D3D11 MiniGame",
      0x90000000u, /* WS_POPUP | WS_VISIBLE */
      0,
      0,
      WINDOW_WIDTH,
      WINDOW_HEIGHT,
      NULL,
      NULL,
      hinst,
      NULL);
  if (!hwnd) {
    fail_hr("CREATEWIN", (HRESULT)0x80004005u, 1);
  }
  ShowWindow(hwnd, 1);
  UpdateWindow(hwnd);
  SetForegroundWindow(hwnd);
  SetFocus(hwnd);
  print_str("MINIGAME_STAGE=createwin\n");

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
  scd.BufferDesc.Width = WINDOW_WIDTH;
  scd.BufferDesc.Height = WINDOW_HEIGHT;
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

  const UINT feature_levels[2] = {0xb000u, 0xa000u};
  IDXGISwapChain* swapchain = NULL;
  ID3D11Device* dev = NULL;
  ID3D11DeviceContext* ctx = NULL;
  UINT fl = 0;

  int used_warp = 0;
  HRESULT hr = pCreateDevSC(
      NULL, 1 /* HARDWARE */, NULL, 0, feature_levels, 2, 7 /* SDK_VERSION */,
      &scd, &swapchain, &dev, &fl, &ctx);
  if (hr < 0) {
    used_warp = 1;
    hr = pCreateDevSC(
        NULL, 5 /* WARP */, NULL, 0, feature_levels, 2, 7,
        &scd, &swapchain, &dev, &fl, &ctx);
  }
  if (hr < 0 || !dev || !ctx || !swapchain) {
    fail_hr("DEVICE", hr, 2);
  }
  {
    char dbuf[96];
    size_t dpos = 0;
    dpos = append_str(dbuf, dpos, sizeof(dbuf), used_warp ? "MINIGAME_STAGE=device driver=warp fl=0x" : "MINIGAME_STAGE=device driver=hw fl=0x");
    dpos = append_hex32(dbuf, dpos, sizeof(dbuf), fl);
    if (dpos + 1 < sizeof(dbuf)) dbuf[dpos++] = '\n';
    dbuf[dpos] = '\0';
    print_str(dbuf);
  }

  const GUID iid_tex2d = {0x6f15aaf2u, 0xd208u, 0x4e89u, {0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu}};
  ID3D11Texture2D* backbuffer = NULL;
  hr = swapchain->lpVtbl->GetBuffer(swapchain, 0, &iid_tex2d, (void**)&backbuffer);
  if (hr < 0 || !backbuffer) {
    fail_hr("SWAPCHAIN", hr, 3);
  }
  ID3D11RenderTargetView* rtv = NULL;
  hr = dev->lpVtbl->CreateRenderTargetView(dev, backbuffer, NULL, &rtv);
  if (hr < 0 || !rtv) {
    fail_hr("SWAPCHAIN", hr, 3);
  }

  D3D11_TEXTURE2D_DESC st_desc;
  memset(&st_desc, 0, sizeof(st_desc));
  st_desc.Width = WINDOW_WIDTH;
  st_desc.Height = WINDOW_HEIGHT;
  st_desc.MipLevels = 1;
  st_desc.ArraySize = 1;
  st_desc.Format = 87; /* DXGI_FORMAT_B8G8R8A8_UNORM */
  st_desc.SampleDesc.Count = 1;
  st_desc.SampleDesc.Quality = 0;
  st_desc.Usage = 3; /* D3D11_USAGE_STAGING */
  st_desc.BindFlags = 0;
  st_desc.CPUAccessFlags = 0x20000u; /* D3D11_CPU_ACCESS_READ */
  st_desc.MiscFlags = 0;
  ID3D11Texture2D* staging_tex = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &st_desc, NULL, &staging_tex);
  if (hr < 0 || !staging_tex) {
    fail_hr("SWAPCHAIN", hr, 3);
  }
  print_str("MINIGAME_STAGE=swapchain\n");

#if MINIGAME_USE_D3DCOMPILE
  HMODULE comp_mod = LoadLibraryA("d3dcompiler_47.dll");
  if (!comp_mod) {
    fail_hr("SHADERS", (HRESULT)0x8007007Eu, 4);
  }
  PFN_D3DCompile pD3DCompile = (PFN_D3DCompile)GetProcAddress(comp_mod, "D3DCompile");
  if (!pD3DCompile) {
    fail_hr("SHADERS", (HRESULT)0x8007007Fu, 4);
  }
  const char* vs_src =
      "struct VSIn { float2 pos : POSITION; float4 col : COLOR; };\n"
      "struct VSOut { float4 pos : SV_Position; float4 col : COLOR; };\n"
      "VSOut main(VSIn i) {\n"
      "  VSOut o;\n"
      "  o.pos = float4(i.pos, 0.0, 1.0);\n"
      "  o.col = i.col;\n"
      "  return o;\n"
      "}\n";
  const char* ps_src =
      "struct PSIn { float4 pos : SV_Position; float4 col : COLOR; };\n"
      "float4 main(PSIn i) : SV_Target {\n"
      "  return i.col;\n"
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
    fail_hr("SHADERS", hr, 4);
  }
  hr = pD3DCompile(ps_src, cstr_len(ps_src), "ps.hlsl", NULL, NULL, "main", "ps_4_0", 0, 0, &ps_blob, &err_blob);
  if (err_blob) {
    err_blob->lpVtbl->Release(err_blob);
    err_blob = NULL;
  }
  if (hr < 0 || !ps_blob) {
    fail_hr("SHADERS", hr, 4);
  }
  const void* vs_code = vs_blob->lpVtbl->GetBufferPointer(vs_blob);
  size_t vs_size = vs_blob->lpVtbl->GetBufferSize(vs_blob);
  const void* ps_code = ps_blob->lpVtbl->GetBufferPointer(ps_blob);
  size_t ps_size = ps_blob->lpVtbl->GetBufferSize(ps_blob);
#else
  const void* vs_code = k_vs_dxbc;
  size_t vs_size = sizeof(k_vs_dxbc);
  const void* ps_code = k_ps_dxbc;
  size_t ps_size = sizeof(k_ps_dxbc);
#endif

  ID3D11VertexShader* vs = NULL;
  hr = dev->lpVtbl->CreateVertexShader(dev, vs_code, vs_size, NULL, &vs);
  if (hr < 0 || !vs) {
    fail_hr("SHADERS", hr, 4);
  }
  ID3D11PixelShader* ps = NULL;
  hr = dev->lpVtbl->CreatePixelShader(dev, ps_code, ps_size, NULL, &ps);
  if (hr < 0 || !ps) {
    fail_hr("SHADERS", hr, 4);
  }

  const D3D11_INPUT_ELEMENT_DESC layout_desc[2] = {
      {"POSITION", 0, 16 /* R32G32_FLOAT */, 0, 0, 0, 0},
      {"COLOR", 0, 2 /* R32G32B32A32_FLOAT */, 0, 8, 0, 0},
  };
  ID3D11InputLayout* input_layout = NULL;
  hr = dev->lpVtbl->CreateInputLayout(
      dev, layout_desc, 2,
      vs_code, vs_size,
      &input_layout);
#if MINIGAME_USE_D3DCOMPILE
  vs_blob->lpVtbl->Release(vs_blob);
  ps_blob->lpVtbl->Release(ps_blob);
#endif
  if (hr < 0 || !input_layout) {
    fail_hr("SHADERS", hr, 4);
  }

  GameVertex verts[MAX_VERTS];
  memset(verts, 0, sizeof(verts));
  UINT vert_count = build_scene_vertices(verts);

  D3D11_BUFFER_DESC bd;
  memset(&bd, 0, sizeof(bd));
  bd.ByteWidth = sizeof(verts);
  bd.Usage = 0; /* D3D11_USAGE_DEFAULT */
  bd.BindFlags = 1; /* D3D11_BIND_VERTEX_BUFFER */
  D3D11_SUBRESOURCE_DATA init_data;
  memset(&init_data, 0, sizeof(init_data));
  init_data.pSysMem = verts;

  ID3D11Buffer* vb = NULL;
  hr = dev->lpVtbl->CreateBuffer(dev, &bd, &init_data, &vb);
  if (hr < 0 || !vb) {
    fail_hr("SHADERS", hr, 4);
  }
  D3D11_RASTERIZER_DESC rs_desc;
  memset(&rs_desc, 0, sizeof(rs_desc));
  rs_desc.FillMode = 3; /* D3D11_FILL_SOLID */
  rs_desc.CullMode = 1; /* D3D11_CULL_NONE */
  rs_desc.DepthClipEnable = 1;
  ID3D11RasterizerState* rs_state = NULL;
  hr = dev->lpVtbl->CreateRasterizerState(dev, &rs_desc, &rs_state);
  if (hr < 0 || !rs_state) {
    fail_hr("RASTERIZER", hr, 4);
  }
  print_str("MINIGAME_STAGE=shaders\n");

  const D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)WINDOW_WIDTH, (float)WINDOW_HEIGHT, 0.0f, 1.0f};
  const UINT stride = sizeof(GameVertex);
  const UINT offset = 0;
  const uint64_t start_ms = GetTickCount64();

  /* Render and present 3 warmup frames so initial canvas is guaranteed non-black (presents >= 3). */
  for (int warmup = 0; warmup < 3; ++warmup) {
    vert_count = build_scene_vertices(verts);
    ctx->lpVtbl->UpdateSubresource(ctx, vb, 0, NULL, verts, 0, 0);

    const float clear_tint = (float)(g_state.target_color_idx & 3u) * 0.03f;
    const float clear_color[4] = {0.06f + clear_tint, 0.11f, 0.22f + clear_tint * 0.5f, 1.0f};

    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ctx->lpVtbl->RSSetState(ctx, rs_state);
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear_color);
    ctx->lpVtbl->IASetInputLayout(ctx, input_layout);
    ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, 4 /* D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST */);
    ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
    ctx->lpVtbl->Draw(ctx, vert_count, 0);
    if (warmup == 2) {
      ctx->lpVtbl->CopyResource(ctx, staging_tex, backbuffer);
      ctx->lpVtbl->Flush(ctx);
      readback_and_log_pixels(ctx, staging_tex);
    }

    hr = swapchain->lpVtbl->Present(swapchain, 0, 0);
    if (hr < 0) {
      fail_hr("PRESENT", hr, 5);
    }
  }
  g_state.dirty = 0;
  print_str("MINIGAME_STAGE=warmup_present\n");
  print_str("MINIGAME_READY_OK\n");
  print_frame_state();

  while (!g_state.should_exit) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, 1 /* PM_REMOVE */)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }

    if (g_state.dirty) {
      vert_count = build_scene_vertices(verts);
      ctx->lpVtbl->UpdateSubresource(ctx, vb, 0, NULL, verts, 0, 0);

      const float clear_tint = (float)(g_state.target_color_idx & 3u) * 0.03f;
      const float clear_color[4] = {0.06f + clear_tint, 0.11f, 0.22f + clear_tint * 0.5f, 1.0f};

      ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, NULL);
      ctx->lpVtbl->RSSetState(ctx, rs_state);
      ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
      ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear_color);
      ctx->lpVtbl->IASetInputLayout(ctx, input_layout);
      ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
      ctx->lpVtbl->IASetPrimitiveTopology(ctx, 4 /* D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST */);
      ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
      ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
      ctx->lpVtbl->Draw(ctx, vert_count, 0);
      ctx->lpVtbl->CopyResource(ctx, staging_tex, backbuffer);
      ctx->lpVtbl->Flush(ctx);
      if (g_state.input_changed) {
        readback_and_log_pixels(ctx, staging_tex);
      }

      hr = swapchain->lpVtbl->Present(swapchain, 0, 0);
      if (hr < 0) {
        fail_hr("PRESENT", hr, 5);
      }

      if (g_state.input_changed) {
        print_frame_state();
        print_input_delta_and_pixel_change();
        if (!g_state.emitted_input_ok) {
          g_state.emitted_input_ok = 1;
          print_str("MINIGAME_INPUT_CHANGED_FRAME_OK\n");
        }
        g_state.input_changed = 0;
      }
      g_state.dirty = 0;
    }

    if (g_state.should_exit) {
      if (g_state.emitted_input_ok) {
        Sleep(500);
      }
      break;
    }

#if MINIGAME_TIMEOUT_MS > 0
    if (GetTickCount64() - start_ms >= (uint64_t)MINIGAME_TIMEOUT_MS) {
      break;
    }
#else
    (void)start_ms;
#endif

    Sleep(150);
  }

#if MINIGAME_HOLD_MS > 0
  Sleep((DWORD)MINIGAME_HOLD_MS);
#endif

  DestroyWindow(hwnd);
  print_str("MINIGAME_EXIT_OK\n");
  /* Exit directly via TerminateProcess to avoid Wine LdrShutdownProcess / DXVK worker-thread unwind SIGSEGV. */
  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
