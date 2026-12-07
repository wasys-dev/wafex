#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Build a standalone Win64 PE32+ D3D9 screen-space triangle executable.

Strictly L3 guest binary generator with zero Wine source code or headers.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import tempfile


IMAGE_BASE = 0x140000000
SECTION_ALIGNMENT = 0x1000
FILE_ALIGNMENT = 0x200
TEXT_RVA = 0x1000
RDATA_RVA = 0x2000
VERTEX_STRIDE = struct.calcsize("<4fI")
VERTEX_BYTES = VERTEX_STRIDE * 3

KERNEL32_IMPORTS = (
    "GetStdHandle",
    "WriteFile",
    "FlushFileBuffers",
    "ExitProcess",
    "TerminateProcess",
    "GetModuleHandleA",
    "GetLastError",
    "Sleep",
)

USER32_IMPORTS = (
    "CreateWindowExA",
    "ShowWindow",
    "DestroyWindow",
)

D3D9_IMPORTS = (
    "Direct3DCreate9",
)


def align_up(value: int, align: int) -> int:
    return (value + align - 1) & ~(align - 1)


def build_rdata():
    buf = bytearray()
    dll_specs = (
        ("KERNEL32.dll", KERNEL32_IMPORTS),
        ("USER32.dll", USER32_IMPORTS),
        ("d3d9.dll", D3D9_IMPORTS),
    )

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

    strings = {}
    entries = (
        ("wnd_class", b"STATIC\x00"),
        ("wnd_title", b"FEX D3D9 Triangle\x00"),
        ("msg_createwin_ok", b"DX9_CREATEWIN_OK\n"),
        ("msg_createwin_fail", b"DX9_CREATEWIN_FAIL\n"),
        ("msg_create9_ok", b"DX9_CREATE9_OK\n"),
        ("msg_create9_fail", b"DX9_CREATE9_FAIL\n"),
        ("msg_device_ok", b"DX9_DEVICE_OK\n"),
        ("msg_device_fail", b"DX9_DEVICE_FAIL\n"),
        ("msg_clear_fail", b"DX9_CLEAR_FAIL\n"),
        ("msg_beginscene_fail", b"DX9_BEGINSCENE_FAIL\n"),
        ("msg_setfvf_fail", b"DX9_SETFVF_FAIL\n"),
        ("msg_draw_fail", b"DX9_DRAW_FAIL\n"),
        ("msg_endscene_fail", b"DX9_ENDSCENE_FAIL\n"),
        ("msg_present_fail", b"DX9_PRESENT_FAIL\n"),
        ("msg_frame0_ok", b"DX9_FRAME0_OK\n"),
        ("msg_frames_ok", b"DX9_FRAMES_OK\n"),
    )
    for key, text in entries:
        strings[key] = (RDATA_RVA + len(buf), len(text))
        buf.extend(text)

    while len(buf) % 16:
        buf.append(0)
    # 3 screen-space vertices (D3DFVF_XYZRHW | D3DFVF_DIFFUSE = 0x44, stride 20):
    # (128,40) red, (216,216) green, (40,216) blue
    strings["triangle_verts"] = (RDATA_RVA + len(buf), VERTEX_BYTES)
    buf.extend(struct.pack("<4fI", 128.0, 40.0, 0.0, 1.0, 0xFFFF0000))
    buf.extend(struct.pack("<4fI", 216.0, 216.0, 0.0, 1.0, 0xFF00FF00))
    buf.extend(struct.pack("<4fI", 40.0, 216.0, 0.0, 1.0, 0xFF0000FF))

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

    def lea_rdx(self, target_rva: int):
        self.emit(b"\x48\x8d\x15")
        self._emit_rip_rel32(target_rva)

    def lea_r8(self, target_rva: int):
        self.emit(b"\x4c\x8d\x05")
        self._emit_rip_rel32(target_rva)

    def lea_r9(self, target_rva: int):
        self.emit(b"\x4c\x8d\x0d")
        self._emit_rip_rel32(target_rva)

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
        for pos, name in self.fixups:
            next_rva = self.base_rva + pos + 4
            struct.pack_into("<i", self.code, pos, self.labels[name] - next_rva)
        return bytes(self.code)


