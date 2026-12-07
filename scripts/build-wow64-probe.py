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
  CloseHandle@4
  CreateThread@24
  ExitProcess@4
  FlushFileBuffers@4
  GetCurrentProcess@0
  GetCurrentThreadId@0
  GetLastError@0
  GetModuleFileNameA@12
  GetModuleHandleA@4
  GetProcAddress@8
  GetStdHandle@4
  GetTickCount@0
  LoadLibraryA@4
  AddVectoredExceptionHandler@8
  SetUnhandledExceptionFilter@4
  Sleep@4
  TerminateProcess@8
  WaitForSingleObject@8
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

#ifndef WOW64_D3D9_DRAW
#define WOW64_D3D9_DRAW 0
#endif

#ifndef WOW64_D3D11
#define WOW64_D3D11 0
#endif

#ifndef WOW64_D3D11_DRAW
#define WOW64_D3D11_DRAW 0
#endif

#ifndef WOW64_HOLD_MS
#define WOW64_HOLD_MS 0
#endif

#ifndef WOW64_THREAD_DIAG
#define WOW64_THREAD_DIAG 0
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
#define STD_OUTPUT_HANDLE ((DWORD)-11)

__declspec(dllimport) BOOL __stdcall CloseHandle(HANDLE hObject);
__declspec(dllimport) HANDLE __stdcall CreateThread(void* lpThreadAttributes, size_t dwStackSize, uint32_t (__stdcall *lpStartAddress)(void*), void* lpParameter, DWORD dwCreationFlags, DWORD* lpThreadId);
__declspec(dllimport) void __stdcall ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL __stdcall FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE __stdcall GetCurrentProcess(void);
__declspec(dllimport) DWORD __stdcall GetCurrentThreadId(void);
__declspec(dllimport) DWORD __stdcall GetLastError(void);
__declspec(dllimport) DWORD __stdcall GetModuleFileNameA(HMODULE hModule, char* lpFilename, DWORD nSize);
__declspec(dllimport) HINSTANCE __stdcall GetModuleHandleA(LPCSTR lpModuleName);
__declspec(dllimport) void* __stdcall GetProcAddress(HMODULE hModule, LPCSTR lpProcName);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) DWORD __stdcall GetTickCount(void);
typedef struct EXCEPTION_RECORD {
  DWORD ExceptionCode;
  DWORD ExceptionFlags;
  struct EXCEPTION_RECORD* ExceptionRecord;
  void* ExceptionAddress;
  DWORD NumberParameters;
  uintptr_t ExceptionInformation[15];
} EXCEPTION_RECORD;

typedef struct EXCEPTION_POINTERS {
  EXCEPTION_RECORD* ExceptionRecord;
  void* ContextRecord;
} EXCEPTION_POINTERS;

typedef int32_t (__stdcall *PFN_UnhandledExceptionFilter)(EXCEPTION_POINTERS*);

__declspec(dllimport) HMODULE __stdcall LoadLibraryA(LPCSTR lpLibFileName);
__declspec(dllimport) void* __stdcall AddVectoredExceptionHandler(uint32_t First, PFN_UnhandledExceptionFilter Handler);
__declspec(dllimport) void* __stdcall SetUnhandledExceptionFilter(PFN_UnhandledExceptionFilter lpTopLevelExceptionFilter);
__declspec(dllimport) void __stdcall Sleep(DWORD dwMilliseconds);
__declspec(dllimport) BOOL __stdcall TerminateProcess(HANDLE hProcess, UINT uExitCode);
__declspec(dllimport) DWORD __stdcall WaitForSingleObject(HANDLE hHandle, DWORD dwMilliseconds);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

#if WOW64_D3D9 || WOW64_D3D9_DRAW
typedef struct IDirect3D9 IDirect3D9;
typedef struct IDirect3DDevice9 IDirect3DDevice9;
typedef struct IDirect3DSurface9 IDirect3DSurface9;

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
  float x, y, z, rhw;
  DWORD color;
} D3D9DrawVertex;

typedef struct IDirect3D9Vtbl {
  HRESULT (__stdcall *QueryInterface)(IDirect3D9*, const void*, void**);
  uint32_t (__stdcall *AddRef)(IDirect3D9*);
  uint32_t (__stdcall *Release)(IDirect3D9*);
  void* s3_15[13];
  HRESULT (__stdcall *CreateDevice)(IDirect3D9*, UINT, UINT, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
} IDirect3D9Vtbl;
struct IDirect3D9 {
  const IDirect3D9Vtbl* lpVtbl;
};

typedef struct IDirect3DSurface9Vtbl {
  HRESULT (__stdcall *QueryInterface)(IDirect3DSurface9*, const void*, void**);
  uint32_t (__stdcall *AddRef)(IDirect3DSurface9*);
  uint32_t (__stdcall *Release)(IDirect3DSurface9*);
  void* s3_12[10];
  HRESULT (__stdcall *LockRect)(IDirect3DSurface9*, D3DLOCKED_RECT*, const void*, DWORD);
  HRESULT (__stdcall *UnlockRect)(IDirect3DSurface9*);
} IDirect3DSurface9Vtbl;
struct IDirect3DSurface9 {
  const IDirect3DSurface9Vtbl* lpVtbl;
};

typedef struct IDirect3DDevice9Vtbl {
  HRESULT (__stdcall *QueryInterface)(IDirect3DDevice9*, const void*, void**);
  uint32_t (__stdcall *AddRef)(IDirect3DDevice9*);
  uint32_t (__stdcall *Release)(IDirect3DDevice9*);
  void* s3_16[14];
  HRESULT (__stdcall *Present)(IDirect3DDevice9*, const void*, const void*, HWND, const void*);
  HRESULT (__stdcall *GetBackBuffer)(IDirect3DDevice9*, UINT, UINT, UINT, IDirect3DSurface9**);
  void* s19_31[13];
  HRESULT (__stdcall *GetRenderTargetData)(IDirect3DDevice9*, IDirect3DSurface9*, IDirect3DSurface9*);
  void* s33_35[3];
  HRESULT (__stdcall *CreateOffscreenPlainSurface)(IDirect3DDevice9*, UINT, UINT, UINT, UINT, IDirect3DSurface9**, HANDLE*);
  void* s37_40[4];
  HRESULT (__stdcall *BeginScene)(IDirect3DDevice9*);
  HRESULT (__stdcall *EndScene)(IDirect3DDevice9*);
  HRESULT (__stdcall *Clear)(IDirect3DDevice9*, DWORD, const void*, DWORD, DWORD, float, DWORD);
  void* s44_56[13];
  HRESULT (__stdcall *SetRenderState)(IDirect3DDevice9*, UINT, DWORD);
  void* s58_82[25];
  HRESULT (__stdcall *DrawPrimitiveUP)(IDirect3DDevice9*, UINT, UINT, const void*, UINT);
  void* s84_88[5];
  HRESULT (__stdcall *SetFVF)(IDirect3DDevice9*, DWORD);
} IDirect3DDevice9Vtbl;
struct IDirect3DDevice9 {
  const IDirect3DDevice9Vtbl* lpVtbl;
};

_Static_assert(offsetof(IDirect3D9Vtbl, CreateDevice) == 16u * 4u, "IDirect3D9::CreateDevice slot");
_Static_assert(offsetof(IDirect3DSurface9Vtbl, LockRect) == 13u * 4u, "IDirect3DSurface9::LockRect slot");
_Static_assert(offsetof(IDirect3DSurface9Vtbl, UnlockRect) == 14u * 4u, "IDirect3DSurface9::UnlockRect slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, Present) == 17u * 4u, "IDirect3DDevice9::Present slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, GetBackBuffer) == 18u * 4u, "IDirect3DDevice9::GetBackBuffer slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, GetRenderTargetData) == 32u * 4u, "IDirect3DDevice9::GetRenderTargetData slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, CreateOffscreenPlainSurface) == 36u * 4u, "IDirect3DDevice9::CreateOffscreenPlainSurface slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, BeginScene) == 41u * 4u, "IDirect3DDevice9::BeginScene slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, EndScene) == 42u * 4u, "IDirect3DDevice9::EndScene slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, Clear) == 43u * 4u, "IDirect3DDevice9::Clear slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, SetRenderState) == 57u * 4u, "IDirect3DDevice9::SetRenderState slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, DrawPrimitiveUP) == 83u * 4u, "IDirect3DDevice9::DrawPrimitiveUP slot");
_Static_assert(offsetof(IDirect3DDevice9Vtbl, SetFVF) == 89u * 4u, "IDirect3DDevice9::SetFVF slot");

typedef IDirect3D9* (__stdcall *PFN_Direct3DCreate9)(UINT SDKVersion);
#endif

#if WOW64_D3D9_DRAW || WOW64_D3D11_DRAW
int _fltused = 1;
#endif

