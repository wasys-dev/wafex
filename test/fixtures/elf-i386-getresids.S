# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-getresids.S \
#   -o /tmp/elf-i386-getresids
# Exercise i386 old 16-bit and new 32-bit getresuid/getresgid output ABIs.

.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_getresuid16, 165
.equ SYS_getresgid16, 171
.equ SYS_getresuid32, 209
.equ SYS_getresgid32, 211
.equ SYS_openat, 295
.equ SYS_exit, 1
.equ AT_FDCWD, -100

.section .text
.globl _start
.type _start,@function
_start:
  movw $0x1357, uid16_tail
  movw $0xaaaa, uid16_tail+2
  movw $0x2468, uid16_tail+4
  movl $0x13579bdf, uid32_tail
  movl $0xaaaaaaaa, uid32_tail+4
  movl $0x2468ace0, uid32_tail+8

  # First capture the full-width host-visible ids.
  mov $SYS_getresuid32, %eax
  lea uid32, %ebx
  lea uid32+4, %ecx
  lea uid32+8, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_uid32

  mov $SYS_getresgid32, %eax
  lea gid32, %ebx
  lea gid32+4, %ecx
  lea gid32+8, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_gid32

  # Then capture all old 16-bit outputs.
  mov $SYS_getresuid16, %eax
  lea uid16, %ebx
  lea uid16+2, %ecx
  lea uid16+4, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_uid16

  mov $SYS_getresgid16, %eax
  lea gid16, %ebx
  lea gid16+2, %ecx
  lea gid16+4, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_gid16

  # Compare the old results using the current kernel overflow values.
  movl $overflowuid_path, path_pointer
  call .Lread_overflow
  test %eax, %eax
  js .Lfail_overflowuid
  mov %eax, overflowuid
  movl $overflowgid_path, path_pointer
  call .Lread_overflow
  test %eax, %eax
  js .Lfail_overflowgid
  mov %eax, overflowgid

  xor %esi, %esi
.Lcompare_uids:
  cmp $3, %esi
  jae .Lcompare_gids_start
  mov uid32(,%esi,4), %eax
  cmp $0xffff, %eax
  ja .Lcompare_uid_overflow
  movzwl uid16(,%esi,2), %edx
  cmp %eax, %edx
  jne .Lfail_uid_conversion
  jmp .Lnext_uid
.Lcompare_uid_overflow:
  movzwl uid16(,%esi,2), %edx
  cmp overflowuid, %edx
  jne .Lfail_uid_conversion
.Lnext_uid:
  inc %esi
  jmp .Lcompare_uids

.Lcompare_gids_start:
  xor %esi, %esi
.Lcompare_gids:
  cmp $3, %esi
  jae .Lcheck_width_sentinels
  mov gid32(,%esi,4), %eax
  cmp $0xffff, %eax
  ja .Lcompare_gid_overflow
  movzwl gid16(,%esi,2), %edx
  cmp %eax, %edx
  jne .Lfail_gid_conversion
  jmp .Lnext_gid
.Lcompare_gid_overflow:
  movzwl gid16(,%esi,2), %edx
  cmp overflowgid, %edx
  jne .Lfail_gid_conversion
.Lnext_gid:
  inc %esi
  jmp .Lcompare_gids

  # Place an old 16-bit result between sentinels and verify the adjacent
  # words are untouched. Check the 32-bit store width in the same way.
.Lcheck_width_sentinels:
  mov $SYS_getresuid16, %eax
  lea uid16_tail+2, %ebx
  lea uid16+2, %ecx
  lea uid16+4, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_uid16_tail
  cmpw $0x1357, uid16_tail
  jne .Lfail_uid16_tail
  cmpw $0x2468, uid16_tail+4
  jne .Lfail_uid16_tail
  movzwl uid16_tail+2, %eax
  cmpw uid16, %ax
  jne .Lfail_uid16_tail

  mov $SYS_getresuid32, %eax
  lea uid32_tail+4, %ebx
  lea uid32+4, %ecx
  lea uid32+8, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_uid32_tail
  cmpl $0x13579bdf, uid32_tail
  jne .Lfail_uid32_tail
  cmpl $0x2468ace0, uid32_tail+8
  jne .Lfail_uid32_tail
  mov uid32_tail+4, %eax
  cmp uid32, %eax
  jne .Lfail_uid32_tail

  # A fault on output two preserves output one's write and leaves output three
  # untouched, matching the kernel's ordered put_user sequence.
  movw $0xaaaa, uid16_partial_first
  movw $0xbbbb, uid16_partial_last
  mov $SYS_getresuid16, %eax
  lea uid16_partial_first, %ebx
  mov $-1, %ecx
  lea uid16_partial_last, %edx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_uid16_partial
  movzwl uid16_partial_first, %eax
  cmpw uid16, %ax
  jne .Lfail_uid16_partial
  cmpw $0xbbbb, uid16_partial_last
  jne .Lfail_uid16_partial

  movl $0xaaaaaaaa, gid32_partial_first
  movl $0xbbbbbbbb, gid32_partial_last
  mov $SYS_getresgid32, %eax
  lea gid32_partial_first, %ebx
  mov $-1, %ecx
  lea gid32_partial_last, %edx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_gid32_partial
  mov gid32_partial_first, %eax
  cmp gid32, %eax
  jne .Lfail_gid32_partial
  cmpl $0xbbbbbbbb, gid32_partial_last
  jne .Lfail_gid32_partial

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