def build_text(iat_rvas, strings, no_draw: bool = False, hold_ms: int = 0) -> bytes:
    asm = X64Builder(TEXT_RVA)
    # Prologue: push rbx, rsi, rdi, rbp, r12, r13; sub rsp, 0x108 (16-byte aligned)
    asm.emit(b"\x53\x56\x57\x55\x41\x54\x41\x55\x48\x81\xec\x08\x01\x00\x00")

    # rbx = GetStdHandle(-11)
    asm.emit(b"\xb9\xf5\xff\xff\xff")
    asm.call_iat(iat_rvas["GetStdHandle"])
    asm.emit(b"\x48\x89\xc3")

    # [rsp+0xc8] = GetStdHandle(-12) (0 if NULL, -1, or == rbx)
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
    asm.emit(b"\x48\x89\x84\x24\xc8\x00\x00\x00")

    def emit_write(str_key: str, flush: bool = True):
        rva, length = strings[str_key]
        asm.lea_rdx(rva)
        asm.emit(b"\x41\xb8" + struct.pack("<I", length))
        asm.emit(b"\x41\xb9\x01\x00\x00\x00" if flush else b"\x45\x31\xc9")
        asm.call_label("write_both_fn")

    # [rsp+0xc0] = GetModuleHandleA(NULL)
    asm.emit(b"\x31\xc9")
    asm.call_iat(iat_rvas["GetModuleHandleA"])
    asm.emit(b"\x48\x89\x84\x24\xc0\x00\x00\x00")

    # Create 256x256 window (retry up to 3 times with Sleep(500))
    asm.emit(b"\xbe\x03\x00\x00\x00")
    asm.label("hwnd_retry")
    asm.emit(b"\x31\xc9")
    asm.lea_rdx(strings["wnd_class"][0])
    asm.lea_r8(strings["wnd_title"][0])
    asm.emit(b"\x41\xb9\x00\x00\x00\x90")  # WS_POPUP | WS_VISIBLE
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")  # x = 0
    asm.emit(b"\x48\xc7\x44\x24\x28\x00\x00\x00\x00")  # y = 0
    asm.emit(b"\x48\xc7\x44\x24\x30\x00\x01\x00\x00")  # w = 256
    asm.emit(b"\x48\xc7\x44\x24\x38\x00\x01\x00\x00")  # h = 256
    asm.emit(b"\x48\xc7\x44\x24\x40\x00\x00\x00\x00")
    asm.emit(b"\x48\xc7\x44\x24\x48\x00\x00\x00\x00")
    asm.emit(b"\x48\x8b\x84\x24\xc0\x00\x00\x00\x48\x89\x44\x24\x50")
    asm.emit(b"\x48\xc7\x44\x24\x58\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["CreateWindowExA"])
    asm.emit(b"\x48\x85\xc0")
    asm.jnz_label("hwnd_ok")
    asm.emit(b"\xff\xce")
    asm.jz_label("fail_createwin")
    asm.emit(b"\xb9\xf4\x01\x00\x00")  # Sleep(500)
    asm.call_iat(iat_rvas["Sleep"])
    asm.jmp_label("hwnd_retry")

    asm.label("hwnd_ok")
    asm.emit(b"\x48\x89\xc5")  # rbp = HWND
    emit_write("msg_createwin_ok")
    asm.emit(b"\x48\x89\xe9\xba\x05\x00\x00\x00")  # ShowWindow(hwnd, 5)
    asm.call_iat(iat_rvas["ShowWindow"])

    # Direct3DCreate9(32) -> r12
    asm.emit(b"\xb9\x20\x00\x00\x00")
    asm.call_iat(iat_rvas["Direct3DCreate9"])
    asm.emit(b"\x48\x85\xc0")
    asm.jz_label("fail_create9")
    asm.emit(b"\x49\x89\xc4")  # mov r12, rax
    emit_write("msg_create9_ok")

    # Zero D3DPRESENT_PARAMETERS (64 bytes at [rsp+0x60..0x9f]) using 32-bit disp
    asm.emit(b"\x31\xc0")
    for off in range(0x60, 0xA0, 8):
        asm.emit(b"\x48\x89\x84\x24" + struct.pack("<I", off))
    asm.emit(b"\xc7\x44\x24\x60\x00\x01\x00\x00")  # BackBufferWidth = 256
    asm.emit(b"\xc7\x44\x24\x64\x00\x01\x00\x00")  # BackBufferHeight = 256
    asm.emit(b"\xc7\x44\x24\x68\x15\x00\x00\x00")  # BackBufferFormat = D3DFMT_A8R8G8B8 (21)
    asm.emit(b"\xc7\x44\x24\x6c\x01\x00\x00\x00")  # BackBufferCount = 1
    asm.emit(b"\xc7\x44\x24\x78\x01\x00\x00\x00")  # SwapEffect = D3DSWAPEFFECT_DISCARD (1)
    asm.emit(b"\x48\x89\xac\x24\x80\x00\x00\x00")  # hDeviceWindow = rbp
    asm.emit(b"\xc7\x84\x24\x88\x00\x00\x00\x01\x00\x00\x00")  # Windowed = TRUE

    # Zero [rsp+0xb0] = pDevice
    asm.emit(b"\x48\x89\x84\x24\xb0\x00\x00\x00")

    # Try IDirect3D9::CreateDevice (slot 16 = 0x80) with D3DCREATE_HARDWARE_VERTEXPROCESSING (0x40)
    asm.emit(b"\x4c\x89\xe1")                          # mov rcx, r12
    asm.emit(b"\x31\xd2")                              # xor edx, edx (Adapter=0)
    asm.emit(b"\x41\xb8\x01\x00\x00\x00")              # mov r8d, 1 (D3DDEVTYPE_HAL)
    asm.emit(b"\x49\x89\xe9")                          # mov r9, rbp (hFocusWindow)
    asm.emit(b"\x48\xc7\x44\x24\x20\x40\x00\x00\x00")  # BehaviorFlags = 0x40
    asm.emit(b"\x48\x8d\x44\x24\x60\x48\x89\x44\x24\x28")  # &pp
    asm.emit(b"\x48\x8d\x84\x24\xb0\x00\x00\x00\x48\x89\x44\x24\x30")  # &pDevice
    asm.emit(b"\x49\x8b\x04\x24")                      # mov rax, [r12]
    asm.emit(b"\xff\x90\x80\x00\x00\x00")              # call [rax+0x80]
    asm.emit(b"\x85\xc0")
    asm.jz_label("device_ok")

    # Fallback: D3DCREATE_SOFTWARE_VERTEXPROCESSING (0x20)
    asm.emit(b"\x4c\x89\xe1")
    asm.emit(b"\x31\xd2")
    asm.emit(b"\x41\xb8\x01\x00\x00\x00")
    asm.emit(b"\x49\x89\xe9")
    asm.emit(b"\x48\xc7\x44\x24\x20\x20\x00\x00\x00")  # BehaviorFlags = 0x20
    asm.emit(b"\x48\x8d\x44\x24\x60\x48\x89\x44\x24\x28")
    asm.emit(b"\x48\x8d\x84\x24\xb0\x00\x00\x00\x48\x89\x44\x24\x30")
    asm.emit(b"\x49\x8b\x04\x24")
    asm.emit(b"\xff\x90\x80\x00\x00\x00")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_device")

    asm.label("device_ok")
    asm.emit(b"\x4c\x8b\xac\x24\xb0\x00\x00\x00")      # mov r13, [rsp+0xb0] (pDevice)
    emit_write("msg_device_ok")

    # Render 12 frames (rsi = 0..11)
    asm.emit(b"\x31\xf6")  # xor esi, esi
    asm.label("frame_loop")

    # Clear(0, NULL, D3DCLEAR_TARGET=1, 0xFF102040, 1.0f, 0) -> slot 43 = 0x158
    asm.emit(b"\x4c\x89\xe9")                          # mov rcx, r13
    asm.emit(b"\x31\xd2")                              # Count = 0
    asm.emit(b"\x45\x31\xc0")                          # pRects = NULL
    asm.emit(b"\x41\xb9\x01\x00\x00\x00")              # Flags = D3DCLEAR_TARGET (1)
    asm.emit(b"\x48\xc7\x44\x24\x20\x40\x20\x10\xff")  # Color = 0xFF102040 (sign-ext ok in low 32)
    asm.emit(b"\x48\xc7\x44\x24\x28\x00\x00\x80\x3f")  # Z = 1.0f
    asm.emit(b"\x48\xc7\x44\x24\x30\x00\x00\x00\x00")  # Stencil = 0
    asm.emit(b"\x49\x8b\x45\x00")                      # mov rax, [r13]
    asm.emit(b"\xff\x90\x58\x01\x00\x00")              # call [rax+0x158]
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_clear")

    # BeginScene() -> slot 41 = 0x148
    asm.emit(b"\x4c\x89\xe9\x49\x8b\x45\x00\xff\x90\x48\x01\x00\x00")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_beginscene")

    if not no_draw:
        # SetFVF(0x44) -> slot 89 = 0x2c8
        asm.emit(b"\x4c\x89\xe9\xba\x44\x00\x00\x00\x49\x8b\x45\x00\xff\x90\xc8\x02\x00\x00")
        asm.emit(b"\x85\xc0")
        asm.jnz_label("fail_setfvf")

        # DrawPrimitiveUP(D3DPT_TRIANGLELIST=4, 1, verts, VERTEX_STRIDE=20) -> slot 83 = 0x298
        asm.emit(b"\x4c\x89\xe9")                          # rcx = pDevice
        asm.emit(b"\xba\x04\x00\x00\x00")                  # edx = 4
        asm.emit(b"\x41\xb8\x01\x00\x00\x00")              # r8d = 1
        asm.lea_r9(strings["triangle_verts"][0])           # r9 = &verts
        asm.emit(b"\x48\xc7\x44\x24\x20" + struct.pack("<I", VERTEX_STRIDE))
        asm.emit(b"\x49\x8b\x45\x00\xff\x90\x98\x02\x00\x00")
        asm.emit(b"\x85\xc0")
        asm.jnz_label("fail_draw")

    # EndScene() -> slot 42 = 0x150
    asm.emit(b"\x4c\x89\xe9\x49\x8b\x45\x00\xff\x90\x50\x01\x00\x00")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_endscene")

    # Present(NULL, NULL, NULL, NULL) -> slot 17 = 0x88
    asm.emit(b"\x4c\x89\xe9\x31\xd2\x45\x31\xc0\x45\x31\xc9")
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.emit(b"\x49\x8b\x45\x00\xff\x90\x88\x00\x00\x00")
    asm.emit(b"\x85\xc0")
    asm.jnz_label("fail_present")

    asm.emit(b"\x85\xf6")  # test esi, esi
    asm.jnz_label("skip_frame0_msg")
    emit_write("msg_frame0_ok")
    asm.label("skip_frame0_msg")

    asm.emit(b"\xff\xc6")  # inc esi
    asm.emit(b"\x83\xfe\x0c")  # cmp esi, 12
    asm.jnz_label("frame_loop")

    emit_write("msg_frames_ok")
    if hold_ms > 0:
        asm.emit(b"\xb9" + struct.pack("<I", hold_ms))
        asm.call_iat(iat_rvas["Sleep"])
    # TerminateProcess(GetCurrentProcess() = -1, 0) exits cleanly with status 0 without
    # triggering Wine LdrShutdownProcess loader-lock hangs or DXVK worker-thread unwind SIGSEGV.
    asm.emit(b"\x48\xc7\xc1\xff\xff\xff\xff\x31\xd2")
    asm.call_iat(iat_rvas["TerminateProcess"])
    asm.emit(b"\x31\xc9")  # ExitProcess(0) fallback
    asm.call_iat(iat_rvas["ExitProcess"])

    for label_name, msg_key, exit_code in (
        ("fail_createwin", "msg_createwin_fail", 1),
        ("fail_create9", "msg_create9_fail", 2),
        ("fail_device", "msg_device_fail", 3),
        ("fail_clear", "msg_clear_fail", 4),
        ("fail_beginscene", "msg_beginscene_fail", 5),
        ("fail_setfvf", "msg_setfvf_fail", 6),
        ("fail_draw", "msg_draw_fail", 7),
        ("fail_endscene", "msg_endscene_fail", 8),
        ("fail_present", "msg_present_fail", 9),
    ):
        asm.label(label_name)
        emit_write(msg_key)
        asm.emit(b"\xb9" + struct.pack("<I", exit_code))
        asm.call_iat(iat_rvas["ExitProcess"])

    # write_both_fn(rdx=buf, r8d=len, r9d=flush): writes to hStdOut (rbx) and hStdErr ([rsp+0x110])
    # Wait: caller pushed nothing extra; call_label pushed 8 bytes ret addr, plus sub rsp, 0x48 = 0x50
    # So hStdErr at [rsp+0xc8] in caller is at [rsp+0xc8+0x50] = [rsp+0x118] here!
    asm.label("write_both_fn")
    asm.emit(b"\x48\x83\xec\x48")                  # sub rsp, 0x48
    asm.emit(b"\x48\x89\x54\x24\x38")              # [rsp+0x38] = buf
    asm.emit(b"\x44\x89\x44\x24\x40")              # [rsp+0x40] = len
    asm.emit(b"\x44\x89\x4c\x24\x44")              # [rsp+0x44] = flush
    asm.emit(b"\x48\x89\xd9")                      # rcx = rbx (hStdOut)
    asm.emit(b"\x4c\x8d\x4c\x24\x30")              # r9 = &written
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["WriteFile"])
    asm.emit(b"\x83\x7c\x24\x44\x00")
    asm.jz_label("write_both_skip_flush_out")
    asm.emit(b"\x48\x89\xd9")
    asm.call_iat(iat_rvas["FlushFileBuffers"])
    asm.label("write_both_skip_flush_out")
    asm.emit(b"\x48\x8b\x8c\x24\x18\x01\x00\x00")  # [rsp+0x118] = hStdErr
    asm.emit(b"\x48\x85\xc9")
    asm.jz_label("write_both_done")
    asm.emit(b"\x48\x8b\x54\x24\x38")
    asm.emit(b"\x44\x8b\x44\x24\x40")
    asm.emit(b"\x4c\x8d\x4c\x24\x30")
    asm.emit(b"\x48\xc7\x44\x24\x20\x00\x00\x00\x00")
    asm.call_iat(iat_rvas["WriteFile"])
    asm.emit(b"\x83\x7c\x24\x44\x00")
    asm.jz_label("write_both_done")
    asm.emit(b"\x48\x8b\x8c\x24\x18\x01\x00\x00")
    asm.call_iat(iat_rvas["FlushFileBuffers"])
    asm.label("write_both_done")
    asm.emit(b"\x48\x83\xc4\x48")
    asm.emit(b"\xc3")

    return asm.finalize()