#if WOW64_D3D11 || WOW64_D3D11_DRAW
typedef struct { uint32_t Data1; uint16_t Data2; uint16_t Data3; uint8_t Data4[8]; } GUID32;
typedef struct { UINT Numerator; UINT Denominator; } DXGI_RATIONAL;
typedef struct { UINT Width; UINT Height; DXGI_RATIONAL RefreshRate; UINT Format; UINT ScanlineOrdering; UINT Scaling; } DXGI_MODE_DESC;
typedef struct { UINT Count; UINT Quality; } DXGI_SAMPLE_DESC;
typedef struct {
  DXGI_MODE_DESC BufferDesc; DXGI_SAMPLE_DESC SampleDesc; UINT BufferUsage;
  UINT BufferCount; HWND OutputWindow; BOOL Windowed; UINT SwapEffect; UINT Flags;
} DXGI_SWAP_CHAIN_DESC;
typedef struct {
  UINT Width; UINT Height; UINT MipLevels; UINT ArraySize; UINT Format;
  DXGI_SAMPLE_DESC SampleDesc; UINT Usage; UINT BindFlags; UINT CPUAccessFlags; UINT MiscFlags;
} D3D11_TEXTURE2D_DESC;
typedef struct { void* pData; UINT RowPitch; UINT DepthPitch; } D3D11_MAPPED_SUBRESOURCE;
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
} TriangleVertex;

typedef struct IDXGISwapChain IDXGISwapChain;
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;
typedef struct ID3D11Texture2D ID3D11Texture2D;
typedef struct ID3D11RenderTargetView ID3D11RenderTargetView;
typedef struct ID3D11VertexShader ID3D11VertexShader;
typedef struct ID3D11PixelShader ID3D11PixelShader;
typedef struct ID3D11InputLayout ID3D11InputLayout;
typedef struct ID3D11Buffer ID3D11Buffer;

typedef struct IUnknown32Vtbl {
  HRESULT (__stdcall *QueryInterface)(void*, const void*, void**);
  uint32_t (__stdcall *AddRef)(void*);
  uint32_t (__stdcall *Release)(void*);
} IUnknown32Vtbl;
struct ID3D11Texture2D { const IUnknown32Vtbl* lpVtbl; };
struct ID3D11RenderTargetView { const IUnknown32Vtbl* lpVtbl; };
struct ID3D11VertexShader { const IUnknown32Vtbl* lpVtbl; };
struct ID3D11PixelShader { const IUnknown32Vtbl* lpVtbl; };
struct ID3D11InputLayout { const IUnknown32Vtbl* lpVtbl; };
struct ID3D11Buffer { const IUnknown32Vtbl* lpVtbl; };

typedef struct IDXGIDevice IDXGIDevice;
typedef struct IDXGIAdapter IDXGIAdapter;
typedef struct IDXGIFactory IDXGIFactory;

typedef struct IDXGIDeviceVtbl {
  HRESULT (__stdcall *QueryInterface)(IDXGIDevice*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(IDXGIDevice*);
  uint32_t (__stdcall *Release)(IDXGIDevice*);
  void* s3_6[4];
  HRESULT (__stdcall *GetAdapter)(IDXGIDevice*, IDXGIAdapter**);
} IDXGIDeviceVtbl;
struct IDXGIDevice { const IDXGIDeviceVtbl* lpVtbl; };

typedef struct IDXGIAdapterVtbl {
  HRESULT (__stdcall *QueryInterface)(IDXGIAdapter*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(IDXGIAdapter*);
  uint32_t (__stdcall *Release)(IDXGIAdapter*);
  void* s3_5[3];
  HRESULT (__stdcall *GetParent)(IDXGIAdapter*, const GUID32*, void**);
} IDXGIAdapterVtbl;
struct IDXGIAdapter { const IDXGIAdapterVtbl* lpVtbl; };

typedef struct IDXGIFactoryVtbl {
  HRESULT (__stdcall *QueryInterface)(IDXGIFactory*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(IDXGIFactory*);
  uint32_t (__stdcall *Release)(IDXGIFactory*);
  void* s3_9[7];
  HRESULT (__stdcall *CreateSwapChain)(IDXGIFactory*, void* pDevice, const DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);
} IDXGIFactoryVtbl;
struct IDXGIFactory { const IDXGIFactoryVtbl* lpVtbl; };

typedef struct DXGI_ADAPTER_DESC1 {
  uint16_t Description[128];
  UINT VendorId;
  UINT DeviceId;
  UINT SubSysId;
  UINT Revision;
  uint32_t DedicatedVideoMemory;
  uint32_t DedicatedSystemMemory;
  uint32_t SharedSystemMemory;
  uint32_t AdapterLuidLow;
  int32_t AdapterLuidHigh;
  UINT Flags;
} DXGI_ADAPTER_DESC1;

typedef struct IDXGIAdapter1 IDXGIAdapter1;
typedef struct IDXGIAdapter1Vtbl {
  HRESULT (__stdcall *QueryInterface)(IDXGIAdapter1*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(IDXGIAdapter1*);
  uint32_t (__stdcall *Release)(IDXGIAdapter1*);
  void* s3_9[7];
  HRESULT (__stdcall *GetDesc1)(IDXGIAdapter1*, DXGI_ADAPTER_DESC1* pDesc);
} IDXGIAdapter1Vtbl;
struct IDXGIAdapter1 { const IDXGIAdapter1Vtbl* lpVtbl; };

typedef struct IDXGIFactory1 IDXGIFactory1;
typedef struct IDXGIFactory1Vtbl {
  HRESULT (__stdcall *QueryInterface)(IDXGIFactory1*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(IDXGIFactory1*);
  uint32_t (__stdcall *Release)(IDXGIFactory1*);
  void* s3_9[7];
  HRESULT (__stdcall *CreateSwapChain)(IDXGIFactory1*, void* pDevice, const DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain);
  void* s11[1];
  HRESULT (__stdcall *EnumAdapters1)(IDXGIFactory1*, UINT Adapter, IDXGIAdapter1** ppAdapter);
} IDXGIFactory1Vtbl;
struct IDXGIFactory1 { const IDXGIFactory1Vtbl* lpVtbl; };

typedef struct IDXGISwapChainVtbl {
  HRESULT (__stdcall *QueryInterface)(IDXGISwapChain*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(IDXGISwapChain*);
  uint32_t (__stdcall *Release)(IDXGISwapChain*);
  void* s3_7[5];
  HRESULT (__stdcall *Present)(IDXGISwapChain*, UINT SyncInterval, UINT Flags);
  HRESULT (__stdcall *GetBuffer)(IDXGISwapChain*, UINT Buffer, const GUID32* riid, void** ppSurface);
} IDXGISwapChainVtbl;
struct IDXGISwapChain { const IDXGISwapChainVtbl* lpVtbl; };

typedef struct ID3D11RasterizerState ID3D11RasterizerState;

typedef struct D3D11_RASTERIZER_DESC {
  UINT FillMode;
  UINT CullMode;
  UINT FrontCounterClockwise;
  int32_t DepthBias;
  float DepthBiasClamp;
  float SlopeScaledDepthBias;
  UINT DepthClipEnable;
  UINT ScissorEnable;
  UINT MultisampleEnable;
  UINT AntialiasedLineEnable;
} D3D11_RASTERIZER_DESC;

typedef struct ID3D11DeviceVtbl {
  HRESULT (__stdcall *QueryInterface)(ID3D11Device*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(ID3D11Device*);
  uint32_t (__stdcall *Release)(ID3D11Device*);
  HRESULT (__stdcall *CreateBuffer)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
  void* CreateTexture1D;
  HRESULT (__stdcall *CreateTexture2D)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const void*, ID3D11Texture2D**);
  void* CreateTexture3D;
  void* CreateShaderResourceView;
  void* CreateUnorderedAccessView;
  HRESULT (__stdcall *CreateRenderTargetView)(ID3D11Device*, void* pResource, const void* pDesc, ID3D11RenderTargetView** ppRTView);
  void* CreateDepthStencilView;
  HRESULT (__stdcall *CreateInputLayout)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, uint32_t, ID3D11InputLayout**);
  HRESULT (__stdcall *CreateVertexShader)(ID3D11Device*, const void*, uint32_t, void*, ID3D11VertexShader**);
  void* CreateGeometryShader;
  void* CreateGeometryShaderWithStreamOutput;
  HRESULT (__stdcall *CreatePixelShader)(ID3D11Device*, const void*, uint32_t, void*, ID3D11PixelShader**);
  void* s16_21[6];
  HRESULT (__stdcall *CreateRasterizerState)(ID3D11Device*, const D3D11_RASTERIZER_DESC*, ID3D11RasterizerState**);
} ID3D11DeviceVtbl;
struct ID3D11Device { const ID3D11DeviceVtbl* lpVtbl; };

typedef struct ID3D11DeviceContextVtbl {
  HRESULT (__stdcall *QueryInterface)(ID3D11DeviceContext*, const GUID32*, void**);
  uint32_t (__stdcall *AddRef)(ID3D11DeviceContext*);
  uint32_t (__stdcall *Release)(ID3D11DeviceContext*);
  void* s3_8[6];
  void (__stdcall *PSSetShader)(ID3D11DeviceContext*, ID3D11PixelShader*, void* const*, UINT);
  void* s10;
  void (__stdcall *VSSetShader)(ID3D11DeviceContext*, ID3D11VertexShader*, void* const*, UINT);
  void* s12;
  void (__stdcall *Draw)(ID3D11DeviceContext*, UINT VertexCount, UINT StartVertexLocation);
  HRESULT (__stdcall *Map)(ID3D11DeviceContext*, void* pResource, UINT Subresource, UINT MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource);
  void (__stdcall *Unmap)(ID3D11DeviceContext*, void* pResource, UINT Subresource);
  void* s16;
  void (__stdcall *IASetInputLayout)(ID3D11DeviceContext*, ID3D11InputLayout*);
  void (__stdcall *IASetVertexBuffers)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
  void* s19_23[5];
  void (__stdcall *IASetPrimitiveTopology)(ID3D11DeviceContext*, UINT Topology);
  void* s25_32[8];
  void (__stdcall *OMSetRenderTargets)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, void*);
  void* s34_42[9];
  void (__stdcall *RSSetState)(ID3D11DeviceContext*, ID3D11RasterizerState*);
  void (__stdcall *RSSetViewports)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
  void* s45_46[2];
  void (__stdcall *CopyResource)(ID3D11DeviceContext*, void* pDstResource, void* pSrcResource);
  void* s48_49[2];
  void (__stdcall *ClearRenderTargetView)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const float ColorRGBA[4]);
  void* s51_110[60];
  void (__stdcall *Flush)(ID3D11DeviceContext*);
} ID3D11DeviceContextVtbl;
struct ID3D11DeviceContext { const ID3D11DeviceContextVtbl* lpVtbl; };

_Static_assert(offsetof(IDXGIDeviceVtbl, GetAdapter) == 7u * 4u, "IDXGIDevice::GetAdapter slot");
_Static_assert(offsetof(IDXGIAdapterVtbl, GetParent) == 6u * 4u, "IDXGIAdapter::GetParent slot");
_Static_assert(offsetof(IDXGIFactoryVtbl, CreateSwapChain) == 10u * 4u, "IDXGIFactory::CreateSwapChain slot");
_Static_assert(offsetof(IDXGIAdapter1Vtbl, GetDesc1) == 10u * 4u, "IDXGIAdapter1::GetDesc1 slot");
_Static_assert(sizeof(DXGI_ADAPTER_DESC1) == 296u, "DXGI_ADAPTER_DESC1 32-bit size");
_Static_assert(offsetof(IDXGIFactory1Vtbl, EnumAdapters1) == 12u * 4u, "IDXGIFactory1::EnumAdapters1 slot");
_Static_assert(offsetof(IDXGISwapChainVtbl, Present) == 8u * 4u, "IDXGISwapChain::Present slot");
_Static_assert(offsetof(IDXGISwapChainVtbl, GetBuffer) == 9u * 4u, "IDXGISwapChain::GetBuffer slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreateBuffer) == 3u * 4u, "ID3D11Device::CreateBuffer slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreateTexture2D) == 5u * 4u, "ID3D11Device::CreateTexture2D slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreateRenderTargetView) == 9u * 4u, "ID3D11Device::CreateRenderTargetView slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreateInputLayout) == 11u * 4u, "ID3D11Device::CreateInputLayout slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreateVertexShader) == 12u * 4u, "ID3D11Device::CreateVertexShader slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreatePixelShader) == 15u * 4u, "ID3D11Device::CreatePixelShader slot");
_Static_assert(offsetof(ID3D11DeviceVtbl, CreateRasterizerState) == 22u * 4u, "ID3D11Device::CreateRasterizerState slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, PSSetShader) == 9u * 4u, "ID3D11DeviceContext::PSSetShader slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, VSSetShader) == 11u * 4u, "ID3D11DeviceContext::VSSetShader slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, Draw) == 13u * 4u, "ID3D11DeviceContext::Draw slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, Map) == 14u * 4u, "ID3D11DeviceContext::Map slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, Unmap) == 15u * 4u, "ID3D11DeviceContext::Unmap slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, IASetInputLayout) == 17u * 4u, "ID3D11DeviceContext::IASetInputLayout slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, IASetVertexBuffers) == 18u * 4u, "ID3D11DeviceContext::IASetVertexBuffers slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, IASetPrimitiveTopology) == 24u * 4u, "ID3D11DeviceContext::IASetPrimitiveTopology slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, OMSetRenderTargets) == 33u * 4u, "ID3D11DeviceContext::OMSetRenderTargets slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, RSSetState) == 43u * 4u, "ID3D11DeviceContext::RSSetState slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, RSSetViewports) == 44u * 4u, "ID3D11DeviceContext::RSSetViewports slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, CopyResource) == 47u * 4u, "ID3D11DeviceContext::CopyResource slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, ClearRenderTargetView) == 50u * 4u, "ID3D11DeviceContext::ClearRenderTargetView slot");
_Static_assert(offsetof(ID3D11DeviceContextVtbl, Flush) == 111u * 4u, "ID3D11DeviceContext::Flush slot");
_Static_assert(sizeof(ID3D11DeviceContextVtbl) == 112u * 4u, "ID3D11DeviceContextVtbl 112 slots");

