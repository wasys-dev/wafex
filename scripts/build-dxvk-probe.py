#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Build a minimal standalone Win64 PE32+ DXVK/D3D11/D3D9 probe executable.

Strictly L3 guest binary generator with zero Wine source code or headers.
"""

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import struct


IMAGE_BASE = 0x140000000
IMAGE_BASE_PE32 = 0x00400000
SECTION_ALIGNMENT = 0x1000
FILE_ALIGNMENT = 0x200
TEXT_RVA = 0x1000
RDATA_RVA = 0x2000

KERNEL32_IMPORTS = (
    "LoadLibraryA",
    "GetProcAddress",
    "GetStdHandle",
    "WriteFile",
    "ExitProcess",
    "GetModuleHandleA",
    "GetLastError",
    "Sleep",
    "GetTickCount64",
    "FlushFileBuffers",
)

USER32_IMPORTS = (
    "CreateWindowExA",
    "ShowWindow",
)


def align_up(value: int, align: int) -> int:
    return (value + align - 1) & ~(align - 1)


def build_rdata(mode: str = "probe"):
    buf = bytearray()
    dll_specs = [("KERNEL32.dll", KERNEL32_IMPORTS if mode == "d3d11-present" else KERNEL32_IMPORTS[:5])]
    if mode == "d3d11-present":
        dll_specs.append(("USER32.dll", USER32_IMPORTS))

    # Import Directory Table: 1 entry per DLL + 1 null terminator entry (20 bytes each)
    idt_size = (len(dll_specs) + 1) * 20
    buf.extend(b"\x00" * idt_size)
    while len(buf) % 16:
        buf.append(0)

    ilt_offsets = []
    for _, funcs in dll_specs:
        ilt_offsets.append(len(buf))
        buf.extend(b"\x00" * ((len(funcs) + 1) * 8))

    iat_start_offset = len(buf)
    iat_offsets = []
    for _, funcs in dll_specs:
        iat_offsets.append(len(buf))
        buf.extend(b"\x00" * ((len(funcs) + 1) * 8))
    iat_total_size = len(buf) - iat_start_offset

    iat_rvas = {}
    for dll_idx, (dll_name, funcs) in enumerate(dll_specs):
        if len(buf) % 2:
            buf.append(0)
        dll_name_rva = RDATA_RVA + len(buf)
        buf.extend(dll_name.encode("ascii") + b"\x00")
        struct.pack_into(
            "<IIIII",
            buf,
            dll_idx * 20,
            RDATA_RVA + ilt_offsets[dll_idx],
            0,
            0,
            dll_name_rva,
            RDATA_RVA + iat_offsets[dll_idx],
        )
        for fn_idx, name in enumerate(funcs):
            if len(buf) % 2:
                buf.append(0)
            hn_rva = RDATA_RVA + len(buf)
            buf.extend(struct.pack("<H", 0))
            buf.extend(name.encode("ascii") + b"\x00")
            struct.pack_into("<Q", buf, ilt_offsets[dll_idx] + fn_idx * 8, hn_rva)
            struct.pack_into("<Q", buf, iat_offsets[dll_idx] + fn_idx * 8, hn_rva)
            iat_rvas[name] = RDATA_RVA + iat_offsets[dll_idx] + fn_idx * 8

    # Probe / present strings & constants
    strings = {}
    if mode == "d3d11-present":
        entries = (
            ("d3d11_dll", b"d3d11.dll\x00"),
            ("d3d11_swapchain_fn", b"D3D11CreateDeviceAndSwapChain\x00"),
            ("d3d11_fn", b"D3D11CreateDevice\x00"),
            ("wnd_class", b"STATIC\x00"),
            ("wnd_title", b"FEX DXVK D3D11 Present\x00"),
            ("msg_step0_start", b"DXVK_PRESENT_STEP0_START\n"),
            ("msg_step1_hwnd", b"DXVK_PRESENT_HWND_OK\n"),
            ("msg_createwin_ok", b"DXVK_CREATEWIN_OK\n"),
            ("msg_createwin_err", b"DXVK_CREATEWIN_ERR=0x"),
            ("msg_step1_err", b"DXVK_PRESENT_STEP1_HWND_ERR 0x"),
            ("msg_step2_dll", b"DXVK_PRESENT_STEP2_D3D11_DLL\n"),
            ("msg_d3d11_load_ok", b"DXVK_D3D11_LOAD_OK\n"),
            ("msg_swapchain_call", b"DXVK_SWAPCHAIN_CALL\n"),
            ("msg_step2_err", b"DXVK_PRESENT_STEP2_D3D11_ERR 0x"),
            ("msg_step3_ok", b"DXVK_D3D11_DEVICE_OK\n"),
            ("msg_step3_err", b"DXVK_PRESENT_STEP3_DEVICE_ERR 0x"),
            ("msg_swapchain_ok", b"DXVK_D3D11_SWAPCHAIN_OK\n"),
            ("msg_swapchain_err", b"DXVK_D3D11_SWAPCHAIN_ERR=0x"),
            ("msg_headless_ok", b"DXVK_D3D11_HEADLESS_OK\n"),
            ("msg_headless_err", b"DXVK_D3D11_HEADLESS_ERR=0x"),
            ("msg_step4_ok", b"DXVK_PRESENT_STEP4_GETBUF_OK\n"),
            ("msg_step4_err", b"DXVK_PRESENT_STEP4_GETBUF_ERR 0x"),
            ("msg_step5_ok", b"DXVK_PRESENT_STEP5_RTV_OK\n"),
            ("msg_step5_err", b"DXVK_PRESENT_STEP5_RTV_ERR 0x"),
            ("msg_present_err", b"DXVK_PRESENT_STEP6_PRESENT_ERR 0x"),
            ("msg_present_frame0_ok", b"DXVK_PRESENT_FRAME0_OK\n"),
            ("msg_present_ok", b"DXVK_PRESENT_FRAMES_OK\n"),
            ("msg_fps_prefix", b"DXVK_PRESENT_FPS="),
            ("d3d9_dll", b"d3d9.dll\x00"),
            ("d3d9_fn", b"Direct3DCreate9\x00"),
            ("msg_d3d9_call", b"DXVK_D3D9_CALL\n"),
            ("msg_d3d9_ok", b"DXVK_D3D9_OK\n"),
            ("msg_fail", b"DXVK_PRESENT_FAIL\n"),
        )
    else:
        entries = (
            ("d3d11_dll", b"d3d11.dll\x00"),
            ("d3d11_fn", b"D3D11CreateDevice\x00"),
            ("d3d9_dll", b"d3d9.dll\x00"),
            ("d3d9_fn", b"Direct3DCreate9\x00"),
            ("msg_d3d11_device_ok", b"DXVK_D3D11_DEVICE_OK\n"),
            ("msg_d3d11_device_err", b"DXVK_D3D11_DEVICE_ERR 0x"),
            ("msg_d3d11_loaded", b"DXVK_D3D11_LOADED\n"),
            ("msg_d3d9_ok", b"DXVK_D3D9_OK\n"),
            ("msg_d3d9_null", b"DXVK_D3D9_NULL\n"),
            ("msg_d3d9_loaded", b"DXVK_D3D9_LOADED\n"),
            ("msg_fail", b"DXVK_PROBE_FAIL\n"),
        )
    for key, text in entries:
        strings[key] = (RDATA_RVA + len(buf), len(text))
        buf.extend(text)

    if mode == "d3d11-present":
        while len(buf) % 16:
            buf.append(0)
        strings["iid_id3d11texture2d"] = (RDATA_RVA + len(buf), 16)
        buf.extend(struct.pack("<IHH8B", 0x6F15AAF2, 0xD208, 0x4E89, 0x9A, 0xB4, 0x48, 0x95, 0x35, 0xD3, 0x4F, 0x9C))
        strings["clear_color_a"] = (RDATA_RVA + len(buf), 16)
        buf.extend(struct.pack("<4f", 0.95, 0.25, 0.15, 1.0))
        strings["clear_color_b"] = (RDATA_RVA + len(buf), 16)
        buf.extend(struct.pack("<4f", 0.10, 0.85, 0.35, 1.0))

    return bytes(buf), iat_rvas, strings, RDATA_RVA + iat_start_offset, iat_total_size, idt_size


class X64Builder:
    def __init__(self, base_rva: int):
        self.base_rva = base_rva
        self.code = bytearray()
        self.labels = {}
        self.fixups = []

    def here(self) -> int:
        return self.base_rva + len(self.code)

    def label(self, name: str):
        self.labels[name] = self.here()

    def emit(self, data: bytes):
        self.code.extend(data)

    def _emit_rip_rel32(self, target_rva: int):
        pos = len(self.code)
        self.code.extend(b"\x00\x00\x00\x00")
        next_rva = self.base_rva + len(self.code)
        struct.pack_into("<i", self.code, pos, target_rva - next_rva)

    def lea_rcx(self, target_rva: int):
        self.emit(b"\x48\x8d\x0d")
        self._emit_rip_rel32(target_rva)

    def lea_rdx(self, target_rva: int):
        self.emit(b"\x48\x8d\x15")
        self._emit_rip_rel32(target_rva)

    def lea_r8(self, target_rva: int):
        self.emit(b"\x4c\x8d\x05")
        self._emit_rip_rel32(target_rva)

    def lea_rax(self, target_rva: int):
        self.emit(b"\x48\x8d\x05")
        self._emit_rip_rel32(target_rva)

    def mov_rax_iat(self, slot_rva: int):
        self.emit(b"\x48\x8b\x05")
        self._emit_rip_rel32(slot_rva)

    def call_iat(self, slot_rva: int):
        self.emit(b"\xff\x15")
        self._emit_rip_rel32(slot_rva)

    def jmp_label(self, name: str):
        self.emit(b"\xe9")
        self.fixups.append((len(self.code), name))
        self.emit(b"\x00\x00\x00\x00")

    def call_label(self, name: str):
        self.emit(b"\xe8")
        self.fixups.append((len(self.code), name))
        self.emit(b"\x00\x00\x00\x00")

    def jz_label(self, name: str):
        self.emit(b"\x0f\x84")
        self.fixups.append((len(self.code), name))
        self.emit(b"\x00\x00\x00\x00")

    def jnz_label(self, name: str):
        self.emit(b"\x0f\x85")
        self.fixups.append((len(self.code), name))
        self.emit(b"\x00\x00\x00\x00")

    def finalize(self) -> bytes:
        for offset, name in self.fixups:
            target = self.labels[name]
            next_rva = self.base_rva + offset + 4
            struct.pack_into("<i", self.code, offset, target - next_rva)
        return bytes(self.code)


def build_text(iat_rvas, strings):
    asm = X64Builder(TEXT_RVA)
    # Prologue: push rbx; push rsi; push rdi; sub rsp, 0x70
    # rbx = hStdOut, rsi = passCount (0..2), rdi = scratch
    asm.emit(b"\x53\x56\x57\x48\x83\xec\x70")
    # xor esi, esi
    asm.emit(b"\x31\xf6")

    # GetStdHandle(-11) -> mov ecx, -11; call [GetStdHandle]; mov rbx, rax
    asm.emit(b"\xb9\xf5\xff\xff\xff")
    asm.call_iat(iat_rvas["GetStdHandle"])
    asm.emit(b"\x48\x89\xc3")

    def emit_write(str_key: str):
        rva, length = strings[str_key]
        # WriteFile(rbx, rva, length - (1 if nul), &written [rsp+0x60], 0)
        n = length - 1 if str_key.endswith("_dll") or str_key.endswith("_fn") else length
        # mov rcx, rbx
        asm.emit(b"\x48\x89\xd9")
        asm.lea_rdx(rva)
        # mov r8d, n
        asm.emit(b"\x41\xb8" + struct.pack("<I", n))
        # lea r9, [rsp+0x60]
        asm.emit(b"\x4c\x8d\x4c\x24\x60")
        # mov qword ptr [rsp+0x20], 0
        asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
        asm.call_iat(iat_rvas["WriteFile"])

    # --- D3D11 probe ---
    asm.lea_rcx(strings["d3d11_dll"][0])
    asm.call_iat(iat_rvas["LoadLibraryA"])
    # test rax, rax; jz try_d3d9
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("try_d3d9")
    # mov rcx, rax; lea rdx, [d3d11_fn]; call GetProcAddress
    asm.emit(b"\x48\x89\xc1")
    asm.lea_rdx(strings["d3d11_fn"][0])
    asm.call_iat(iat_rvas["GetProcAddress"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("try_d3d9")
    # mov rdi, rax
    asm.emit(b"\x48\x89\xc7")
    # inc esi
    asm.emit(b"\xff\xc6")
    emit_write("msg_d3d11_loaded")
    # mov qword ptr [rsp+0x50], 0; mov qword ptr [rsp+0x58], 0; mov dword ptr [rsp+0x68], 0
    asm.emit(b"\x48\xc7\x44\x24\x50\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x58\x00\x00\x00\x00")
    asm.emit(b"\xc7\x44\x24\x68\x00\x00\x00\x00")
    # D3D11CreateDevice(NULL, 1, NULL, 0, NULL, 0, 7, &pDev, &fl, &pCtx)
    asm.emit(b"\x31\xc9")  # xor ecx, ecx
    asm.emit(b"\xba\x01\x00\x00\x00")  # mov edx, 1
    asm.emit(b"\x45\x31\xc0")  # xor r8d, r8d
    asm.emit(b"\x45\x31\xc9")  # xor r9d, r9d
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")  # pFeatureLevels = NULL
    asm.emit(b"\x48\xc7\x44\x24\x28\x00\x00\x00\x00")  # FeatureLevels = 0
    asm.emit(b"\x48\xc7\x44\x24\x30\x07\x00\x00\x00")  # SDKVersion = 7
    asm.emit(b"\x48\x8d\x44\x24\x50\x48\x89\x44\x24\x38")  # [rsp+0x38] = &pDev
    asm.emit(b"\x48\x8d\x44\x24\x68\x48\x89\x44\x24\x40")  # [rsp+0x40] = &fl
    asm.emit(b"\x48\x8d\x44\x24\x58\x48\x89\x44\x24\x48")  # [rsp+0x48] = &pCtx
    # call rdi
    asm.emit(b"\xff\xd7")
    # mov edi, eax; test eax, eax; jnz d3d11_err
    asm.emit(b"\x89\xc7\x85\xc0")
    asm.jnz_label("d3d11_err")
    emit_write("msg_d3d11_device_ok")
    # if (pCtx) pCtx->Release()
    asm.emit(b"\x48\x8b\x4c\x24\x58\x48\x85\xc9")
    asm.jz_label("skip_ctx_release")
    asm.emit(b"\x48\x8b\x01\xff\x50\x10")
    asm.label("skip_ctx_release")
    # if (pDev) pDev->Release()
    asm.emit(b"\x48\x8b\x4c\x24\x50\x48\x85\xc9")
    asm.jz_label("try_d3d9")
    asm.emit(b"\x48\x8b\x01\xff\x50\x10")
    asm.jmp_label("try_d3d9")

    asm.label("d3d11_err")
    emit_write("msg_d3d11_device_err")
    # Format edi (HRESULT) as 8 uppercase hex chars + '\n' at [rsp+0x50..0x58]
    asm.emit(b"\xb9\x08\x00\x00\x00")  # mov ecx, 8
    asm.emit(b"\x48\x8d\x54\x24\x57")  # lea rdx, [rsp+0x57]
    asm.label("d3d11_hex_loop")
    asm.emit(b"\x89\xf8")              # mov eax, edi
    asm.emit(b"\x83\xe0\x0f")          # and eax, 0x0f
    asm.emit(b"\x3c\x0a")              # cmp al, 10
    asm.emit(b"\x72\x02")              # jb +2
    asm.emit(b"\x04\x07")              # add al, 7
    asm.emit(b"\x04\x30")              # add al, '0'
    asm.emit(b"\x88\x02")              # mov [rdx], al
    asm.emit(b"\xc1\xef\x04")          # shr edi, 4
    asm.emit(b"\x48\xff\xca")          # dec rdx
    asm.emit(b"\xff\xc9")              # dec ecx
    asm.jnz_label("d3d11_hex_loop")
    asm.emit(b"\xc6\x44\x24\x58\x0a")  # mov byte ptr [rsp+0x58], '\n'
    # WriteFile(rbx, rsp+0x50, 9, &written [rsp+0x60], 0)
    asm.emit(b"\x48\x89\xd9")
    asm.emit(b"\x48\x8d\x54\x24\x50")
    asm.emit(b"\x41\xb8\x09\x00\x00\x00")
    asm.emit(b"\x4c\x8d\x4c\x24\x60")
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["WriteFile"])

    # --- D3D9 probe ---
    asm.label("try_d3d9")
    asm.lea_rcx(strings["d3d9_dll"][0])
    asm.call_iat(iat_rvas["LoadLibraryA"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("done")
    asm.emit(b"\x48\x89\xc1")
    asm.lea_rdx(strings["d3d9_fn"][0])
    asm.call_iat(iat_rvas["GetProcAddress"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("done")
    # mov rdi, rax
    asm.emit(b"\x48\x89\xc7")
    asm.emit(b"\xff\xc6")
    emit_write("msg_d3d9_loaded")
    # Direct3DCreate9(32)
    asm.emit(b"\xb9\x20\x00\x00\x00")
    asm.emit(b"\xff\xd7")
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("d3d9_null")
    # Save d3d9 in rdi, print DXVK_D3D9_OK, then d3d9->Release()
    asm.emit(b"\x48\x89\xc7")
    emit_write("msg_d3d9_ok")
    asm.emit(b"\x48\x89\xf9\x48\x8b\x01\xff\x50\x10")
    asm.jmp_label("done")

    asm.label("d3d9_null")
    emit_write("msg_d3d9_null")

    asm.label("done")
    # test esi, esi; jnz exit_ok
    asm.emit(b"\x85\xf6")
    asm.jnz_label("exit_ok")
    emit_write("msg_fail")
    asm.emit(b"\xb9\x01\x00\x00\x00")
    asm.call_iat(iat_rvas["ExitProcess"])

    asm.label("exit_ok")
    asm.emit(b"\x31\xc9")
    asm.call_iat(iat_rvas["ExitProcess"])

    return asm.finalize()


def build_text_present(iat_rvas, strings):
    asm = X64Builder(TEXT_RVA)
    # Prologue: push rbx; push rsi; push rdi; push rbp; sub rsp, 0x108
    # rbx = hStdOut, rsi = frame idx, rdi = fn ptr, rbp = HWND
    asm.emit(b"\x53\x56\x57\x55\x48\x81\xec\x08\x01\x00\x00")

    # GetStdHandle(-11) -> rbx
    asm.emit(b"\xb9\xf5\xff\xff\xff")
    asm.call_iat(iat_rvas["GetStdHandle"])
    asm.emit(b"\x48\x89\xc3")

    # GetStdHandle(-12) -> [rsp+0x100] (0 if NULL, INVALID_HANDLE_VALUE, or == hStdOut)
    asm.emit(b"\xb9\xf4\xff\xff\xff")
    asm.call_iat(iat_rvas["GetStdHandle"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("stderr_zero")
    asm.emit(b"\x48\x83\xf8\xff")
    asm.jz_label("stderr_zero")
    asm.emit(b"\x48\x39\xd8")
    asm.jnz_label("stderr_save")
    asm.label("stderr_zero")
    asm.emit(b"\x31\xc0")
    asm.label("stderr_save")
    asm.emit(b"\x48\x89\x84\x24\x00\x01\x00\x00")

    def emit_write(str_key: str, flush: bool = False):
        rva, length = strings[str_key]
        asm.lea_rdx(rva)
        asm.emit(b"\x41\xb8" + struct.pack("<I", length))
        asm.emit(b"\x41\xb9\x01\x00\x00\x00" if flush else b"\x45\x31\xc9")
        asm.call_label("write_both_fn")

    emit_write("msg_step0_start", flush=True)
    # Default exit code 0 at [rsp+0xc4]
    asm.emit(b"\xc7\x84\x24\xc4\x00\x00\x00\x00\x00\x00\x00")

    # GetModuleHandleA(NULL) -> [rsp+0xf0]
    asm.emit(b"\x31\xc9")
    asm.call_iat(iat_rvas["GetModuleHandleA"])
    asm.emit(b"\x48\x89\x84\x24\xf0\x00\x00\x00")

    # Retry CreateWindowExA up to 3 times with Sleep(2000) if it returns NULL
    asm.emit(b"\xbe\x03\x00\x00\x00")  # mov esi, 3
    asm.label("hwnd_retry")
    # CreateWindowExA(0, "STATIC", wnd_title, 0x10CF0000, 64, 64, 256, 256, NULL, NULL, hInst, NULL)
    asm.emit(b"\x31\xc9")
    asm.lea_rdx(strings["wnd_class"][0])
    asm.lea_r8(strings["wnd_title"][0])
    asm.emit(b"\x41\xb9\x00\x00\xcf\x10")
    asm.emit(b"\x48\xc7\x44\x24\x20\x40\x00\x00\x00")  # x = 64
    asm.emit(b"\x48\xc7\x44\x24\x28\x40\x00\x00\x00")  # y = 64
    asm.emit(b"\x48\xc7\x44\x24\x30\x00\x01\x00\x00")  # width = 256
    asm.emit(b"\x48\xc7\x44\x24\x38\x00\x01\x00\x00")  # height = 256
    asm.emit(b"\x48\xc7\x44\x24\x40\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x48\x00\x00\x00\x00")
    asm.emit(b"\x48\x8b\x84\x24\xf0\x00\x00\x00\x48\x89\x44\x24\x50")
    asm.emit(b"\x48\xc7\x44\x24\x58\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["CreateWindowExA"])
    asm.emit(b"\x48\x85\xc0")
    asm.jnz_label("hwnd_ok")
    asm.call_iat(iat_rvas["GetLastError"])
    asm.emit(b"\x89\xc7")  # mov edi, eax
    asm.emit(b"\xff\xce")  # dec esi
    asm.jz_label("fail_step1")
    asm.emit(b"\xb9\xd0\x07\x00\x00")  # mov ecx, 2000
    asm.call_iat(iat_rvas["Sleep"])
    asm.jmp_label("hwnd_retry")
    asm.label("hwnd_ok")
    asm.emit(b"\x48\x89\xc5")  # mov rbp, rax (HWND)
    emit_write("msg_createwin_ok", flush=True)
    emit_write("msg_step1_hwnd", flush=True)

    # ShowWindow(hwnd, SW_SHOW=5)
    asm.emit(b"\x48\x89\xe9\xba\x05\x00\x00\x00")
    asm.call_iat(iat_rvas["ShowWindow"])

    # LoadLibraryA("d3d11.dll") -> save hD3D11 at [rsp+0xf8], then GetProcAddress("D3D11CreateDeviceAndSwapChain")
    asm.lea_rcx(strings["d3d11_dll"][0])
    asm.call_iat(iat_rvas["LoadLibraryA"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("fail_step2")
    asm.emit(b"\x48\x89\x84\x24\xf8\x00\x00\x00")
    emit_write("msg_d3d11_load_ok", flush=True)
    asm.emit(b"\x48\x8b\x8c\x24\xf8\x00\x00\x00")
    asm.lea_rdx(strings["d3d11_swapchain_fn"][0])
    asm.call_iat(iat_rvas["GetProcAddress"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("fail_step2")
    asm.emit(b"\x48\x89\xc7")  # mov rdi, rax
    emit_write("msg_step2_dll")

    # Zero DXGI_SWAP_CHAIN_DESC (72 bytes at [rsp+0x60..0xa7])
    asm.emit(b"\x31\xc0")
    for off in range(0x60, 0xA8, 8):
        asm.emit(b"\x48\x89\x84\x24" + struct.pack("<I", off))
    asm.emit(b"\xc7\x44\x24\x60\x00\x01\x00\x00")  # Width = 256
    asm.emit(b"\xc7\x44\x24\x64\x00\x01\x00\x00")  # Height = 256
    asm.emit(b"\xc7\x44\x24\x68\x3c\x00\x00\x00")  # RefreshRate.Numerator = 60
    asm.emit(b"\xc7\x44\x24\x6c\x01\x00\x00\x00")  # RefreshRate.Denominator = 1
    asm.emit(b"\xc7\x44\x24\x70\x1c\x00\x00\x00")  # Format = DXGI_FORMAT_R8G8B8A8_UNORM (28)
    asm.emit(b"\xc7\x44\x24\x7c\x01\x00\x00\x00")  # SampleDesc.Count = 1
    asm.emit(b"\xc7\x84\x24\x84\x00\x00\x00\x20\x00\x00\x00")  # BufferUsage = 0x20
    asm.emit(b"\xc7\x84\x24\x88\x00\x00\x00\x02\x00\x00\x00")  # BufferCount = 2
    asm.emit(b"\x48\x89\xac\x24\x90\x00\x00\x00")  # OutputWindow = rbp
    asm.emit(b"\xc7\x84\x24\x98\x00\x00\x00\x01\x00\x00\x00")  # Windowed = TRUE

    # Zero outputs [rsp+0xe8]=pSwapChain, [rsp+0xe0]=pDev, [rsp+0xd8]=pCtx, [rsp+0xd0]=pBB, [rsp+0xc8]=pRTV
    for off in (0xE8, 0xE0, 0xD8, 0xD0, 0xC8):
        asm.emit(b"\x48\x89\x84\x24" + struct.pack("<I", off))

    # D3D11CreateDeviceAndSwapChain(NULL, 1, NULL, 0, NULL, 0, 7, &sd, &sc, &dev, &fl, &ctx)
    emit_write("msg_swapchain_call", flush=True)
    asm.emit(b"\x31\xc9\xba\x01\x00\x00\x00\x45\x31\xc0\x45\x31\xc9")
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x28\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x30\x07\x00\x00\x00")
    asm.emit(b"\x48\x8d\x44\x24\x60\x48\x89\x44\x24\x38")
    asm.emit(b"\x48\x8d\x84\x24\xe8\x00\x00\x00\x48\x89\x44\x24\x40")
    asm.emit(b"\x48\x8d\x84\x24\xe0\x00\x00\x00\x48\x89\x44\x24\x48")
    asm.emit(b"\x48\x8d\x84\x24\xc0\x00\x00\x00\x48\x89\x44\x24\x50")
    asm.emit(b"\x48\x8d\x84\x24\xd8\x00\x00\x00\x48\x89\x44\x24\x58")
    asm.emit(b"\xff\xd7")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("swapchain_fallback")
    emit_write("msg_step3_ok", flush=True)
    emit_write("msg_swapchain_ok", flush=True)

    # pSwapChain->GetBuffer(0, &IID_ID3D11Texture2D, &pBB) (vtable +0x48)
    asm.emit(b"\x48\x8b\x8c\x24\xe8\x00\x00\x00\x31\xd2")
    asm.lea_r8(strings["iid_id3d11texture2d"][0])
    asm.emit(b"\x4c\x8d\x8c\x24\xd0\x00\x00\x00")
    asm.emit(b"\x48\x8b\x01\xff\x50\x48")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_step4")
    emit_write("msg_step4_ok")

    # pDevice->CreateRenderTargetView(pBB, NULL, &pRTV) (vtable +0x48)
    asm.emit(b"\x48\x8b\x8c\x24\xe0\x00\x00\x00")
    asm.emit(b"\x48\x8b\x94\x24\xd0\x00\x00\x00")
    asm.emit(b"\x45\x31\xc0")
    asm.emit(b"\x4c\x8d\x8c\x24\xc8\x00\x00\x00")
    asm.emit(b"\x48\x8b\x01\xff\x50\x48")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_step5")
    emit_write("msg_step5_ok")

    # Record start_ms = GetTickCount64() at [rsp+0xf8], then present 24 alternating frames
    asm.call_iat(iat_rvas["GetTickCount64"])
    asm.emit(b"\x48\x89\x84\x24\xf8\x00\x00\x00")

    asm.emit(b"\x31\xf6")  # xor esi, esi
    asm.label("present_loop")
    asm.lea_r8(strings["clear_color_a"][0])
    asm.emit(b"\xf7\xc6\x01\x00\x00\x00")  # test esi, 1
    asm.jz_label("do_clear")
    asm.lea_r8(strings["clear_color_b"][0])
    asm.label("do_clear")
    # pContext->ClearRenderTargetView(pRTV, color) (vtable +0x190)
    asm.emit(b"\x48\x8b\x8c\x24\xd8\x00\x00\x00")
    asm.emit(b"\x48\x8b\x94\x24\xc8\x00\x00\x00")
    asm.emit(b"\x48\x8b\x01\xff\x90\x90\x01\x00\x00")
    # pSwapChain->Present(0, 0) (vtable +0x40)
    asm.emit(b"\x48\x8b\x8c\x24\xe8\x00\x00\x00\x31\xd2\x45\x31\xc0")
    asm.emit(b"\x48\x8b\x01\xff\x50\x40")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_present")
    asm.emit(b"\x85\xf6")  # test esi, esi
    asm.jnz_label("skip_frame0_msg")
    emit_write("msg_present_frame0_ok", flush=True)
    asm.label("skip_frame0_msg")
    asm.emit(b"\xb9\x19\x00\x00\x00")  # mov ecx, 25
    asm.call_iat(iat_rvas["Sleep"])
    asm.emit(b"\xff\xc6\x83\xfe\x18")  # inc esi; cmp esi, 24
    asm.jnz_label("present_loop")

    emit_write("msg_present_ok", flush=True)

    # Compute elapsed_ms = max(1, GetTickCount64() - start_ms) and fps = 24000 / elapsed_ms
    asm.call_iat(iat_rvas["GetTickCount64"])
    asm.emit(b"\x48\x2b\x84\x24\xf8\x00\x00\x00")  # sub rax, [rsp+0xf8]
    asm.emit(b"\x48\x85\xc0\x75\x02\xff\xc0")      # test rax, rax; jnz +2; inc eax
    asm.emit(b"\x48\x89\xc1")                      # mov rcx, rax
    asm.emit(b"\xb8\xc0\x5d\x00\x00")              # mov eax, 24000
    asm.emit(b"\x31\xd2\x48\xf7\xf1")              # xor edx, edx; div rcx
    asm.emit(b"\x89\xc7")                          # mov edi, eax (save fps)
    emit_write("msg_fps_prefix")
    asm.emit(b"\x89\xf8")                          # mov eax, edi
    asm.emit(b"\x4c\x8d\x84\x24\xb7\x00\x00\x00")  # lea r8, [rsp+0xb7]
    asm.emit(b"\x41\xc6\x00\x0a")                  # mov byte ptr [r8], '\n'
    asm.emit(b"\x41\xb9\x0a\x00\x00\x00")          # mov r9d, 10
    asm.label("fps_digit_loop")
    asm.emit(b"\x31\xd2\x41\xf7\xf1")              # xor edx, edx; div r9d
    asm.emit(b"\x80\xc2\x30")                      # add dl, '0'
    asm.emit(b"\x49\xff\xc8")                      # dec r8
    asm.emit(b"\x41\x88\x10")                      # mov [r8], dl
    asm.emit(b"\x85\xc0")                          # test eax, eax
    asm.jnz_label("fps_digit_loop")
    asm.emit(b"\x4c\x8d\x8c\x24\xb8\x00\x00\x00")  # lea r9, [rsp+0xb8]
    asm.emit(b"\x4d\x29\xc1")                      # sub r9, r8
    asm.emit(b"\x4c\x89\xc2")                      # mov rdx, r8
    asm.emit(b"\x45\x89\xc8")                      # mov r8d, r9d
    asm.emit(b"\x41\xb9\x01\x00\x00\x00")          # mov r9d, 1 (flush)
    asm.call_label("write_both_fn")

    def emit_hex_flush(loop_label: str):
        asm.emit(b"\xb9\x08\x00\x00\x00")
        asm.emit(b"\x48\x8d\x94\x24\xaf\x00\x00\x00")  # lea rdx, [rsp+0xaf]
        asm.label(loop_label)
        asm.emit(b"\x89\xf8\x83\xe0\x0f\x3c\x0a\x72\x02\x04\x07\x04\x30\x88\x02\xc1\xef\x04\x48\xff\xca\xff\xc9")
        asm.jnz_label(loop_label)
        asm.emit(b"\xc6\x84\x24\xb0\x00\x00\x00\x0a")  # mov byte ptr [rsp+0xb0], '\n'
        asm.emit(b"\x48\x8d\x94\x24\xa8\x00\x00\x00")  # lea rdx, [rsp+0xa8]
        asm.emit(b"\x41\xb8\x09\x00\x00\x00")          # mov r8d, 9
        asm.emit(b"\x41\xb9\x01\x00\x00\x00")          # mov r9d, 1 (flush)
        asm.call_label("write_both_fn")

    # Also probe d3d9.dll:Direct3DCreate9(32) -> DXVK_D3D9_OK
    asm.label("probe_d3d9")
    asm.lea_rcx(strings["d3d9_dll"][0])
    asm.call_iat(iat_rvas["LoadLibraryA"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("probe_d3d9_done")
    asm.emit(b"\x48\x89\xc1")
    asm.lea_rdx(strings["d3d9_fn"][0])
    asm.call_iat(iat_rvas["GetProcAddress"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("probe_d3d9_done")
    asm.emit(b"\x48\x89\xc7")          # mov rdi, rax
    emit_write("msg_d3d9_call", flush=True)
    asm.emit(b"\xb9\x20\x00\x00\x00")  # mov ecx, 32
    asm.emit(b"\xff\xd7")              # call rdi
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("probe_d3d9_done")
    asm.emit(b"\x48\x89\xc7")          # mov rdi, rax
    emit_write("msg_d3d9_ok", flush=True)
    asm.emit(b"\x48\x89\xf9\x48\x8b\x01\xff\x50\x10")  # d3d9->Release()

    asm.label("probe_d3d9_done")
    asm.emit(b"\x83\xbc\x24\xc4\x00\x00\x00\x00")  # cmp dword ptr [rsp+0xc4], 0
    asm.jnz_label("present_exit_ok")
    asm.emit(b"\xb9\xd0\x07\x00\x00")  # mov ecx, 2000
    asm.call_iat(iat_rvas["Sleep"])

    asm.label("present_exit_ok")
    asm.emit(b"\x8b\x8c\x24\xc4\x00\x00\x00")  # mov ecx, [rsp+0xc4]
    asm.call_iat(iat_rvas["ExitProcess"])

    asm.label("swapchain_fallback")
    asm.emit(b"\x89\xc7")  # mov edi, eax
    asm.emit(b"\xc7\x84\x24\xc4\x00\x00\x00\x01\x00\x00\x00")  # exit code 1
    emit_write("msg_swapchain_err")
    emit_hex_flush("swapchain_hex_loop")
    asm.label("headless_d3d11_probe")
    # Fallback headless D3D11CreateDevice probe using saved hD3D11 at [rsp+0xf8]
    asm.emit(b"\x48\x8b\x8c\x24\xf8\x00\x00\x00")
    asm.lea_rdx(strings["d3d11_fn"][0])
    asm.call_iat(iat_rvas["GetProcAddress"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("probe_d3d9")
    asm.emit(b"\x48\x89\xc7")  # mov rdi, rax
    asm.emit(b"\x31\xc0")
    for off in (0xE0, 0xD8):
        asm.emit(b"\x48\x89\x84\x24" + struct.pack("<I", off))
    asm.emit(b"\xc7\x84\x24\xc0\x00\x00\x00\x00\x00\x00\x00")
    asm.emit(b"\x31\xc9\xba\x01\x00\x00\x00\x45\x31\xc0\x45\x31\xc9")
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x28\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x30\x07\x00\x00\x00")
    asm.emit(b"\x48\x8d\x84\x24\xe0\x00\x00\x00\x48\x89\x44\x24\x38")
    asm.emit(b"\x48\x8d\x84\x24\xc0\x00\x00\x00\x48\x89\x44\x24\x40")
    asm.emit(b"\x48\x8d\x84\x24\xd8\x00\x00\x00\x48\x89\x44\x24\x48")
    asm.emit(b"\xff\xd7")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("headless_err")
    emit_write("msg_headless_ok", flush=True)
    emit_write("msg_step3_ok", flush=True)
    asm.emit(b"\x48\x8b\x8c\x24\xd8\x00\x00\x00\x48\x85\xc9")
    asm.jz_label("headless_skip_ctx")
    asm.emit(b"\x48\x8b\x01\xff\x50\x10")
    asm.label("headless_skip_ctx")
    asm.emit(b"\x48\x8b\x8c\x24\xe0\x00\x00\x00\x48\x85\xc9")
    asm.jz_label("probe_d3d9")
    asm.emit(b"\x48\x8b\x01\xff\x50\x10")
    asm.jmp_label("probe_d3d9")

    asm.label("headless_err")
    asm.emit(b"\x89\xc7")
    emit_write("msg_headless_err")
    emit_hex_flush("headless_hex_loop")
    asm.jmp_label("probe_d3d9")

    asm.label("fail_step1")
    asm.emit(b"\xc7\x84\x24\xc4\x00\x00\x00\x01\x00\x00\x00")  # exit code 1
    emit_write("msg_createwin_err")
    emit_hex_flush("createwin_hex_loop")
    # Fall through to headless D3D11CreateDevice + Direct3DCreate9(32) probes
    asm.lea_rcx(strings["d3d11_dll"][0])
    asm.call_iat(iat_rvas["LoadLibraryA"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("probe_d3d9")
    asm.emit(b"\x48\x89\x84\x24\xf8\x00\x00\x00")
    asm.jmp_label("headless_d3d11_probe")

    asm.label("fail_step2")
    asm.call_iat(iat_rvas["GetLastError"])
    asm.emit(b"\x89\xc7")
    emit_write("msg_step2_err")
    asm.jmp_label("fail_hex_out")

    asm.label("fail_step3")
    asm.emit(b"\x89\xc7")
    emit_write("msg_step3_err")
    asm.jmp_label("fail_hex_out")

    asm.label("fail_step4")
    asm.emit(b"\x89\xc7")
    emit_write("msg_step4_err")
    asm.jmp_label("fail_hex_out")

    asm.label("fail_step5")
    asm.emit(b"\x89\xc7")
    emit_write("msg_step5_err")
    asm.jmp_label("fail_hex_out")

    asm.label("fail_present")
    asm.emit(b"\x89\xc7")
    emit_write("msg_present_err")

    asm.label("fail_hex_out")
    # Format edi (HRESULT / GetLastError) as 8 uppercase hex chars + '\n' at [rsp+0xa8..0xb0]
    emit_hex_flush("present_hex_loop")
    asm.emit(b"\xb9\x01\x00\x00\x00")
    asm.call_iat(iat_rvas["ExitProcess"])

    # write_both_fn(rdx=buf, r8d=len, r9d=flush): writes to hStdOut (rbx) and hStdErr ([rsp+0x150])
    asm.label("write_both_fn")
    asm.emit(b"\x48\x83\xec\x48")                  # sub rsp, 0x48
    asm.emit(b"\x48\x89\x54\x24\x38")              # mov [rsp+0x38], rdx
    asm.emit(b"\x44\x89\x44\x24\x40")              # mov [rsp+0x40], r8d
    asm.emit(b"\x44\x89\x4c\x24\x44")              # mov [rsp+0x44], r9d
    asm.emit(b"\x48\x89\xd9")                      # mov rcx, rbx
    asm.emit(b"\x4c\x8d\x4c\x24\x30")              # lea r9, [rsp+0x30]
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["WriteFile"])
    asm.emit(b"\x83\x7c\x24\x44\x00")              # cmp dword ptr [rsp+0x44], 0
    asm.jz_label("write_both_skip_flush_out")
    asm.emit(b"\x48\x89\xd9")                      # mov rcx, rbx
    asm.call_iat(iat_rvas["FlushFileBuffers"])
    asm.label("write_both_skip_flush_out")
    asm.emit(b"\x48\x8b\x8c\x24\x50\x01\x00\x00")  # mov rcx, [rsp+0x150]
    asm.emit(b"\x48\x85\xc9")                      # test rcx, rcx
    asm.jz_label("write_both_done")
    asm.emit(b"\x48\x8b\x54\x24\x38")              # mov rdx, [rsp+0x38]
    asm.emit(b"\x44\x8b\x44\x24\x40")              # mov r8d, [rsp+0x40]
    asm.emit(b"\x4c\x8d\x4c\x24\x30")              # lea r9, [rsp+0x30]
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["WriteFile"])
    asm.emit(b"\x83\x7c\x24\x44\x00")              # cmp dword ptr [rsp+0x44], 0
    asm.jz_label("write_both_done")
    asm.emit(b"\x48\x8b\x8c\x24\x50\x01\x00\x00")  # mov rcx, [rsp+0x150]
    asm.call_iat(iat_rvas["FlushFileBuffers"])
    asm.label("write_both_done")
    asm.emit(b"\x48\x83\xc4\x48")                  # add rsp, 0x48
    asm.emit(b"\xc3")                              # ret

    return asm.finalize()


def build_pe64(mode: str = "probe", subsystem: int = 3) -> bytes:
    rdata_raw, iat_rvas, strings, iat_rva, iat_size, idt_size = build_rdata(mode)
    text_raw = build_text_present(iat_rvas, strings) if mode == "d3d11-present" else build_text(iat_rvas, strings)

    headers_size = FILE_ALIGNMENT
    text_raw_aligned = align_up(len(text_raw), FILE_ALIGNMENT)
    rdata_raw_aligned = align_up(len(rdata_raw), FILE_ALIGNMENT)
    text_vsize = align_up(len(text_raw), SECTION_ALIGNMENT)
    rdata_vsize = align_up(len(rdata_raw), SECTION_ALIGNMENT)
    size_of_image = RDATA_RVA + rdata_vsize

    # DOS Header (64 bytes, e_lfanew = 0x40)
    dos_header = bytearray(64)
    struct.pack_into("<H", dos_header, 0, 0x5A4D)
    struct.pack_into("<I", dos_header, 0x3C, 0x40)

    # PE Signature + COFF Header (24 bytes)
    pe_sig = b"PE\x00\x00"
    coff = struct.pack(
        "<HHIIIHH",
        0x8664,  # Machine: AMD64
        2,       # NumberOfSections
        0,       # TimeDateStamp
        0,       # PointerToSymbolTable
        0,       # NumberOfSymbols
        240,     # SizeOfOptionalHeader (PE32+)
        0x0022,  # Characteristics: EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    )

    # Optional Header PE32+ (240 bytes)
    opt = bytearray(240)
    struct.pack_into(
        "<HBBIIIIIQIIHHHHHHIIIIHHQQQQII",
        opt,
        0,
        0x020B,         # Magic: PE32+
        14, 0,          # MajorLinkerVersion, MinorLinkerVersion
        text_raw_aligned,
        rdata_raw_aligned,
        0,              # SizeOfUninitializedData
        TEXT_RVA,       # AddressOfEntryPoint
        TEXT_RVA,       # BaseOfCode
        IMAGE_BASE,     # ImageBase
        SECTION_ALIGNMENT,
        FILE_ALIGNMENT,
        6, 0,           # OS version
        0, 0,           # Image version
        6, 0,           # Subsystem version
        0,              # Win32VersionValue
        size_of_image,
        headers_size,
        0,              # CheckSum
        subsystem,      # Subsystem: 3=WINDOWS_CUI, 2=WINDOWS_GUI
        0x8160,         # DllCharacteristics (NX | DYNAMIC_BASE | HIGH_ENTROPY_VA | TERMINAL_SERVER_AWARE)
        0x400000, 0x40000,
        0x100000, 0x1000,
        0,
        16,             # NumberOfRvaAndSizes
    )
    # DataDirectory[1] = Import Table
    struct.pack_into("<II", opt, 112 + 1 * 8, RDATA_RVA, idt_size)
    # DataDirectory[12] = IAT
    struct.pack_into("<II", opt, 112 + 12 * 8, iat_rva, iat_size)

    # Section Headers (2 * 40 = 80 bytes)
    text_ptr = headers_size
    rdata_ptr = text_ptr + text_raw_aligned
    sec_text = struct.pack(
        "<8sIIIIIIHHI",
        b".text\x00\x00\x00",
        len(text_raw),
        TEXT_RVA,
        text_raw_aligned,
        text_ptr,
        0, 0, 0, 0,
        0x60000020,  # CNT_CODE | MEM_EXECUTE | MEM_READ
    )
    sec_rdata = struct.pack(
        "<8sIIIIIIHHI",
        b".rdata\x00\x00",
        len(rdata_raw),
        RDATA_RVA,
        rdata_raw_aligned,
        rdata_ptr,
        0, 0, 0, 0,
        0xC0000040,  # CNT_INITIALIZED_DATA | MEM_READ | MEM_WRITE (IAT patching)
    )

    image = bytearray()
    image.extend(dos_header)
    image.extend(pe_sig)
    image.extend(coff)
    image.extend(opt)
    image.extend(sec_text)
    image.extend(sec_rdata)
    image.extend(b"\x00" * (headers_size - len(image)))
    image.extend(text_raw)
    image.extend(b"\x00" * (text_raw_aligned - len(text_raw)))
    image.extend(rdata_raw)
    image.extend(b"\x00" * (rdata_raw_aligned - len(rdata_raw)))
    return bytes(image)


def build_pe32_console(subsystem: int = 3) -> bytes:
    imports = ("GetStdHandle", "WriteFile", "ExitProcess")
    buf = bytearray()
    idt_size = 40
    buf.extend(b"\x00" * idt_size)
    while len(buf) % 16:
        buf.append(0)

    ilt_offset = len(buf)
    buf.extend(b"\x00" * ((len(imports) + 1) * 4))
    iat_offset = len(buf)
    buf.extend(b"\x00" * ((len(imports) + 1) * 4))
    iat_size = (len(imports) + 1) * 4

    dll_name_rva = RDATA_RVA + len(buf)
    buf.extend(b"KERNEL32.dll\x00")
    if len(buf) % 2:
        buf.append(0)

    struct.pack_into("<IIIII", buf, 0, RDATA_RVA + ilt_offset, 0, 0, dll_name_rva, RDATA_RVA + iat_offset)

    iat_rvas = {}
    for idx, name in enumerate(imports):
        if len(buf) % 2:
            buf.append(0)
        hn_rva = RDATA_RVA + len(buf)
        buf.extend(struct.pack("<H", 0))
        buf.extend(name.encode("ascii") + b"\x00")
        struct.pack_into("<I", buf, ilt_offset + idx * 4, hn_rva)
        struct.pack_into("<I", buf, iat_offset + idx * 4, hn_rva)
        iat_rvas[name] = RDATA_RVA + iat_offset + idx * 4

    msg = b"W41_PE32_WOW64_OK\n"
    msg_rva = RDATA_RVA + len(buf)
    buf.extend(msg)
    rdata_raw = bytes(buf)

    code = bytearray()
    code.extend(b"\x83\xec\x08")  # sub esp, 8
    code.extend(b"\x6a\xf5")      # push -11 (STD_OUTPUT_HANDLE)
    code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE_PE32 + iat_rvas["GetStdHandle"]))
    code.extend(b"\x8d\x0c\x24")  # lea ecx, [esp]
    code.extend(b"\x6a\x00")      # push 0 (lpOverlapped)
    code.extend(b"\x51")          # push ecx (&written)
    code.extend(b"\x6a" + struct.pack("<B", len(msg)))  # push len(msg)
    code.extend(b"\x68" + struct.pack("<I", IMAGE_BASE_PE32 + msg_rva))
    code.extend(b"\x50")          # push eax (hStdOut)
    code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE_PE32 + iat_rvas["WriteFile"]))
    code.extend(b"\x6a\x00")      # push 0
    code.extend(b"\xff\x15" + struct.pack("<I", IMAGE_BASE_PE32 + iat_rvas["ExitProcess"]))
    text_raw = bytes(code)

    headers_size = FILE_ALIGNMENT
    text_raw_aligned = align_up(len(text_raw), FILE_ALIGNMENT)
    rdata_raw_aligned = align_up(len(rdata_raw), FILE_ALIGNMENT)
    size_of_image = RDATA_RVA + align_up(len(rdata_raw), SECTION_ALIGNMENT)

    dos_header = bytearray(64)
    struct.pack_into("<H", dos_header, 0, 0x5A4D)
    struct.pack_into("<I", dos_header, 0x3C, 0x40)

    pe_sig = b"PE\x00\x00"
    coff = struct.pack("<HHIIIHH", 0x014C, 2, 0, 0, 0, 224, 0x0102)

    opt = bytearray(224)
    struct.pack_into(
        "<HBBIIIIIIIIIHHHHHHIIIIHHIIIIII",
        opt,
        0,
        0x010B,             # Magic: PE32
        14, 0,
        text_raw_aligned,
        rdata_raw_aligned,
        0,
        TEXT_RVA,
        TEXT_RVA,
        RDATA_RVA,          # BaseOfData
        IMAGE_BASE_PE32,
        SECTION_ALIGNMENT,
        FILE_ALIGNMENT,
        6, 0, 0, 0, 6, 0,
        0,
        size_of_image,
        headers_size,
        0,
        subsystem,          # Subsystem: 3=WINDOWS_CUI, 2=WINDOWS_GUI
        0,                  # DllCharacteristics (fixed base)
        0x100000, 0x1000,
        0x100000, 0x1000,
        0,
        16,
    )
    struct.pack_into("<II", opt, 96 + 1 * 8, RDATA_RVA, idt_size)
    struct.pack_into("<II", opt, 96 + 12 * 8, RDATA_RVA + iat_offset, iat_size)

    text_ptr = headers_size
    rdata_ptr = text_ptr + text_raw_aligned
    sec_text = struct.pack("<8sIIIIIIHHI", b".text\x00\x00\x00", len(text_raw), TEXT_RVA, text_raw_aligned, text_ptr, 0, 0, 0, 0, 0x60000020)
    sec_rdata = struct.pack("<8sIIIIIIHHI", b".rdata\x00\x00", len(rdata_raw), RDATA_RVA, rdata_raw_aligned, rdata_ptr, 0, 0, 0, 0, 0xC0000040)

    image = bytearray()
    image.extend(dos_header)
    image.extend(pe_sig)
    image.extend(coff)
    image.extend(opt)
    image.extend(sec_text)
    image.extend(sec_rdata)
    image.extend(b"\x00" * (headers_size - len(image)))
    image.extend(text_raw)
    image.extend(b"\x00" * (text_raw_aligned - len(text_raw)))
    image.extend(rdata_raw)
    image.extend(b"\x00" * (rdata_raw_aligned - len(rdata_raw)))
    return bytes(image)


def validate_pe_image(pe_bytes: bytes, expected_machine: int, expected_subsystem: int) -> None:
    if len(pe_bytes) < 0x100 or struct.unpack_from("<H", pe_bytes, 0)[0] != 0x5A4D:
        raise ValueError("invalid DOS MZ header")
    pe_off = struct.unpack_from("<I", pe_bytes, 0x3C)[0]
    if pe_off + 24 > len(pe_bytes) or pe_bytes[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError("invalid PE signature")
    machine, num_sections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", pe_bytes, pe_off + 4)
    if machine != expected_machine or num_sections != 2:
        raise ValueError(f"unexpected COFF header: machine={hex(machine)} sections={num_sections}")
    opt_off = pe_off + 24
    if opt_off + opt_size > len(pe_bytes):
        raise ValueError("optional header exceeds image")
    magic = struct.unpack_from("<H", pe_bytes, opt_off)[0]
    size_of_image = struct.unpack_from("<I", pe_bytes, opt_off + 56)[0]
    subsystem = struct.unpack_from("<H", pe_bytes, opt_off + 68)[0]
    if subsystem != expected_subsystem:
        raise ValueError(f"unexpected subsystem: {subsystem}")
    if magic == 0x020B:
        stack_reserve, stack_commit = struct.unpack_from("<QQ", pe_bytes, opt_off + 72)
        if stack_reserve < 0x400000 or stack_commit < 0x40000:
            raise ValueError(f"PE32+ stack too small: reserve={hex(stack_reserve)} commit={hex(stack_commit)}")
    elif magic != 0x010B:
        raise ValueError(f"unexpected optional header magic: {hex(magic)}")
    sec_off = opt_off + opt_size
    for i in range(num_sections):
        _, vsize, vaddr, raw_sz, raw_ptr = struct.unpack_from("<8sIIII", pe_bytes, sec_off + i * 40)
        if raw_ptr + raw_sz > len(pe_bytes) or vaddr + vsize > size_of_image:
            raise ValueError(f"section {i} out of image bounds")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="Output Win64 PE32+ executable path.")
    parser.add_argument("--mode", choices=("probe", "d3d11-present", "pe32-console"), default="probe", help="Generator mode (default: probe).")
    parser.add_argument("--subsystem", choices=("cui", "gui"), default="cui", help="PE subsystem: cui (3, default) or gui (2).")
    parser.add_argument("--manifest-out", type=Path, help="Optional JSON manifest output path.")
    parser.add_argument("--dry-run", action="store_true", help="Build in memory and emit manifest without writing output exe.")
    args = parser.parse_args()
    if not str(args.output).strip():
        parser.error("--output must be non-empty")
    if args.manifest_out is not None and not str(args.manifest_out).strip():
        parser.error("--manifest-out must be non-empty when provided")

    out_path = args.output.resolve()
    if not args.dry_run and out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    m_path = args.manifest_out.resolve() if args.manifest_out is not None else None
    if m_path is not None:
        if m_path.exists() and m_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {m_path}")
        if not args.dry_run and m_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {m_path}")

    subsystem_id = 2 if args.subsystem == "gui" else 3
    subsystem_name = "WINDOWS_GUI" if args.subsystem == "gui" else "WINDOWS_CUI"
    expected_machine = 0x014C if args.mode == "pe32-console" else 0x8664
    pe_bytes = build_pe32_console(subsystem=subsystem_id) if args.mode == "pe32-console" else build_pe64(mode=args.mode, subsystem=subsystem_id)
    validate_pe_image(pe_bytes, expected_machine, subsystem_id)
    if not args.dry_run:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(pe_bytes)

    if args.mode == "d3d11-present":
        machine = "AMD64"
        imports = list(KERNEL32_IMPORTS) + list(USER32_IMPORTS)
        probes = ["user32.dll:CreateWindowExA", "d3d11.dll:D3D11CreateDeviceAndSwapChain", "IDXGISwapChain::Present"]
    elif args.mode == "pe32-console":
        machine = "I386"
        imports = ["GetStdHandle", "WriteFile", "ExitProcess"]
        probes = ["kernel32.dll:WriteFile", "kernel32.dll:ExitProcess"]
    else:
        machine = "AMD64"
        imports = list(KERNEL32_IMPORTS[:5])
        probes = ["d3d11.dll:D3D11CreateDevice", "d3d9.dll:Direct3DCreate9"]

    manifest = {
        "schemaVersion": 1,
        "mode": args.mode,
        "format": "PE32" if args.mode == "pe32-console" else "PE32+",
        "dryRun": args.dry_run,
        "output": str(args.output.resolve()),
        "sizeBytes": len(pe_bytes),
        "sha256": hashlib.sha256(pe_bytes).hexdigest(),
        "machine": machine,
        "subsystem": subsystem_name,
        "imports": imports,
        "probes": probes,
        "createdAt": datetime.now(timezone.utc).isoformat(),
    }
    if m_path is not None:
        m_path.parent.mkdir(parents=True, exist_ok=True)
        m_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(manifest))


if __name__ == "__main__":
    main()