def build_pe64(subsystem: int = 3, no_draw: bool = False, hold_ms: int = 0) -> bytes:
    rdata_raw, iat_rvas, strings, iat_rva, iat_size, idt_size = build_rdata()
    text_raw = build_text(iat_rvas, strings, no_draw=no_draw, hold_ms=hold_ms)

    headers_size = FILE_ALIGNMENT
    text_raw_aligned = align_up(len(text_raw), FILE_ALIGNMENT)
    rdata_raw_aligned = align_up(len(rdata_raw), FILE_ALIGNMENT)
    text_vsize = align_up(len(text_raw), SECTION_ALIGNMENT)
    rdata_vsize = align_up(len(rdata_raw), SECTION_ALIGNMENT)
    size_of_image = RDATA_RVA + rdata_vsize

    dos_header = bytearray(64)
    struct.pack_into("<H", dos_header, 0, 0x5A4D)
    struct.pack_into("<I", dos_header, 0x3C, 0x40)

    pe_sig = b"PE\x00\x00"
    coff = struct.pack("<HHIIIHH", 0x8664, 2, 0, 0, 0, 240, 0x0022)

    opt = bytearray(240)
    struct.pack_into(
        "<HBBIIIIIQIIHHHHHHIIIIHHQQQQII",
        opt,
        0,
        0x020B,
        14,
        0,
        text_raw_aligned,
        rdata_raw_aligned,
        0,
        TEXT_RVA,
        TEXT_RVA,
        IMAGE_BASE,
        SECTION_ALIGNMENT,
        FILE_ALIGNMENT,
        6,
        0,
        0,
        0,
        6,
        0,
        0,
        size_of_image,
        headers_size,
        0,
        subsystem,
        0x8160,
        0x400000,
        0x40000,
        0x100000,
        0x1000,
        0,
        16,
    )
    struct.pack_into("<II", opt, 112 + 1 * 8, RDATA_RVA, idt_size)
    struct.pack_into("<II", opt, 112 + 12 * 8, iat_rva, iat_size)

    text_ptr = headers_size
    rdata_ptr = text_ptr + text_raw_aligned
    sec_text = struct.pack(
        "<8sIIIIIIHHI",
        b".text\x00\x00\x00",
        text_vsize,
        TEXT_RVA,
        text_raw_aligned,
        text_ptr,
        0,
        0,
        0,
        0,
        0x60000020,
    )
    sec_rdata = struct.pack(
        "<8sIIIIIIHHI",
        b".rdata\x00\x00",
        rdata_vsize,
        RDATA_RVA,
        rdata_raw_aligned,
        rdata_ptr,
        0,
        0,
        0,
        0,
        0x40000040,
    )

    image = bytearray(headers_size + text_raw_aligned + rdata_raw_aligned)
    cursor = 0
    for part in (dos_header, pe_sig, coff, opt, sec_text, sec_rdata):
        image[cursor : cursor + len(part)] = part
        cursor += len(part)
    image[text_ptr : text_ptr + len(text_raw)] = text_raw
    image[rdata_ptr : rdata_ptr + len(rdata_raw)] = rdata_raw
    return bytes(image)