typedef HRESULT (__stdcall *PFN_CreateDXGIFactory1)(const GUID32* riid, void** ppFactory);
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
typedef HRESULT (__stdcall *PFN_D3D11CreateDeviceAndSwapChain)(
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
#endif

#if WOW64_GUI || WOW64_D3D9_DRAW || WOW64_D3D11_DRAW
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

static void print_hex_err(const char* prefix, size_t prefix_len, uint32_t code) {
  static const char hex[] = "0123456789ABCDEF";
  char buf[64];
  size_t idx = 0;
  for (size_t i = 0; i < prefix_len && idx + 11 < sizeof(buf); ++i) {
    buf[idx++] = prefix[i];
  }
  buf[idx++] = '0';
  buf[idx++] = 'x';
  for (int s = 28; s >= 0; s -= 4) {
    buf[idx++] = hex[(code >> s) & 0xFu];
  }
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}

static void print_stage(const char* prefix, size_t prefix_len, uint32_t dt_ms) {
  char buf[64];
  size_t idx = 0;
  for (size_t i = 0; i < prefix_len && idx + 18 < sizeof(buf); ++i) {
    buf[idx++] = prefix[i];
  }
  static const char dt_pfx[] = " dt_ms=";
  for (size_t i = 0; i < sizeof(dt_pfx) - 1; ++i) {
    buf[idx++] = dt_pfx[i];
  }
  char digits[12];
  size_t nd = 0;
  if (dt_ms == 0u) {
    digits[nd++] = '0';
  } else {
    while (dt_ms > 0u) {
      digits[nd++] = (char)('0' + (dt_ms % 10u));
      dt_ms /= 10u;
    }
  }
  while (nd > 0u) {
    buf[idx++] = digits[--nd];
  }
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}

static size_t append_cstr(char* buf, size_t idx, const char* s) {
  while (*s) buf[idx++] = *s++;
  return idx;
}

static size_t append_hex_u32(char* buf, size_t idx, uint32_t val) {
  static const char hex[] = "0123456789ABCDEF";
  buf[idx++] = '0';
  buf[idx++] = 'x';
  for (int s = 28; s >= 0; s -= 4) buf[idx++] = hex[(val >> s) & 0xFu];
  return idx;
}

static size_t append_dec_u32(char* buf, size_t idx, uint32_t val) {
  char digits[12];
  size_t nd = 0;
  if (val == 0u) {
    digits[nd++] = '0';
  } else {
    while (val > 0u) {
      digits[nd++] = (char)('0' + (val % 10u));
      val /= 10u;
    }
  }
  while (nd > 0u) buf[idx++] = digits[--nd];
  return idx;
}

static void log_exception_line(const char* prefix, EXCEPTION_POINTERS* ep) {
  const uint32_t code = (ep && ep->ExceptionRecord) ? (uint32_t)ep->ExceptionRecord->ExceptionCode : 0u;
  const uint32_t addr = (ep && ep->ExceptionRecord) ? (uint32_t)(uintptr_t)ep->ExceptionRecord->ExceptionAddress : 0u;
  char buf[96];
  size_t idx = append_cstr(buf, 0, prefix);
  idx = append_hex_u32(buf, idx, code);
  idx = append_cstr(buf, idx, " addr=");
  idx = append_hex_u32(buf, idx, addr);
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}

static int32_t __stdcall wow64_d3d11_draw_veh_handler(EXCEPTION_POINTERS* ep) {
  const uint32_t code = (ep && ep->ExceptionRecord) ? (uint32_t)ep->ExceptionRecord->ExceptionCode : 0u;
  if (code == 0xC0000005u || code == 0xC000001Du || code == 0xC0000096u ||
      code == 0xC00000FDu || code == 0xC0000409u) {
    log_exception_line("WOW64_D3D11_DRAW_VEH=code=", ep);
  }
  return 0; /* EXCEPTION_CONTINUE_SEARCH */
}

static int32_t __stdcall wow64_d3d11_draw_seh_filter(EXCEPTION_POINTERS* ep) {
  log_exception_line("WOW64_D3D11_DRAW_FAIL=seh code=", ep);
  TerminateProcess(GetCurrentProcess(), 5);
  ExitProcess(5);
  return 1;
}

#if WOW64_D3D11 || WOW64_D3D11_DRAW
static void wow64_d3d11_log_module_path(const char* stage, HMODULE mod, uint32_t err) {
  char path[260];
  path[0] = '\0';
  if (mod) {
    DWORD n = GetModuleFileNameA(mod, path, (DWORD)(sizeof(path) - 1u));
    if (n >= (DWORD)sizeof(path)) {
      n = (DWORD)(sizeof(path) - 1u);
    }
    path[n] = '\0';
  }
  char buf[352];
  size_t idx = append_cstr(buf, 0, "WOW64_D3D11_STAGE=");
  idx = append_cstr(buf, idx, stage);
  idx = append_cstr(buf, idx, mod ? " ok=1 err=" : " ok=0 err=");
  idx = append_hex_u32(buf, idx, err);
  if (mod && path[0] != '\0') {
    idx = append_cstr(buf, idx, " path=");
    idx = append_cstr(buf, idx, path);
  }
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}

static HMODULE wow64_d3d11_log_loadlib(const char* stage, const char* dll_name) {
  HMODULE mod = LoadLibraryA(dll_name);
  uint32_t err = mod ? 0u : (uint32_t)GetLastError();
  wow64_d3d11_log_module_path(stage, mod, err);
  return mod;
}

static void wow64_d3d11_log_hr(const char* stage, HRESULT hr) {
  char buf[96];
  size_t idx = append_cstr(buf, 0, "WOW64_D3D11_STAGE=");
  idx = append_cstr(buf, idx, stage);
  idx = append_cstr(buf, idx, " hr=");
  idx = append_hex_u32(buf, idx, (uint32_t)hr);
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}

static IDXGIAdapter1* wow64_d3d11_log_dxgi_factory(HMODULE dxgi_mod, int keep_adapter0) {
  static const GUID32 IID_IDXGIFactory1 = {
      0x770aae78u, 0xf26fu, 0x4dbau,
      {0xa8u, 0x29u, 0x25u, 0x3cu, 0x83u, 0xd1u, 0xb3u, 0x87u}};
  PFN_CreateDXGIFactory1 pCreateDXGIFactory1 = dxgi_mod
      ? (PFN_CreateDXGIFactory1)GetProcAddress(dxgi_mod, "CreateDXGIFactory1")
      : (PFN_CreateDXGIFactory1)0;
  IDXGIFactory1* factory1 = (IDXGIFactory1*)0;
  HRESULT hr = pCreateDXGIFactory1
      ? pCreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&factory1)
      : (HRESULT)0x80004005u;
  uint32_t adapters = 0u;
  IDXGIAdapter1* adapter0 = (IDXGIAdapter1*)0;
  DXGI_ADAPTER_DESC1 desc0;
  HRESULT desc0_hr = (HRESULT)0x80004005u;
  int have_desc0 = 0;
  if (hr == 0 && factory1) {
    for (UINT i = 0u; i < 8u; ++i) {
      IDXGIAdapter1* adapter1 = (IDXGIAdapter1*)0;
      if (factory1->lpVtbl->EnumAdapters1(factory1, i, &adapter1) != 0 || !adapter1) {
        break;
      }
      if (i == 0u) {
        for (size_t z = 0; z < sizeof(desc0); ++z) {
          ((volatile uint8_t*)&desc0)[z] = 0u;
        }
        desc0_hr = adapter1->lpVtbl->GetDesc1(adapter1, &desc0);
        have_desc0 = 1;
        if (keep_adapter0) {
          adapter0 = adapter1;
          ++adapters;
          continue;
        }
      }
      ++adapters;
      adapter1->lpVtbl->Release(adapter1);
    }
    factory1->lpVtbl->Release(factory1);
  }
  char buf[112];
  size_t idx = append_cstr(buf, 0, "WOW64_D3D11_STAGE=dxgi_factory ok=");
  buf[idx++] = (hr == 0 && factory1) ? '1' : '0';
  idx = append_cstr(buf, idx, " hr=");
  idx = append_hex_u32(buf, idx, (uint32_t)hr);
  idx = append_cstr(buf, idx, " adapters=");
  idx = append_dec_u32(buf, idx, adapters);
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
  if (have_desc0) {
    char dbuf[224];
    size_t didx = append_cstr(dbuf, 0, "WOW64_D3D11_STAGE=dxgi_adapter0 hr=");
    didx = append_hex_u32(dbuf, didx, (uint32_t)desc0_hr);
    if (desc0_hr == 0) {
      didx = append_cstr(dbuf, didx, " vendor=");
      didx = append_hex_u32(dbuf, didx, desc0.VendorId);
      didx = append_cstr(dbuf, didx, " device=");
      didx = append_hex_u32(dbuf, didx, desc0.DeviceId);
      didx = append_cstr(dbuf, didx, " flags=");
      didx = append_hex_u32(dbuf, didx, desc0.Flags);
      didx = append_cstr(dbuf, didx, " desc=");
      for (size_t k = 0; k < 64u && desc0.Description[k] != 0u && didx + 2u < sizeof(dbuf); ++k) {
        uint16_t ch = desc0.Description[k];
        dbuf[didx++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
      }
    }
    dbuf[didx++] = '\n';
    print_lit(dbuf, (DWORD)didx);
  }
  return adapter0;
}

#if WOW64_THREAD_DIAG
typedef struct WOW64_THREAD_DIAG_INFO {
  volatile uint32_t tid;
  volatile uint32_t teb;
  volatile uint32_t peb;
} WOW64_THREAD_DIAG_INFO;

static uint32_t wow64_read_fs_dword(uint32_t off) {
  uint32_t val = 0u;
  __asm__ volatile("movl %%fs:(%1), %0" : "=r"(val) : "r"(off));
  return val;
}

static uint32_t __stdcall wow64_thread_diag_proc(void* param) {
  WOW64_THREAD_DIAG_INFO* info = (WOW64_THREAD_DIAG_INFO*)param;
  if (info) {
    info->tid = (uint32_t)GetCurrentThreadId();
    info->teb = wow64_read_fs_dword(0x18u);
    info->peb = wow64_read_fs_dword(0x30u);
  }
  return 0u;
}

static void wow64_d3d11_run_thread_diag(void) {
  uint32_t main_tid = (uint32_t)GetCurrentThreadId();
  uint32_t main_teb = wow64_read_fs_dword(0x18u);
  uint32_t main_peb = wow64_read_fs_dword(0x30u);
  WOW64_THREAD_DIAG_INFO info;
  info.tid = 0u;
  info.teb = 0u;
  info.peb = 0u;
  DWORD created_tid = 0u;
  HANDLE hThread = CreateThread(NULL, 0u, wow64_thread_diag_proc, &info, 0u, &created_tid);
  DWORD wait_rc = 0xFFFFFFFFu;
  uint32_t err = hThread ? 0u : (uint32_t)GetLastError();
  if (hThread) {
    wait_rc = WaitForSingleObject(hThread, 5000u);
    CloseHandle(hThread);
  }
  static const char pfx[] = "WOW64_D3D11_STAGE=thread_diag ok=";
  print_lit(pfx, (DWORD)(sizeof(pfx) - 1));
  char buf[192];
  size_t idx = 0;
  buf[idx++] = (hThread && wait_rc == 0u && info.tid != 0u) ? '1' : '0';
  idx = append_cstr(buf, idx, " err=");
  idx = append_hex_u32(buf, idx, err);
  idx = append_cstr(buf, idx, " tid=");
  idx = append_hex_u32(buf, idx, main_tid);
  idx = append_cstr(buf, idx, " teb=");
  idx = append_hex_u32(buf, idx, main_teb);
  idx = append_cstr(buf, idx, " peb=");
  idx = append_hex_u32(buf, idx, main_peb);
  idx = append_cstr(buf, idx, " child_tid=");
  idx = append_hex_u32(buf, idx, info.tid ? info.tid : (uint32_t)created_tid);
  idx = append_cstr(buf, idx, " child_teb=");
  idx = append_hex_u32(buf, idx, info.teb);
  idx = append_cstr(buf, idx, " wait=");
  idx = append_hex_u32(buf, idx, (uint32_t)wait_rc);
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}
#endif
#endif

static void print_d3d11_create_device_stage(uint32_t dt_ms, int is_warp, uint32_t fl) {
  char buf[96];
  size_t idx = 0;
  static const char pfx[] = "WOW64_D3D11_STAGE=create_device dt_ms=";
  for (size_t i = 0; i < sizeof(pfx) - 1; ++i) buf[idx++] = pfx[i];
  char digits[12];
  size_t nd = 0;
  if (dt_ms == 0u) {
    digits[nd++] = '0';
  } else {
    uint32_t v = dt_ms;
    while (v > 0u) {
      digits[nd++] = (char)('0' + (v % 10u));
      v /= 10u;
    }
  }
  while (nd > 0u) buf[idx++] = digits[--nd];
  const char* drv = is_warp ? " driver=warp fl=0x" : " driver=hw fl=0x";
  for (size_t i = 0; drv[i] != '\0'; ++i) buf[idx++] = drv[i];
  static const char hex[] = "0123456789abcdef";
  for (int sh = 28; sh >= 0; sh -= 4) buf[idx++] = hex[(fl >> sh) & 0xfu];
  buf[idx++] = '\n';
  print_lit(buf, (DWORD)idx);
}

void mainCRTStartup(void) {
  const DWORD start_tick = GetTickCount();
  (void)start_tick;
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
    print_hex_err("WOW64_D3D9_PROBE_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_PROBE_FAIL=loadlibrary\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  {
    print_stage("WOW64_D3D9_STAGE=loadlib", 24u, (uint32_t)(GetTickCount() - start_tick));
  }
  PFN_Direct3DCreate9 pDirect3DCreate9 = (PFN_Direct3DCreate9)GetProcAddress(d3d9_mod, "Direct3DCreate9");
  if (!pDirect3DCreate9) {
    print_hex_err("WOW64_D3D9_PROBE_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_PROBE_FAIL=getproc\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  IDirect3D9* d3d9 = pDirect3DCreate9(32u);
  if (!d3d9) {
    print_hex_err("WOW64_D3D9_PROBE_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_PROBE_FAIL=create9\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }
  {
    print_stage("WOW64_D3D9_STAGE=create9", 24u, (uint32_t)(GetTickCount() - start_tick));
  }
  d3d9->lpVtbl->Release(d3d9);
  static const char ok_msg[] = "WOW64_D3D9_PROBE_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#elif WOW64_D3D9_DRAW
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexWow64D3D9DrawProbe";
  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=register\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  HWND hwnd = CreateWindowExA(0, cls_name, "FEX WoW64 D3D9 Draw", 0x90000000u, 0, 0, 640, 480, NULL, NULL, hinst, NULL);
  if (!hwnd) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=createwin\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  print_stage("WOW64_D3D9_STAGE=create_window", 30u, (uint32_t)(GetTickCount() - start_tick));
  HMODULE d3d9_mod = LoadLibraryA("d3d9.dll");
  if (!d3d9_mod) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=loadlibrary\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }
  {
    print_stage("WOW64_D3D9_STAGE=loadlib", 24u, (uint32_t)(GetTickCount() - start_tick));
  }
  PFN_Direct3DCreate9 pDirect3DCreate9 = (PFN_Direct3DCreate9)GetProcAddress(d3d9_mod, "Direct3DCreate9");
  if (!pDirect3DCreate9) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=getproc\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 4);
    ExitProcess(4);
  }
  IDirect3D9* d3d9 = pDirect3DCreate9(32u);
  if (!d3d9) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=create9\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 5);
    ExitProcess(5);
  }
  {
    print_stage("WOW64_D3D9_STAGE=create9", 24u, (uint32_t)(GetTickCount() - start_tick));
  }
  D3DPRESENT_PARAMETERS d3dpp;
  memset(&d3dpp, 0, sizeof(d3dpp));
  d3dpp.BackBufferWidth = 640u;
  d3dpp.BackBufferHeight = 480u;
  d3dpp.BackBufferFormat = 21u; /* D3DFMT_A8R8G8B8 */
  d3dpp.BackBufferCount = 1u;
  d3dpp.SwapEffect = 1u; /* D3DSWAPEFFECT_DISCARD */
  d3dpp.hDeviceWindow = hwnd;
  d3dpp.Windowed = 1;
  d3dpp.PresentationInterval = 0x80000000u; /* D3DPRESENT_INTERVAL_IMMEDIATE */
  IDirect3DDevice9* dev = NULL;
  HRESULT hr = d3d9->lpVtbl->CreateDevice(d3d9, 0u, 1u, hwnd, 0x20u, &d3dpp, &dev);
  if (hr < 0 || !dev) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=createdevice\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 6);
    ExitProcess(6);
  }
  print_stage("WOW64_D3D9_STAGE=create_device", 30u, (uint32_t)(GetTickCount() - start_tick));
  dev->lpVtbl->SetRenderState(dev, 137u /* D3DRS_LIGHTING */, 0u);
  dev->lpVtbl->SetRenderState(dev, 22u /* D3DRS_CULLMODE */, 1u /* D3DCULL_NONE */);
  HRESULT op_hr = dev->lpVtbl->Clear(dev, 0u, NULL, 1u /* D3DCLEAR_TARGET */, 0xFF102040u, 1.0f, 0u);
  if (op_hr < 0) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=clear\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 7);
    ExitProcess(7);
  }
  op_hr = dev->lpVtbl->BeginScene(dev);
  if (op_hr < 0) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=beginscene\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 8);
    ExitProcess(8);
  }
