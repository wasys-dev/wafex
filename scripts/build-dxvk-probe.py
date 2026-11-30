#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Build a minimal standalone Win64 PE32+ DXVK/D3D11/D3D9 probe executable.

Strictly L3 guest binary generator with zero Wine source code or headers.
"""

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import struct


IMAGE_BASE = 0x140000000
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
)


def align_up(value: int, align: int) -> int:
    return (value + align - 1) & ~(align - 1)


def build_rdata():
    buf = bytearray()
    # Import Directory Table: 1 entry (KERNEL32.dll) + 1 null entry = 40 bytes at RDATA_RVA + 0x00
    idt_size = 40
    buf.extend(b"\x00" * idt_size)

    # ILT (6 * 8 = 48 bytes) at 0x2030 (aligned to 16)
    while len(buf) < 0x30:
        buf.append(0)
    ilt_offset = len(buf)
    buf.extend(b"\x00" * 48)

    # IAT (6 * 8 = 48 bytes) at 0x2060
    iat_offset = len(buf)
    buf.extend(b"\x00" * 48)

    # DLL name
    dll_name_rva = RDATA_RVA + len(buf)
    buf.extend(b"KERNEL32.dll\x00")
    if len(buf) % 2:
        buf.append(0)

    # Hint/Name entries
    iat_rvas = {}
    for idx, name in enumerate(KERNEL32_IMPORTS):
        if len(buf) % 2:
            buf.append(0)
        hn_rva = RDATA_RVA + len(buf)
        buf.extend(struct.pack("<H", 0))
        buf.extend(name.encode("ascii") + b"\x00")
        struct.pack_into("<Q", buf, ilt_offset + idx * 8, hn_rva)
        struct.pack_into("<Q", buf, iat_offset + idx * 8, hn_rva)
        iat_rvas[name] = RDATA_RVA + iat_offset + idx * 8

    # Patch Import Directory Table entry 0
    struct.pack_into(
        "<IIIII",
        buf,
        0,
        RDATA_RVA + ilt_offset,
        0,
        0,
        dll_name_rva,
        RDATA_RVA + iat_offset,
    )

    # Probe strings
    strings = {}
    for key, text in (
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
    ):
        strings[key] = (RDATA_RVA + len(buf), len(text))
        buf.extend(text)

    return bytes(buf), iat_rvas, strings, RDATA_RVA + iat_offset, len(KERNEL32_IMPORTS) * 8 + 8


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

    def call_iat(self, slot_rva: int):
        self.emit(b"\xff\x15")
        self._emit_rip_rel32(slot_rva)

    def jmp_label(self, name: str):
        self.emit(b"\xe9")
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


def build_pe64() -> bytes:
    rdata_raw, iat_rvas, strings, iat_rva, iat_size = build_rdata()
    text_raw = build_text(iat_rvas, strings)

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
        3,              # Subsystem: WINDOWS_CUI
        0x8160,         # DllCharacteristics (NX | DYNAMIC_BASE | HIGH_ENTROPY_VA | TERMINAL_SERVER_AWARE)
        0x100000, 0x1000,
        0x100000, 0x1000,
        0,
        16,             # NumberOfRvaAndSizes
    )
    # DataDirectory[1] = Import Table
    struct.pack_into("<II", opt, 112 + 1 * 8, RDATA_RVA, 40)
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
        0x40000040,  # CNT_INITIALIZED_DATA | MEM_READ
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="Output Win64 PE32+ executable path.")
    parser.add_argument("--manifest-out", type=Path, help="Optional JSON manifest output path.")
    parser.add_argument("--dry-run", action="store_true", help="Build in memory and emit manifest without writing output exe.")
    args = parser.parse_args()

    pe_bytes = build_pe64()
    if not args.dry_run:
        out_path = args.output.resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(pe_bytes)

    manifest = {
        "schemaVersion": 1,
        "dryRun": args.dry_run,
        "output": str(args.output.resolve()),
        "sizeBytes": len(pe_bytes),
        "machine": "AMD64",
        "subsystem": "WINDOWS_CUI",
        "imports": list(KERNEL32_IMPORTS),
        "probes": ["d3d11.dll:D3D11CreateDevice", "d3d9.dll:Direct3DCreate9"],
        "createdAt": datetime.now(timezone.utc).isoformat(),
    }
    if args.manifest_out is not None:
        m_path = args.manifest_out.resolve()
        m_path.parent.mkdir(parents=True, exist_ok=True)
        m_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(manifest))


if __name__ == "__main__":
    main()
