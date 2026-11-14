// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-ppoll32.S \
//     -o /tmp/elf-i386-ppoll32
// Covers ppoll time32 and ppoll_time64 with x86 pollfd/sigset layouts.

.section .text
.global _start
.type _start,@function
_start:
  # pipe2(pipefd, 0)
  movl $331, %eax                    # __NR_pipe2
  movl $pipe_fds, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_pipe

  # Make the read end ready.
  movl $4, %eax                      # __NR_write
  movl pipe_fds+4, %ebx
  movl $payload, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_write

  # ppoll time32: 8-byte timespec, 8-byte kernel signal mask, pollfd is 8B.
  movl pipe_fds, %eax
  movl %eax, pollfd
  movw $1, pollfd+4
  movw $0x7fff, pollfd+6
  movl $309, %eax                    # __NR_ppoll
  movl $pollfd, %ebx
  movl $1, %ecx
  movl $timeout32_ready, %edx
  movl $signal_mask, %esi
  movl $8, %edi
  int $0x80
  cmpl $1, %eax
  jne fail_time32_ready
  testw $1, pollfd+6
  jz fail_time32_revents

  # With no descriptors, a finite time32 timeout expires and is copied back.
  movl $309, %eax
  xorl %ebx, %ebx
  xorl %ecx, %ecx
  movl $timeout32_wait, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  jne fail_time32_wait
  cmpl $0, timeout32_wait
  jne fail_time32_remaining
  cmpl $10000000, timeout32_wait+4
  ja fail_time32_remaining

  # An invalid time32 nsec is rejected before the invalid fd pointer is read.
  movl $309, %eax
  movl $-1, %ebx
  movl $1, %ecx
  movl $invalid_timeout32, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $-22, %eax                    # -EINVAL
  jne fail_invalid_time32

  # A non-null mask requires the 8-byte kernel sigset size.
  movl $309, %eax
  xorl %ebx, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  movl $signal_mask, %esi
  movl $7, %edi
  int $0x80
  cmpl $-22, %eax
  jne fail_sigset_size

  # ppoll_time64 uses the same pollfd/sigmask ABI with a 16-byte timespec.
  movl $414, %eax                    # __NR_ppoll_time64
  xorl %ebx, %ebx
  xorl %ecx, %ecx
  movl $timeout64_wait, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  jne fail_time64_wait
  cmpl $0, timeout64_wait
  jne fail_time64_remaining
  cmpl $0, timeout64_wait+4
  jne fail_time64_remaining
  cmpl $10000000, timeout64_wait+8
  ja fail_time64_remaining
  cmpl $0, timeout64_wait+12
  jne fail_time64_remaining

  # Consume the byte and close the pipe descriptors.
  movl $3, %eax                      # __NR_read
  movl pipe_fds, %ebx
  movl $readback, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_read
  movb readback, %al
  cmpb payload, %al
  jne fail_read
  movl $6, %eax                      # __NR_close
  movl pipe_fds, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_close
  movl $6, %eax
  movl pipe_fds+4, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_close

  movl $4, %eax                      # __NR_write
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax                      # __NR_exit
  movl $7, %ebx
  int $0x80

fail_pipe:             movl $21, %ebx; jmp fail_exit
fail_write:            movl $22, %ebx; jmp fail_exit
fail_time32_ready:     movl $23, %ebx; jmp fail_exit
fail_time32_revents:   movl $24, %ebx; jmp fail_exit
fail_time32_wait:      movl $25, %ebx; jmp fail_exit
fail_time32_remaining: movl $26, %ebx; jmp fail_exit
fail_invalid_time32:   movl $27, %ebx; jmp fail_exit
fail_sigset_size:      movl $28, %ebx; jmp fail_exit
fail_time64_wait:      movl $29, %ebx; jmp fail_exit
fail_time64_remaining: movl $30, %ebx; jmp fail_exit
fail_read:             movl $31, %ebx; jmp fail_exit
fail_close:            movl $32, %ebx; jmp fail_exit
fail:
  movl $1, %ebx
fail_exit:
  movl $1, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
payload:
  .byte 0x5a
success:
  .ascii "PPOLL32_OK\n"
.set success_len, .-success

.section .data
.balign 4
pipe_fds:
  .long -1
  .long -1
pollfd:
  .long -1
  .word 0
  .word 0
timeout32_ready:
  .long 0
  .long 0
timeout32_wait:
  .long 0
  .long 10000000
invalid_timeout32:
  .long 0
  .long 1000000000
signal_mask:
  .long 0
  .long 0
timeout64_wait:
  .long 0, 0
  .long 10000000, 0

.section .bss
.balign 4
readback:
  .byte 0

.section .note.GNU-stack,"",@progbits