#if !WOW64_NO_DRAW
  static const D3D9DrawVertex tri[3] = {
    { 320.0f,  60.0f, 0.5f, 1.0f, 0xFFFF2020u },
    { 560.0f, 420.0f, 0.5f, 1.0f, 0xFF20FF20u },
    {  80.0f, 420.0f, 0.5f, 1.0f, 0xFF2020FFu },
  };
  dev->lpVtbl->SetFVF(dev, 0x44u /* D3DFVF_XYZRHW | D3DFVF_DIFFUSE */);
  op_hr = dev->lpVtbl->DrawPrimitiveUP(dev, 4u /* D3DPT_TRIANGLELIST */, 1u, tri, (UINT)sizeof(D3D9DrawVertex));
  if (op_hr < 0) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=draw\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 9);
    ExitProcess(9);
  }
#endif
  dev->lpVtbl->EndScene(dev);

  IDirect3DSurface9* backbuf = NULL;
  IDirect3DSurface9* sysmem = NULL;
  op_hr = dev->lpVtbl->GetBackBuffer(dev, 0u, 0u, 0u, &backbuf);
  if (op_hr < 0 || !backbuf) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=getbackbuffer\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 10);
    ExitProcess(10);
  }
  op_hr = dev->lpVtbl->CreateOffscreenPlainSurface(dev, 640u, 480u, 21u, 2u /* D3DPOOL_SYSTEMMEM */, &sysmem, NULL);
  if (op_hr < 0 || !sysmem) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=createsurface\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 11);
    ExitProcess(11);
  }
  op_hr = dev->lpVtbl->GetRenderTargetData(dev, backbuf, sysmem);
  if (op_hr < 0) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=readback\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 12);
    ExitProcess(12);
  }
  D3DLOCKED_RECT locked;
  memset(&locked, 0, sizeof(locked));
  op_hr = sysmem->lpVtbl->LockRect(sysmem, &locked, NULL, 0x10u);
  if (op_hr < 0 || !locked.pBits) {
    print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=lockrect\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 13);
    ExitProcess(13);
  }
  const uint8_t* rows = (const uint8_t*)locked.pBits;
  uint32_t corner = *(const uint32_t*)(rows + 4 * locked.Pitch + 4 * 4);
  uint32_t center = *(const uint32_t*)(rows + 240 * locked.Pitch + 320 * 4);
  sysmem->lpVtbl->UnlockRect(sysmem);
  sysmem->lpVtbl->Release(sysmem);
  backbuf->lpVtbl->Release(backbuf);
