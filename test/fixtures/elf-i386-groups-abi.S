# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-groups-abi.S \
#   -o /tmp/elf-i386-groups-abi
# Exercise legacy 16-bit and modern 32-bit supplementary-group syscall ABIs.

.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getgroups, 80
.equ SYS_setgroups, 81
.equ SYS_getgroups32, 205
.equ SYS_setgroups32, 206
.equ SYS_openat, 295
.equ SYS_exit, 1
.equ AT_FDCWD, -100
.equ NGROUPS_MAX, 65536

.section .text
.globl _start
.type _start,@function
_start:
  # Both ABIs permit a count query without reading the pointer.
  mov $SYS_getgroups, %eax
  xor %ebx, %ebx
  mov $-1, %ecx
  int $0x80
  test %eax, %eax
  js .Lfail_old_query
  mov %eax, group_count

  mov $SYS_getgroups32, %eax
  xor %ebx, %ebx
  mov $-1, %ecx
  int $0x80
  cmp group_count, %eax
  jne .Lfail_u32_query

  # Use the Linux supplementary-group limit so this adapts to the current
  # process's credential set.
  mov $SYS_getgroups, %eax
  mov $NGROUPS_MAX, %ebx
  lea groups16, %ecx
  int $0x80
  test %eax, %eax
  js .Lfail_old_get
  cmp group_count, %eax
  jne .Lfail_old_count

  mov $SYS_getgroups32, %eax
  mov $NGROUPS_MAX, %ebx
  lea groups32, %ecx
  int $0x80
  test %eax, %eax
  js .Lfail_u32_get
  cmp group_count, %eax
  jne .Lfail_u32_count

  # A too-small count is diagnosed before the invalid output pointer.
  cmpl $0, group_count
  je .Lskip_small_count
  mov $SYS_getgroups, %eax
  mov group_count, %ebx
  dec %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax                 # EINVAL
  jne .Lfail_small_count
.Lskip_small_count:

  # Read the mutable kernel overflowgid only if a group needs 16-bit
  # truncation, then compare using high2lowgid semantics.
  movl $0, overflowgid
  xor %esi, %esi
.Lfind_high_gid:
  cmp group_count, %esi
  jae .Lcompare_groups
  mov groups32(,%esi,4), %eax
  cmp $0xffff, %eax
  ja .Lread_overflowgid
  inc %esi
  jmp .Lfind_high_gid

.Lread_overflowgid:
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %ebx
  lea overflowgid_path, %ecx
  xor %edx, %edx                # O_RDONLY
  xor %esi, %esi                # mode
  int $0x80
  test %eax, %eax
  js .Lfail_overflow_open
  mov %eax, overflowgid_fd

  mov $SYS_read, %eax
  mov overflowgid_fd, %ebx
  lea overflowgid_text, %ecx
  mov $31, %edx
  int $0x80
  test %eax, %eax
  jle .Lfail_overflow_read
  mov %eax, overflowgid_length

  mov $SYS_close, %eax
  mov overflowgid_fd, %ebx
  int $0x80
  movl $-1, overflowgid_fd

  xor %esi, %esi
.Lparse_overflowgid:
  cmp overflowgid_length, %esi
  jae .Lfail_overflow_parse
  movzbl overflowgid_text(,%esi,1), %edx
  cmp $'\n', %dl
  je .Loverflowgid_parsed
  cmp $'0', %dl
  jb .Lfail_overflow_parse
  cmp $'9', %dl
  ja .Lfail_overflow_parse
  imul $10, overflowgid, %eax
  sub $'0', %edx
  add %edx, %eax
  cmp $65535, %eax
  ja .Lfail_overflow_parse
  mov %eax, overflowgid
  inc %esi
  jmp .Lparse_overflowgid
.Loverflowgid_parsed:
  lea 1(%esi), %edx
  cmp overflowgid_length, %edx
  jne .Lfail_overflow_parse