def verify_pe64_header(data: bytes, expected_subsystem: int | None = None) -> None:
    """Validate that generated bytes form a Win64 AMD64 PE32+ (0x8664 / 0x020b) image."""
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise RuntimeError("Generated executable is missing MZ DOS header")
    e_lfanew = int.from_bytes(data[0x3C:0x40], "little")
    min_pe_end = e_lfanew + (94 if expected_subsystem is not None else 26)
    if e_lfanew < 0x40 or min_pe_end > len(data):
        raise RuntimeError(f"Generated executable has invalid e_lfanew offset: {e_lfanew}")
    if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise RuntimeError("Generated executable is missing PE signature")
    machine = int.from_bytes(data[e_lfanew + 4 : e_lfanew + 6], "little")
    if machine != 0x8664:
        raise RuntimeError(f"Expected PE32+ AMD64 machine 0x8664, got 0x{machine:04x}")
    opt_magic = int.from_bytes(data[e_lfanew + 24 : e_lfanew + 26], "little")
    if opt_magic != 0x020B:
        raise RuntimeError(f"Expected PE32+ optional magic 0x020b, got 0x{opt_magic:04x}")
    if expected_subsystem is not None:
        subsystem = int.from_bytes(data[e_lfanew + 24 + 68 : e_lfanew + 24 + 70], "little")
        if subsystem != expected_subsystem:
            raise RuntimeError(f"Expected PE32+ subsystem {expected_subsystem}, got {subsystem}")