#if WOW64_NO_DRAW
  if ((center & 0x00FFFFFFu) != (corner & 0x00FFFFFFu)) {
#else
  if ((center & 0x00FFFFFFu) == 0u || (center & 0x00FFFFFFu) == (corner & 0x00FFFFFFu)) {
#endif
    static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=pixel\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 14);
    ExitProcess(14);
  }
  {
    static const char hex[] = "0123456789ABCDEF";
    char px_msg[64];
    static const char pfx[] = "WOW64_D3D9_DRAW_PIXEL=0x";
    static const char mid[] = " CORNER=0x";
    int idx = 0;
    for (int i = 0; i < (int)(sizeof(pfx) - 1); ++i) px_msg[idx++] = pfx[i];
    for (int s = 28; s >= 0; s -= 4) px_msg[idx++] = hex[(center >> s) & 0xFu];
    for (int i = 0; i < (int)(sizeof(mid) - 1); ++i) px_msg[idx++] = mid[i];
    for (int s = 28; s >= 0; s -= 4) px_msg[idx++] = hex[(corner >> s) & 0xFu];
    px_msg[idx++] = '\n';
    print_lit(px_msg, (DWORD)idx);
  }
  print_stage("WOW64_D3D9_STAGE=draw", 21u, (uint32_t)(GetTickCount() - start_tick));
  for (int frame = 0; frame < 3; ++frame) {
    op_hr = dev->lpVtbl->Present(dev, NULL, NULL, NULL, NULL);
    if (op_hr < 0) {
      print_hex_err("WOW64_D3D9_DRAW_ERR=", 20u, (uint32_t)op_hr);
      static const char fail_msg[] = "WOW64_D3D9_DRAW_FAIL=present\n";
      print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
      TerminateProcess(GetCurrentProcess(), 15);
      ExitProcess(15);
    }
  }
  print_stage("WOW64_D3D9_STAGE=present", 24u, (uint32_t)(GetTickCount() - start_tick));
  static const char ok_msg[] = "WOW64_D3D9_DRAW_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#if WOW64_HOLD_MS > 0
  Sleep((DWORD)WOW64_HOLD_MS);
#endif
  DestroyWindow(hwnd);
  FlushFileBuffers(GetStdHandle(STD_OUTPUT_HANDLE));
