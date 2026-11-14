// SPDX-License-Identifier: MIT
// Build with:
//   as --32 test/fixtures/elf-i386-cachestat.S -o /tmp/elf-i386-cachestat.o
//   ld -m elf_i386 --build-id=none -e _start /tmp/elf-i386-cachestat.o -o /tmp/elf-i386-cachestat
// Touch a regular file, query cachestat, and verify the fixed-width result
// stayed within its 40-byte guest record.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getpid, 20
.equ SYS_openat, 295
.equ SYS_unlinkat, 301
.equ SYS_cachestat, 451

.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ O_LARGEFILE, 0x8000
.equ FILE_MODE, 0600
.equ RANGE_BYTES, 4096
.equ PATH_PREFIX_LEN, 24
.equ SUCCESS_LEN, 17
.equ STAT_FIELD_COUNT, 5

.section .rodata
.Lpath_prefix:
  .ascii "/tmp/fex-cachestat-i386-"
.Lsuccess:
  .ascii "I386_CACHESTAT_OK\n"
.Lsuccess_end:

.section .data
.balign 8
.Lrange:
  .quad 0
  .quad RANGE_BYTES
.Lguard_before:
  .long 0x13579bdf
.Lstats:
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
.Lguard_after:
  .long 0x2468ace0
.Lfd:
  .long -1
.Lfile_created:
  .byte 0
.Lstage:
  .byte 0
.Lpid_start:
  .long 0
.Lpath:
  .space 40
.Lpid_digits:
  .space 12
.Lpid_digits_end:

.section .bss
.balign 16
.Lwrite_buffer:
  .space RANGE_BYTES

.section .text
.global _start
.type _start,@function
_start:
  cld

  // Use a process-specific ordinary file under /tmp, so repeated runs do not
  // share cache state or leave a name behind.
  mov BYTE PTR [.Lstage], 1
  mov eax, SYS_getpid
  int 0x80
  test eax, eax
  js .Lfail
  lea edi, [.Lpid_digits_end-1]
  mov BYTE PTR [edi], 0
  mov ecx, 10
.Lpid_to_ascii:
  dec edi
  xor edx, edx
  div ecx
  add dl, '0'
  mov BYTE PTR [edi], dl
  test eax, eax
  jnz .Lpid_to_ascii
  mov DWORD PTR [.Lpid_start], edi
  lea esi, [.Lpath_prefix]
  lea edi, [.Lpath]
  mov ecx, PATH_PREFIX_LEN
  rep movsb
  mov esi, DWORD PTR [.Lpid_start]
  lea ecx, [.Lpid_digits_end-1]
  sub ecx, esi
  rep movsb
  mov BYTE PTR [edi], 0

  mov BYTE PTR [.Lstage], 2
  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  lea ecx, [.Lpath]
  mov edx, (O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_LARGEFILE)
  mov esi, FILE_MODE
  int 0x80
  test eax, eax
  js .Lfail
  mov DWORD PTR [.Lfd], eax
  mov BYTE PTR [.Lfile_created], 1

  // Write one 4-KiB guest page, but do not assume how the backing kernel
  // reports its own page-sized cache counters.
  mov BYTE PTR [.Lstage], 3
  mov BYTE PTR [.Lwrite_buffer], 0x5a
  mov eax, SYS_write
  mov ebx, DWORD PTR [.Lfd]
  lea ecx, [.Lwrite_buffer]
  mov edx, RANGE_BYTES
  int 0x80
  cmp eax, RANGE_BYTES
  jne .Lfail

  mov BYTE PTR [.Lstage], 4
  mov eax, SYS_cachestat
  mov ebx, DWORD PTR [.Lfd]
  lea ecx, [.Lrange]
  lea edx, [.Lstats]
  xor esi, esi
  int 0x80
  test eax, eax
  jne .Lfail

  // Verify that the kernel replaced the entire five-field structure and
  // preserved adjacent guard words. Exact cache counts vary with the backing
  // kernel page size and are intentionally not asserted here.
  mov BYTE PTR [.Lstage], 5
  cmp DWORD PTR [.Lguard_before], 0x13579bdf
  jne .Lfail
  cmp DWORD PTR [.Lguard_after], 0x2468ace0
  jne .Lfail
  mov ecx, STAT_FIELD_COUNT
  lea edi, [.Lstats]
.Lcheck_stat_field:
  cmp DWORD PTR [edi], 0x76543210
  jne .Lstat_field_changed
  cmp DWORD PTR [edi+4], 0xfedcba98
  jne .Lstat_field_changed
  add edi, 8
  loop .Lcheck_stat_field
  jmp .Lfail
.Lstat_field_changed:

  mov BYTE PTR [.Lstage], 6
  mov eax, SYS_close
  mov ebx, DWORD PTR [.Lfd]
  int 0x80
  test eax, eax
  jne .Lfail
  mov DWORD PTR [.Lfd], -1

  mov BYTE PTR [.Lstage], 7
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  lea ecx, [.Lpath]
  xor edx, edx
  int 0x80
  test eax, eax
  jne .Lfail
  mov BYTE PTR [.Lfile_created], 0

  mov BYTE PTR [.Lstage], 8
  mov eax, SYS_write
  mov ebx, 1
  lea ecx, [.Lsuccess]
  mov edx, .Lsuccess_end-.Lsuccess
  int 0x80
  cmp eax, .Lsuccess_end-.Lsuccess
  jne .Lfail
  mov ebx, 7
  jmp .Lexit

.Lfail:
  mov edi, DWORD PTR [.Lfd]
  test edi, edi
  js .Lcleanup_path
  mov eax, SYS_close
  mov ebx, edi
  int 0x80
.Lcleanup_path:
  cmp BYTE PTR [.Lfile_created], 0
  je .Lfailure_exit
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  lea ecx, [.Lpath]
  xor edx, edx
  int 0x80
.Lfailure_exit:
  movzx ebx, BYTE PTR [.Lstage]
.Lexit:
  mov eax, SYS_exit
  int 0x80
  ud2