def _write_bytes_atomic(dest: Path, data: bytes, prefix: str) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=prefix, dir=dest.parent)
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data)
        os.replace(tmp_path, dest)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def main():
    parser = argparse.ArgumentParser(description="Build standalone Win64 PE32+ D3D9 triangle executable.")
    parser.add_argument("--output", type=Path, required=True, help="Output Win64 PE32+ executable path.")
    parser.add_argument("--subsystem", choices=("cui", "gui"), default="cui", help="PE subsystem: cui (3) or gui (2).")
    parser.add_argument("--manifest-out", type=Path, help="Optional JSON manifest output path.")
    parser.add_argument("--dry-run", action="store_true", help="Build in memory without writing output exe.")
    parser.add_argument("--no-draw", action="store_true", help="Skip DrawPrimitiveUP while keeping Clear/BeginScene/EndScene/Present.")
    parser.add_argument("--hold-ms", type=int, default=0, help="Sleep N milliseconds before ExitProcess(0).")
    args = parser.parse_args()
    if not str(args.output).strip():
        parser.error("--output must be non-empty")
    if args.manifest_out is not None and not str(args.manifest_out).strip():
        parser.error("--manifest-out must be non-empty when provided")
    if args.hold_ms < 0 or args.hold_ms > 0xFFFFFFFF:
        parser.error("--hold-ms must be between 0 and 4294967295")

    out_path = args.output.resolve()
    if out_path.exists() and out_path.is_dir():
        parser.error(f"--output must not be a directory: {out_path}")
    manifest_path = args.manifest_out.resolve() if args.manifest_out else None
    if manifest_path is not None:
        if manifest_path.exists() and manifest_path.is_dir():
            parser.error(f"--manifest-out must not be a directory: {manifest_path}")
        if manifest_path == out_path:
            parser.error(f"--manifest-out must differ from --output: {manifest_path}")

    sub_id = 2 if args.subsystem == "gui" else 3
    pe = build_pe64(subsystem=sub_id, no_draw=args.no_draw, hold_ms=args.hold_ms)
    verify_pe64_header(pe, expected_subsystem=sub_id)
    if not args.dry_run:
        _write_bytes_atomic(out_path, pe, f".{out_path.name}.")
    if manifest_path is not None:
        manifest_bytes = (
            json.dumps(
                {
                    "format": "PE32+",
                    "machine": "AMD64",
                    "dryRun": bool(args.dry_run),
                    "subsystem": args.subsystem,
                    "bytes": len(pe),
                    "sizeBytes": len(pe),
                    "sha256": hashlib.sha256(pe).hexdigest(),
                    "clearRgb": [16, 32, 64],
                    "clearColor": [16.0 / 255.0, 32.0 / 255.0, 64.0 / 255.0, 1.0],
                    "vertexStride": VERTEX_STRIDE,
                    "vertexBytes": VERTEX_BYTES,
                    "noDraw": args.no_draw,
                    "holdMs": args.hold_ms,
                    "imports": {
                        "KERNEL32.dll": list(KERNEL32_IMPORTS),
                        "USER32.dll": list(USER32_IMPORTS),
                        "d3d9.dll": list(D3D9_IMPORTS),
                    },
                },
                indent=2,
            )
            + "\n"
        ).encode("utf-8")
        _write_bytes_atomic(manifest_path, manifest_bytes, f".{manifest_path.name}.")


if __name__ == "__main__":
    main()