#elif WOW64_D3D11
  HMODULE d3d11_mod = LoadLibraryA("d3d11.dll");
  if (!d3d11_mod) {
    print_hex_err("WOW64_D3D11_PROBE_ERR=", 22u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D11_PROBE_FAIL=loadlibrary\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  {
    print_stage("WOW64_D3D11_STAGE=loadlib", 25u, (uint32_t)(GetTickCount() - start_tick));
  }
  PFN_D3D11CreateDevice pD3D11CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(d3d11_mod, "D3D11CreateDevice");
  if (!pD3D11CreateDevice) {
    print_hex_err("WOW64_D3D11_PROBE_ERR=", 22u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D11_PROBE_FAIL=getproc\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  const UINT feature_levels[2] = {0xb000u, 0xa000u};
  ID3D11Device* dev = NULL;
  ID3D11DeviceContext* ctx = NULL;
  UINT fl = 0;
#if WOW64_THREAD_DIAG
  wow64_d3d11_run_thread_diag();
#endif
  print_stage("WOW64_D3D11_STAGE=calling_create_device", 39u, (uint32_t)(GetTickCount() - start_tick));
  HRESULT hr = pD3D11CreateDevice(NULL, 1u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
  if (hr < 0) {
    hr = pD3D11CreateDevice(NULL, 5u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
  }
  if (hr < 0 || !dev || !ctx) {
    print_hex_err("WOW64_D3D11_PROBE_ERR=", 22u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D11_PROBE_FAIL=createdevice\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }
  {
    print_stage("WOW64_D3D11_STAGE=createdev", 27u, (uint32_t)(GetTickCount() - start_tick));
  }
  ctx->lpVtbl->Release(ctx);
  dev->lpVtbl->Release(dev);
  static const char ok_msg[] = "WOW64_D3D11_PROBE_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#elif WOW64_D3D11_DRAW
  SetUnhandledExceptionFilter(wow64_d3d11_draw_seh_filter);
  AddVectoredExceptionHandler(1u, wow64_d3d11_draw_veh_handler);
  HINSTANCE hinst = GetModuleHandleA(NULL);
  const char* cls_name = "FexWow64D3D11DrawProbe";
  WNDCLASSEXA wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = cls_name;
  if (!RegisterClassExA(&wc)) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=register\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 1);
    ExitProcess(1);
  }
  HWND hwnd = CreateWindowExA(0, cls_name, "FEX WoW64 D3D11 Draw", 0x90000000u, 0, 0, 640, 480, NULL, NULL, hinst, NULL);
  if (!hwnd) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=createwin\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 2);
    ExitProcess(2);
  }
  print_stage("WOW64_D3D11_STAGE=create_window", 31u, (uint32_t)(GetTickCount() - start_tick));
  HMODULE d3d11_mod = LoadLibraryA("d3d11.dll");
  if (!d3d11_mod) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=loadlibrary\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
  }
  {
    print_stage("WOW64_D3D11_STAGE=loadlib", 25u, (uint32_t)(GetTickCount() - start_tick));
  }
  wow64_d3d11_log_module_path("load_d3d11", d3d11_mod, 0u);
  HMODULE dxgi_mod = wow64_d3d11_log_loadlib("load_dxgi", "dxgi.dll");
  wow64_d3d11_log_loadlib("load_winevulkan", "winevulkan.dll");
  IDXGIAdapter1* adapter0 = wow64_d3d11_log_dxgi_factory(dxgi_mod, 1);
#if WOW64_THREAD_DIAG
  wow64_d3d11_run_thread_diag();
#endif
  PFN_D3D11CreateDevice pCreateDev =
      (PFN_D3D11CreateDevice)GetProcAddress(d3d11_mod, "D3D11CreateDevice");
  PFN_D3D11CreateDeviceAndSwapChain pCreateDevSC =
      (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(d3d11_mod, "D3D11CreateDeviceAndSwapChain");
  if (!pCreateDev && !pCreateDevSC) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)GetLastError());
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=getproc\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 4);
    ExitProcess(4);
  }
  DXGI_SWAP_CHAIN_DESC sd;
  memset(&sd, 0, sizeof(sd));
  sd.BufferDesc.Width = 640u;
  sd.BufferDesc.Height = 480u;
  sd.BufferDesc.RefreshRate.Numerator = 60u;
  sd.BufferDesc.RefreshRate.Denominator = 1u;
  sd.BufferDesc.Format = 87u; /* DXGI_FORMAT_B8G8R8A8_UNORM */
  sd.SampleDesc.Count = 1u;
  sd.BufferUsage = 0x20u; /* DXGI_USAGE_RENDER_TARGET_OUTPUT */
  sd.BufferCount = 1u;
  sd.OutputWindow = hwnd;
  sd.Windowed = 1;
  sd.SwapEffect = 0u; /* DXGI_SWAP_EFFECT_DISCARD */
  const UINT feature_levels[2] = {0xb000u, 0xa000u};
  IDXGISwapChain* sc = NULL;
  ID3D11Device* dev = NULL;
  ID3D11DeviceContext* ctx = NULL;
  UINT fl = 0;
  int is_warp = 0;
  HRESULT hr = (HRESULT)0x80004005u;
#if WOW64_THREAD_DIAG
  wow64_d3d11_run_thread_diag();
#endif
  print_stage("WOW64_D3D11_STAGE=calling_create_device", 39u, (uint32_t)(GetTickCount() - start_tick));
  if (pCreateDev) {
    print_stage("WOW64_D3D11_STAGE=calling_create_device_hw", 42u, (uint32_t)(GetTickCount() - start_tick));
    hr = pCreateDev(NULL, 1u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
    wow64_d3d11_log_hr("create_device_hw", hr);
    if ((hr < 0 || !dev || !ctx) && adapter0) {
      print_stage("WOW64_D3D11_STAGE=calling_create_device_adapter0", 48u, (uint32_t)(GetTickCount() - start_tick));
      hr = pCreateDev(adapter0, 0u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
      wow64_d3d11_log_hr("create_device_adapter0", hr);
    }
    if (hr < 0 || !dev || !ctx) {
      is_warp = 1;
      print_stage("WOW64_D3D11_STAGE=calling_create_device_warp", 44u, (uint32_t)(GetTickCount() - start_tick));
      hr = pCreateDev(NULL, 5u, NULL, 0u, feature_levels, 2u, 7u, &dev, &fl, &ctx);
      wow64_d3d11_log_hr("create_device_warp", hr);
    }
    if (adapter0) {
      adapter0->lpVtbl->Release(adapter0);
      adapter0 = NULL;
    }
    if (hr < 0 || !dev || !ctx) {
      print_hex_err("WOW64_D3D11_DRAW_FAIL=create_device hr=", 39u, (uint32_t)hr);
      TerminateProcess(GetCurrentProcess(), 5);
      ExitProcess(5);
    }
    print_d3d11_create_device_stage((uint32_t)(GetTickCount() - start_tick), is_warp, fl);
    static const GUID32 iid_dxgi_dev = {0x54ec77fau, 0x1377u, 0x44e6u, {0x8cu, 0x32u, 0x88u, 0xfdu, 0x5fu, 0x44u, 0xc8u, 0x4cu}};
    static const GUID32 iid_dxgi_factory = {0x7b7166ecu, 0x21c7u, 0x44aeu, {0xb2u, 0x1au, 0xc9u, 0xaeu, 0x32u, 0x1au, 0xe3u, 0x69u}};
    IDXGIDevice* dxgi_dev = NULL;
    IDXGIAdapter* dxgi_adapter = NULL;
    IDXGIFactory* dxgi_factory = NULL;
    int dxgi_chain_ok = 0;
    hr = dev->lpVtbl->QueryInterface(dev, &iid_dxgi_dev, (void**)&dxgi_dev);
    if (hr < 0 || !dxgi_dev) {
      print_hex_err("WOW64_D3D11_DRAW_ERR=qi_dxgi_device hr=", 39u, (uint32_t)hr);
    } else {
      hr = dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &dxgi_adapter);
      if (hr < 0 || !dxgi_adapter) {
        print_hex_err("WOW64_D3D11_DRAW_ERR=getadapter hr=", 35u, (uint32_t)hr);
      } else {
        hr = dxgi_adapter->lpVtbl->GetParent(dxgi_adapter, &iid_dxgi_factory, (void**)&dxgi_factory);
        if (hr < 0 || !dxgi_factory) {
          print_hex_err("WOW64_D3D11_DRAW_ERR=getparent_factory hr=", 42u, (uint32_t)hr);
        } else {
          dxgi_chain_ok = 1;
          hr = dxgi_factory->lpVtbl->CreateSwapChain(dxgi_factory, dev, &sd, &sc);
        }
      }
    }
    if (dxgi_factory) dxgi_factory->lpVtbl->Release(dxgi_factory);
    if (dxgi_adapter) dxgi_adapter->lpVtbl->Release(dxgi_adapter);
    if (dxgi_dev) dxgi_dev->lpVtbl->Release(dxgi_dev);
    if (!dxgi_chain_ok && pCreateDevSC) {
      ctx->lpVtbl->Release(ctx);
      dev->lpVtbl->Release(dev);
      ctx = NULL;
      dev = NULL;
      sc = NULL;
      hr = pCreateDevSC(NULL, is_warp ? 5u : 1u, NULL, 0u, feature_levels, 2u, 7u, &sd, &sc, &dev, &fl, &ctx);
    }
  } else {
    hr = pCreateDevSC(NULL, 1u, NULL, 0u, feature_levels, 2u, 7u, &sd, &sc, &dev, &fl, &ctx);
    if (hr >= 0 && dev && ctx) {
      print_d3d11_create_device_stage((uint32_t)(GetTickCount() - start_tick), 0, fl);
    }
  }
  if (hr < 0 || !sc || !dev || !ctx) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=create_swapchain\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 5);
    ExitProcess(5);
  }
  print_stage("WOW64_D3D11_STAGE=create_swapchain", 34u, (uint32_t)(GetTickCount() - start_tick));
  static const GUID32 iid_tex2d = {0x6f15aaf2u, 0xd208u, 0x4e89u, {0x9au, 0xb4u, 0x48u, 0x95u, 0x35u, 0xd3u, 0x4fu, 0x9cu}};
  ID3D11Texture2D* backbuf = NULL;
  hr = sc->lpVtbl->GetBuffer(sc, 0u, &iid_tex2d, (void**)&backbuf);
  if (hr < 0 || !backbuf) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=getbuffer\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 6);
    ExitProcess(6);
  }
  ID3D11RenderTargetView* rtv = NULL;
  hr = dev->lpVtbl->CreateRenderTargetView(dev, backbuf, NULL, &rtv);
  if (hr < 0 || !rtv) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=creatertv\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 7);
    ExitProcess(7);
  }
  static const float clear_color[4] = {16.0f / 255.0f, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f};
  static const D3D11_VIEWPORT vp = {0.0f, 0.0f, 640.0f, 480.0f, 0.0f, 1.0f};
  ctx->lpVtbl->OMSetRenderTargets(ctx, 1u, &rtv, NULL);
  ctx->lpVtbl->RSSetViewports(ctx, 1u, &vp);
  ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear_color);