# Input: path_pointer. Output: parsed nonnegative integer in EAX, or -1.
.Lread_overflow:
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %ebx
  mov path_pointer, %ecx
  xor %edx, %edx                # O_RDONLY
  xor %esi, %esi                # mode
  int $0x80
  test %eax, %eax
  js .Lread_overflow_error
  mov %eax, overflow_fd

  mov $SYS_read, %eax
  mov overflow_fd, %ebx
  lea overflow_text, %ecx
  mov $31, %edx
  int $0x80
  test %eax, %eax
  jle .Lread_overflow_close_error
  mov %eax, overflow_length

  mov $SYS_close, %eax
  mov overflow_fd, %ebx
  int $0x80

  movl $0, overflow_value
  xor %esi, %esi
.Lparse_overflow:
  cmp overflow_length, %esi
  jae .Lread_overflow_error
  movzbl overflow_text(,%esi,1), %edx
  cmp $'\n', %dl
  je .Loverflow_parsed
  cmp $'0', %dl
  jb .Lread_overflow_error
  cmp $'9', %dl
  ja .Lread_overflow_error
  imul $10, overflow_value, %eax
  sub $'0', %edx
  add %edx, %eax
  cmp $65535, %eax
  ja .Lread_overflow_error
  mov %eax, overflow_value
  inc %esi
  jmp .Lparse_overflow
.Loverflow_parsed:
  lea 1(%esi), %edx
  cmp overflow_length, %edx
  jne .Lread_overflow_error
  mov overflow_value, %eax
  ret
.Lread_overflow_close_error:
  mov $SYS_close, %eax
  mov overflow_fd, %ebx
  int $0x80
.Lread_overflow_error:
  mov $-1, %eax
  ret

.Lfail_uid32:            mov $10, %ebx; jmp .Lfail
.Lfail_gid32:            mov $11, %ebx; jmp .Lfail
.Lfail_uid16:            mov $12, %ebx; jmp .Lfail
.Lfail_gid16:            mov $13, %ebx; jmp .Lfail
.Lfail_overflowuid:      mov $14, %ebx; jmp .Lfail
.Lfail_overflowgid:      mov $15, %ebx; jmp .Lfail
.Lfail_uid_conversion:   mov $16, %ebx; jmp .Lfail
.Lfail_gid_conversion:   mov $17, %ebx; jmp .Lfail
.Lfail_uid16_tail:       mov $18, %ebx; jmp .Lfail
.Lfail_uid32_tail:       mov $19, %ebx; jmp .Lfail
.Lfail_uid16_partial:    mov $20, %ebx; jmp .Lfail
.Lfail_gid32_partial:    mov $21, %ebx; jmp .Lfail
.Lfail_write:            mov $22, %ebx
.Lfail:
  mov $SYS_exit, %eax
  int $0x80

.section .rodata
overflowuid_path:
  .asciz "/proc/sys/kernel/overflowuid"
overflowgid_path:
  .asciz "/proc/sys/kernel/overflowgid"
success_token:
  .ascii "I386_GETRESIDS_ABI_OK\n"
success_token_end:

.section .bss
.align 4
uid32:               .skip 12
gid32:               .skip 12
uid16:               .skip 6
gid16:               .skip 6
uid16_tail:          .skip 6
uid32_tail:          .skip 12
uid16_partial_first: .word 0
uid16_partial_last:  .word 0
gid32_partial_first: .long 0
gid32_partial_last:  .long 0
path_pointer:        .long 0
overflow_fd:         .long 0
overflow_length:     .long 0
overflow_value:      .long 0
overflowuid:         .long 0
overflowgid:         .long 0
overflow_text:       .skip 32
