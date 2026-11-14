# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-vector-io-v2.S \
#   -o /tmp/elf-vector-io-v2 && /tmp/elf-vector-io-v2

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_lseek, 8
.equ SYS_getpid, 39
.equ SYS_exit, 60
.equ SYS_preadv2, 327
.equ SYS_pwritev2, 328
.equ SYS_openat, 257
.equ SYS_unlinkat, 263
.equ AT_FDCWD, -100
.equ O_CREAT_EXCL_RDWR, 0xC2
.equ RWF_APPEND, 0x10
.equ EINVAL, 22

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Lsuccess:
  .ascii "VECTOR_IO_V2_OK\n"
.Lsuccess_end:
.Lbyte_a:
  .ascii "A"
.Lbyte_b:
  .ascii "B"
.Lbyte_c:
  .ascii "C"
.Lbyte_d:
  .ascii "D"

.section .data
.Lpath:
  .ascii "/tmp/fex-vector-io-v2-"
.Lpid_digits:
  .ascii "0000000000000000"
  .byte 0

.section .bss
.balign 16
.Liov_ab:
  .zero 32
.Liov_c:
  .zero 16
.Liov_d:
  .zero 16
.Liov_single:
  .zero 16
.Liov_output:
  .zero 16
.Lread_b:
  .byte 0
.Loutput:
  .zero 4
.Lfd:
  .zero 4

.section .text
.global _start
.type _start,@function
_start:
  # Use a per-process path and remove a stale file from a prior interrupted run.
  mov $SYS_getpid, %eax
  syscall
  mov %eax, %r8d
  lea .Lpid_digits(%rip), %rdi
  mov $16, %ecx
.Lformat_pid:
  mov %r8d, %eax
  and $15, %eax
  lea .Lhex(%rip), %rdx
  movzbl (%rdx,%rax), %edx
  mov %dl, -1(%rdi,%rcx)
  shr $4, %r8d
  loop .Lformat_pid

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  xor %edx, %edx
  syscall

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $O_CREAT_EXCL_RDWR, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, .Lfd(%rip)

  # A count above UIO_MAXIOV is rejected before iovec access. Keep the iov
  # pointer mapped so this exercises the limit rather than a copy fault.
  mov $SYS_pwritev2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_single(%rip), %rsi
  mov $1025, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_large_count

  # Linux import_iovec consumes unsigned nr_segs after the syscall's unsigned
  # long argument is converted. The high 32 bits therefore do not change a
  # one-entry zero-length request.
  mov $SYS_pwritev2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_single(%rip), %rsi
  movabs $0x100000001, %rdx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  jne .Lfail_high_count

  # pwritev2(offset=0) consumes two guest iovecs into the file.
  lea .Lbyte_a(%rip), %rax
  mov %rax, .Liov_ab(%rip)
  movq $1, .Liov_ab+8(%rip)
  lea .Lbyte_b(%rip), %rax
  mov %rax, .Liov_ab+16(%rip)
  movq $1, .Liov_ab+24(%rip)
  mov $SYS_pwritev2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_ab(%rip), %rsi
  mov $2, %edx
  xor %r10d, %r10d             # pos_l = 0
  xor %r8d, %r8d               # pos_h = 0
  xor %r9d, %r9d               # flags = 0
  syscall
  cmp $2, %rax
  jne .Lfail_first_write

  # RWF_APPEND must reach the kernel: despite explicit pos_l=0, append C.
  lea .Lbyte_c(%rip), %rax
  mov %rax, .Liov_c(%rip)
  movq $1, .Liov_c+8(%rip)
  mov $SYS_pwritev2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_c(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  mov $RWF_APPEND, %r9d
  syscall
  cmp $1, %rax
  jne .Lfail_append_write

  # Confirm append produced ABC before exercising current-position semantics.
  lea .Loutput(%rip), %rax
  mov %rax, .Liov_output(%rip)
  movq $3, .Liov_output+8(%rip)
  mov $SYS_preadv2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_output(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $3, %rax
  jne .Lfail_append_read
  cmpl $0x00434241, .Loutput(%rip)
  jne .Lfail_append_contents

  # Set f_pos to one and use preadv2(pos_l=-1). It reads B and advances f_pos.
  mov $SYS_lseek, %eax
  mov .Lfd(%rip), %edi
  mov $1, %esi
  xor %edx, %edx              # SEEK_SET
  syscall
  cmp $1, %rax
  jne .Lfail_seek_read
  lea .Lread_b(%rip), %rax
  mov %rax, .Liov_single(%rip)
  movq $1, .Liov_single+8(%rip)
  mov $SYS_preadv2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_single(%rip), %rsi
  mov $1, %edx
  mov $-1, %r10               # pos_l = -1 means use current f_pos
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $1, %rax
  jne .Lfail_current_read
  cmpb $'B', .Lread_b(%rip)
  jne .Lfail_current_read_contents
  mov $SYS_lseek, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx                # SEEK_CUR
  syscall
  cmp $2, %rax
  jne .Lfail_current_read_position

  # pwritev2(pos_l=-1) writes at and advances the current f_pos.
  lea .Lbyte_d(%rip), %rax
  mov %rax, .Liov_d(%rip)
  movq $1, .Liov_d+8(%rip)
  mov $SYS_pwritev2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_d(%rip), %rsi
  mov $1, %edx
  mov $-1, %r10
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $1, %rax
  jne .Lfail_current_write
  mov $SYS_lseek, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx                # SEEK_CUR
  syscall
  cmp $3, %rax
  jne .Lfail_current_write_position

  # Explicit-offset preadv2 must see the updated payload ABD.
  mov $SYS_preadv2, %eax
  mov .Lfd(%rip), %edi
  lea .Liov_output(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $3, %rax
  jne .Lfail_final_read
  cmpl $0x00444241, .Loutput(%rip)
  jne .Lfail_final_contents

  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  xor %edx, %edx
  syscall

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write_marker
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_open:                   mov $1, %edi; jmp .Lexit_fail
.Lfail_large_count:            mov $2, %edi; jmp .Lexit_fail
.Lfail_high_count:             mov $16, %edi; jmp .Lexit_fail
.Lfail_first_write:            mov $3, %edi; jmp .Lexit_fail
.Lfail_append_write:           mov $4, %edi; jmp .Lexit_fail
.Lfail_append_read:            mov $5, %edi; jmp .Lexit_fail
.Lfail_append_contents:        mov $6, %edi; jmp .Lexit_fail
.Lfail_seek_read:              mov $7, %edi; jmp .Lexit_fail
.Lfail_current_read:           mov $8, %edi; jmp .Lexit_fail
.Lfail_current_read_contents:  mov $9, %edi; jmp .Lexit_fail
.Lfail_current_read_position:  mov $10, %edi; jmp .Lexit_fail
.Lfail_current_write:          mov $11, %edi; jmp .Lexit_fail
.Lfail_current_write_position: mov $12, %edi; jmp .Lexit_fail
.Lfail_final_read:             mov $13, %edi; jmp .Lexit_fail
.Lfail_final_contents:         mov $14, %edi; jmp .Lexit_fail
.Lfail_write_marker:           mov $15, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