#if !WOW64_NO_DRAW
  ID3D11VertexShader* vs = NULL;
  ID3D11PixelShader* ps = NULL;
  ID3D11InputLayout* input_layout = NULL;
  ID3D11Buffer* vb = NULL;
  {
    static const uint8_t k_vs_dxbc[356] = {
        0x44, 0x58, 0x42, 0x43, 0x72, 0x25, 0x18, 0xA3, 0x8D, 0x17, 0xE5, 0x16, 0xA9, 0x36, 0x99, 0x55,
        0x38, 0xAA, 0x9E, 0x45, 0x01, 0x00, 0x00, 0x00, 0x64, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
        0x2C, 0x00, 0x00, 0x00, 0x7C, 0x00, 0x00, 0x00, 0xD0, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
        0x48, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x03, 0x00, 0x00, 0x41, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x0F, 0x00, 0x00, 0x50, 0x4F, 0x53, 0x49,
        0x54, 0x49, 0x4F, 0x4E, 0x00, 0x43, 0x4F, 0x4C, 0x4F, 0x52, 0x00, 0xAB, 0x4F, 0x53, 0x47, 0x4E,
        0x4C, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0F, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x50,
        0x6F, 0x73, 0x69, 0x74, 0x69, 0x6F, 0x6E, 0x00, 0x43, 0x4F, 0x4C, 0x4F, 0x52, 0x00, 0xAB, 0xAB,
        0x53, 0x48, 0x44, 0x52, 0x8C, 0x00, 0x00, 0x00, 0x40, 0x00, 0x01, 0x00, 0x23, 0x00, 0x00, 0x00,
        0x6A, 0x08, 0x00, 0x01, 0x5F, 0x00, 0x00, 0x03, 0x32, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x5F, 0x00, 0x00, 0x03, 0xF2, 0x10, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x67, 0x00, 0x00, 0x04,
        0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03,
        0xF2, 0x20, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x05, 0x32, 0x20, 0x10, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x46, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00, 0x00, 0x08,
        0xC2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x36, 0x00, 0x00, 0x05,
        0xF2, 0x20, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x46, 0x1E, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x3E, 0x00, 0x00, 0x01,
    };
    static const uint8_t k_ps_dxbc[248] = {
        0x44, 0x58, 0x42, 0x43, 0xB6, 0xC9, 0xBD, 0x75, 0x7F, 0xEE, 0x50, 0xF8, 0xBE, 0xBB, 0x6F, 0x9F,
        0xCC, 0x1A, 0x42, 0x8F, 0x01, 0x00, 0x00, 0x00, 0xF8, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
        0x2C, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0xB4, 0x00, 0x00, 0x00, 0x49, 0x53, 0x47, 0x4E,
        0x4C, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x38, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x0F, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x0F, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x50,
        0x6F, 0x73, 0x69, 0x74, 0x69, 0x6F, 0x6E, 0x00, 0x43, 0x4F, 0x4C, 0x4F, 0x52, 0x00, 0xAB, 0xAB,
        0x4F, 0x53, 0x47, 0x4E, 0x2C, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
        0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x53, 0x56, 0x5F, 0x54, 0x61, 0x72, 0x67, 0x65,
        0x74, 0x00, 0xAB, 0xAB, 0x53, 0x48, 0x44, 0x52, 0x3C, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
        0x0F, 0x00, 0x00, 0x00, 0x6A, 0x08, 0x00, 0x01, 0x62, 0x10, 0x00, 0x03, 0xF2, 0x10, 0x10, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00, 0x03, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x36, 0x00, 0x00, 0x05, 0xF2, 0x20, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46, 0x1E, 0x10, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x01,
    };
    HRESULT shr = dev->lpVtbl->CreateVertexShader(dev, k_vs_dxbc, (uint32_t)sizeof(k_vs_dxbc), NULL, &vs);
    if (shr < 0 || !vs) {
      print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)shr);
      static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=shaders\n";
      print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
      TerminateProcess(GetCurrentProcess(), 12);
      ExitProcess(12);
    }
    shr = dev->lpVtbl->CreatePixelShader(dev, k_ps_dxbc, (uint32_t)sizeof(k_ps_dxbc), NULL, &ps);
    if (shr < 0 || !ps) {
      print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)shr);
      static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=shaders\n";
      print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
      TerminateProcess(GetCurrentProcess(), 12);
      ExitProcess(12);
    }
    static const D3D11_INPUT_ELEMENT_DESC layout_desc[2] = {
        {"POSITION", 0u, 16u /* R32G32_FLOAT */, 0u, 0u, 0u, 0u},
        {"COLOR", 0u, 2u /* R32G32B32A32_FLOAT */, 0u, 8u, 0u, 0u},
    };
    shr = dev->lpVtbl->CreateInputLayout(
        dev, layout_desc, 2u, k_vs_dxbc, (uint32_t)sizeof(k_vs_dxbc), &input_layout);
    if (shr < 0 || !input_layout) {
      print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)shr);
      static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=shaders\n";
      print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
      TerminateProcess(GetCurrentProcess(), 12);
      ExitProcess(12);
    }
    static const TriangleVertex verts[3] = {
        {0.0f, 0.6875f, 1.0f, 0.0f, 0.0f, 1.0f},
        {0.6875f, -0.6875f, 0.0f, 1.0f, 0.0f, 1.0f},
        {-0.6875f, -0.6875f, 0.0f, 0.0f, 1.0f, 1.0f},
    };
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(verts);
    bd.Usage = 0u;
    bd.BindFlags = 1u; /* D3D11_BIND_VERTEX_BUFFER */
    D3D11_SUBRESOURCE_DATA init_data;
    memset(&init_data, 0, sizeof(init_data));
    init_data.pSysMem = verts;
    if (dev->lpVtbl->CreateBuffer(dev, &bd, &init_data, &vb) < 0 || !vb) {
      static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=shaders\n";
      print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
      TerminateProcess(GetCurrentProcess(), 12);
      ExitProcess(12);
    }
    D3D11_RASTERIZER_DESC rs_desc;
    memset(&rs_desc, 0, sizeof(rs_desc));
    rs_desc.FillMode = 3u; /* D3D11_FILL_SOLID */
    rs_desc.CullMode = 1u; /* D3D11_CULL_NONE */
    rs_desc.DepthClipEnable = 1u;
    ID3D11RasterizerState* rs_state = NULL;
    if (dev->lpVtbl->CreateRasterizerState(dev, &rs_desc, &rs_state) >= 0 && rs_state) {
      ctx->lpVtbl->RSSetState(ctx, rs_state);
    }
    const UINT stride = sizeof(TriangleVertex);
    const UINT offset = 0u;
    ctx->lpVtbl->IASetInputLayout(ctx, input_layout);
    ctx->lpVtbl->IASetVertexBuffers(ctx, 0u, 1u, &vb, &stride, &offset);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, 4u /* D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST */);
    ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0u);
    ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0u);
    ctx->lpVtbl->Draw(ctx, 3u, 0u);
  }
#endif

  D3D11_TEXTURE2D_DESC st_desc;
  memset(&st_desc, 0, sizeof(st_desc));
  st_desc.Width = 640u;
  st_desc.Height = 480u;
  st_desc.MipLevels = 1u;
  st_desc.ArraySize = 1u;
  st_desc.Format = 87u; /* DXGI_FORMAT_B8G8R8A8_UNORM */
  st_desc.SampleDesc.Count = 1u;
  st_desc.Usage = 3u; /* D3D11_USAGE_STAGING */
  st_desc.CPUAccessFlags = 0x20000u; /* D3D11_CPU_ACCESS_READ */
  ID3D11Texture2D* staging = NULL;
  hr = dev->lpVtbl->CreateTexture2D(dev, &st_desc, NULL, &staging);
  if (hr < 0 || !staging) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=createstaging\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 8);
    ExitProcess(8);
  }
  ctx->lpVtbl->CopyResource(ctx, staging, backbuf);
  ctx->lpVtbl->Flush(ctx);
  D3D11_MAPPED_SUBRESOURCE mapped;
  memset(&mapped, 0, sizeof(mapped));
  hr = ctx->lpVtbl->Map(ctx, staging, 0u, 1u /* D3D11_MAP_READ */, 0u, &mapped);
  if (hr < 0 || !mapped.pData) {
    print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)hr);
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=map\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 9);
    ExitProcess(9);
  }
  const uint8_t* rows = (const uint8_t*)mapped.pData;
  uint32_t corner = *(const uint32_t*)(rows + 4u * mapped.RowPitch + 4u * 4u);
  uint32_t center = *(const uint32_t*)(rows + 240u * mapped.RowPitch + 320u * 4u);
  ctx->lpVtbl->Unmap(ctx, staging, 0u);
  staging->lpVtbl->Release(staging);