.Lcompare_groups:
  xor %esi, %esi
.Lcompare_loop:
  cmp group_count, %esi
  jae .Lcheck_negative_count
  mov groups32(,%esi,4), %eax
  cmp $0xffff, %eax
  ja .Lcompare_overflowgid
  movzwl groups16(,%esi,2), %edx
  cmp %eax, %edx
  jne .Lfail_gid_conversion
  jmp .Lcompare_next
.Lcompare_overflowgid:
  movzwl groups16(,%esi,2), %edx
  cmp overflowgid, %edx
  jne .Lfail_gid_conversion
.Lcompare_next:
  inc %esi
  jmp .Lcompare_loop

.Lcheck_negative_count:
  mov $SYS_getgroups, %eax
  mov $-1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-22, %eax                 # EINVAL
  jne .Lfail_negative_count

  # setgroups checks permission before count and pointer.
  mov $SYS_setgroups, %eax
  mov $(NGROUPS_MAX + 1), %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-1, %eax                  # EPERM: caller lacks CAP_SETGID
  je .Lsetgroups_denied
  cmp $-22, %eax                 # EINVAL: permission check passed
  jne .Lfail_setgroups_order

  mov $SYS_setgroups, %eax
  mov $1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-14, %eax                 # EFAULT after permission check
  jne .Lfail_setgroups_pointer
  mov $SYS_setgroups32, %eax
  mov $1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_setgroups32_pointer
  jmp .Lsuccess

.Lsetgroups_denied:
  mov $SYS_setgroups, %eax
  mov $1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-1, %eax                  # EPERM precedes EFAULT
  jne .Lfail_setgroups_pointer
  mov $SYS_setgroups32, %eax
  mov $1, %ebx
  mov $-1, %ecx
  int $0x80
  cmp $-1, %eax
  jne .Lfail_setgroups32_pointer

.Lsuccess:
  mov $SYS_write, %eax
  mov $1, %ebx
  lea success_token, %ecx
  mov $success_token_end-success_token, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_write
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80

.Lfail_old_query:           mov $10, %ebx; jmp .Lfail
.Lfail_u32_query:           mov $11, %ebx; jmp .Lfail
.Lfail_old_get:             mov $12, %ebx; jmp .Lfail
.Lfail_old_count:           mov $13, %ebx; jmp .Lfail
.Lfail_u32_get:             mov $14, %ebx; jmp .Lfail
.Lfail_u32_count:           mov $15, %ebx; jmp .Lfail
.Lfail_small_count:         mov $16, %ebx; jmp .Lfail
.Lfail_overflow_open:       mov $17, %ebx; jmp .Lfail
.Lfail_overflow_read:
  mov $SYS_close, %eax
  mov overflowgid_fd, %ebx
  int $0x80
  mov $18, %ebx
  jmp .Lfail
.Lfail_overflow_parse:      mov $19, %ebx; jmp .Lfail
.Lfail_gid_conversion:      mov $20, %ebx; jmp .Lfail
.Lfail_negative_count:      mov $21, %ebx; jmp .Lfail
.Lfail_setgroups_order:     mov $22, %ebx; jmp .Lfail
.Lfail_setgroups_pointer:   mov $23, %ebx; jmp .Lfail
.Lfail_setgroups32_pointer: mov $24, %ebx; jmp .Lfail
.Lfail_write:               mov $27, %ebx
.Lfail:
  mov $SYS_exit, %eax
  int $0x80

.section .rodata
overflowgid_path:
  .asciz "/proc/sys/kernel/overflowgid"
success_token:
  .ascii "I386_GROUPS_ABI_OK\n"
success_token_end:

.section .bss
.align 4
group_count:       .long 0
overflowgid:       .long 0
overflowgid_fd:    .long 0
overflowgid_length: .long 0
groups16:          .skip NGROUPS_MAX * 2
groups32:          .skip NGROUPS_MAX * 4
overflowgid_text:  .skip 32