#if WOW64_NO_DRAW
  if ((center & 0x00FFFFFFu) != (corner & 0x00FFFFFFu)) {
#else
  if ((center & 0x00FFFFFFu) == 0u || (center & 0x00FFFFFFu) == (corner & 0x00FFFFFFu)) {
#endif
    static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=pixel\n";
    print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
    TerminateProcess(GetCurrentProcess(), 10);
    ExitProcess(10);
  }
  {
    static const char hex[] = "0123456789ABCDEF";
    char px_msg[64];
    static const char pfx[] = "WOW64_D3D11_DRAW_PIXEL=0x";
    static const char mid[] = " CORNER=0x";
    int idx = 0;
    for (int i = 0; i < (int)(sizeof(pfx) - 1); ++i) px_msg[idx++] = pfx[i];
    for (int s = 28; s >= 0; s -= 4) px_msg[idx++] = hex[(center >> s) & 0xFu];
    for (int i = 0; i < (int)(sizeof(mid) - 1); ++i) px_msg[idx++] = mid[i];
    for (int s = 28; s >= 0; s -= 4) px_msg[idx++] = hex[(corner >> s) & 0xFu];
    px_msg[idx++] = '\n';
    print_lit(px_msg, (DWORD)idx);
  }
  print_stage("WOW64_D3D11_STAGE=draw", 22u, (uint32_t)(GetTickCount() - start_tick));
  for (int frame = 0; frame < 3; ++frame) {
    hr = sc->lpVtbl->Present(sc, 0u, 0u);
    if (hr < 0) {
      print_hex_err("WOW64_D3D11_DRAW_ERR=", 21u, (uint32_t)hr);
      static const char fail_msg[] = "WOW64_D3D11_DRAW_FAIL=present\n";
      print_lit(fail_msg, (DWORD)(sizeof(fail_msg) - 1));
      TerminateProcess(GetCurrentProcess(), 11);
      ExitProcess(11);
    }
  }
  print_stage("WOW64_D3D11_STAGE=present", 25u, (uint32_t)(GetTickCount() - start_tick));
  static const char ok_msg[] = "WOW64_D3D11_DRAW_OK\n";
  print_lit(ok_msg, (DWORD)(sizeof(ok_msg) - 1));
#if WOW64_HOLD_MS > 0
  Sleep((DWORD)WOW64_HOLD_MS);
#endif
  /* Exit directly via TerminateProcess to avoid DXVK worker-thread unwind SIGSEGV. */
  DestroyWindow(hwnd);
  FlushFileBuffers(GetStdHandle(STD_OUTPUT_HANDLE));
  (void)rtv;
  (void)backbuf;
#if !WOW64_NO_DRAW
  (void)vb;
  (void)input_layout;
  (void)ps;
  (void)vs;
#endif
#endif
  static const char msg[] = "WOW64_PROBE_OK\n";
  print_lit(msg, (DWORD)(sizeof(msg) - 1));
  FlushFileBuffers(GetStdHandle(STD_OUTPUT_HANDLE));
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


def verify_pe32_header(data: bytes, expected_subsystem: int | None = None) -> None:
    """Validate that generated bytes form a Win32 i386 PE32 (0x014c / 0x010b) image."""
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise RuntimeError("Generated executable is missing MZ DOS header")
    e_lfanew = int.from_bytes(data[0x3C:0x40], "little")
    if e_lfanew < 0x40 or e_lfanew + 26 > len(data):
        raise RuntimeError(f"Generated executable has invalid e_lfanew offset: {e_lfanew}")
    if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise RuntimeError("Generated executable is missing PE signature")
    machine = int.from_bytes(data[e_lfanew + 4 : e_lfanew + 6], "little")
    if machine != 0x014C:
        raise RuntimeError(f"Expected PE32 i386 machine 0x014c, got 0x{machine:04x}")
    opt_magic = int.from_bytes(data[e_lfanew + 24 : e_lfanew + 26], "little")
    if opt_magic != 0x010B:
        raise RuntimeError(f"Expected PE32 optional magic 0x010b, got 0x{opt_magic:04x}")
    if expected_subsystem is not None:
        if e_lfanew + 94 > len(data):
            raise RuntimeError("Generated executable is truncated before PE32 subsystem field")
        subsystem = int.from_bytes(data[e_lfanew + 92 : e_lfanew + 94], "little")
        if subsystem != expected_subsystem:
            raise RuntimeError(f"Expected PE32 subsystem {expected_subsystem}, got {subsystem}")


def resolve_marker(args: argparse.Namespace) -> str:
    """Return the expected stdout success marker for the selected probe mode."""
    if args.gui:
        return "WOW64_GUI_PROBE_OK"
    if args.d3d9_draw:
        return "WOW64_D3D9_DRAW_OK"
    if args.d3d9:
        return "WOW64_D3D9_PROBE_OK"
    if args.d3d11_draw:
        return "WOW64_D3D11_DRAW_OK"
    if args.d3d11:
        return "WOW64_D3D11_PROBE_OK"
    return "WOW64_PROBE_OK"


def main() -> None:
    parser = argparse.ArgumentParser(description="Build standalone Win32 (i386) PE32 WoW64 probe executable")
    parser.add_argument("--output", required=True, help="Output .exe path")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--gui", action="store_true", help="Include 32-bit user32.dll RegisterClassExA/CreateWindowExA GUI probe")
    mode.add_argument("--d3d9", action="store_true", help="Include 32-bit d3d9.dll Direct3DCreate9(32) probe")
    mode.add_argument("--d3d9-draw", action="store_true", help="Include 32-bit d3d9.dll 256x256 triangle draw + readback probe")
    mode.add_argument("--d3d11", action="store_true", help="Include 32-bit d3d11.dll D3D11CreateDevice probe")
    mode.add_argument("--d3d11-draw", action="store_true", help="Include 32-bit d3d11.dll 256x256 ClearRenderTargetView + Present + readback probe")
    parser.add_argument("--no-draw", action="store_true", help="Skip triangle draw in --d3d9-draw / --d3d11-draw (clear-only negative check)")
    parser.add_argument("--thread-diag", action="store_true", help="Run a pre-D3D11CreateDevice 32-bit CreateThread+TEB/PEB diagnostic")
    parser.add_argument("--hold-ms", type=int, default=0, help="Sleep N ms after *_DRAW_OK before destroying window and exiting")
    parser.add_argument("--subsystem", choices=("console", "windows"), default="console", help="PE32 subsystem (default: console)")
    parser.add_argument("--dry-run", action="store_true", help="Plan build and emit manifest without invoking clang/lld-link or writing .exe")
    parser.add_argument("--manifest-out", default="", help="Optional JSON manifest output path")
    args = parser.parse_args()
    if not str(args.output).strip():
        parser.error("--output must be non-empty")
    if args.manifest_out and not str(args.manifest_out).strip():
        parser.error("--manifest-out must be non-empty when provided")
    if args.hold_ms < 0 or args.hold_ms > 0xFFFFFFFF:
        parser.error("--hold-ms must be between 0 and 4294967295")
    if args.no_draw and not (args.d3d9_draw or args.d3d11_draw):
        parser.error("--no-draw requires --d3d9-draw or --d3d11-draw")

    out_path = pathlib.Path(args.output).resolve()
    if out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    manifest_path = pathlib.Path(args.manifest_out).resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if manifest_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {manifest_path}")

    out_bytes: bytes | None = None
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
            if args.gui or args.d3d9_draw or args.d3d11_draw:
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
                f"-DWOW64_D3D9_DRAW={1 if args.d3d9_draw else 0}",
                f"-DWOW64_D3D11={1 if args.d3d11 else 0}",
                f"-DWOW64_D3D11_DRAW={1 if args.d3d11_draw else 0}",
                f"-DWOW64_NO_DRAW={1 if args.no_draw else 0}",
                f"-DWOW64_THREAD_DIAG={1 if args.thread_diag else 0}",
                f"-DWOW64_HOLD_MS={int(args.hold_ms)}",
                "-c",
                str(src_path),
                "-o",
                str(obj_path),
            ]
            subprocess.run(compile_cmd, check=True)

            staged_out = tmp_dir / "wow64_probe.exe"
            link_cmd = [
                lld_link,
                "/Brepro",
                "/machine:x86",
                f"/subsystem:{args.subsystem}",
                "/entry:mainCRTStartup",
                "/nodefaultlib",
                "/stack:0x100000,0x10000",
                f"/out:{staged_out}",
                str(obj_path),
                *libs,
            ]
            subprocess.run(link_cmd, check=True)

            out_bytes = staged_out.read_bytes()
            verify_pe32_header(out_bytes, expected_subsystem=2 if args.subsystem == "windows" else 3)

        fd, tmp_out_name = tempfile.mkstemp(prefix=".wow64-probe-", dir=out_path.parent)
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
            "format": "PE32",
            "machine": "I386",
            "machineCode": "0x014c",
            "optionalMagic": "0x10b",
            "subsystem": "WINDOWS_GUI" if args.subsystem == "windows" else "WINDOWS_CUI",
            "entryPoint": "mainCRTStartup",
            "gui": bool(args.gui),
            "d3d9": bool(args.d3d9),
            "d3d9Draw": bool(args.d3d9_draw),
            "d3d11": bool(args.d3d11),
            "d3d11Draw": bool(args.d3d11_draw),
            "noDraw": bool(args.no_draw),
            "holdMs": int(args.hold_ms),
            "marker": resolve_marker(args),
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
