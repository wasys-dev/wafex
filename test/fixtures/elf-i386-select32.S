// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-select32.S \
//     -o /tmp/elf-i386-select32
// Covers old select's 20-byte argument block, _newselect, pselect6 time32,
// pselect6_time64, a pipe-ready fd, 32-bit set-word padding, and timeout update.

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

  # Make the read end immediately ready.
  movl $4, %eax                      # __NR_write
  movl pipe_fds+4, %ebx
  movl $payload, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_write

  # Old select: the argument block is copied from guest memory.
  movl pipe_fds, %ecx
  btsl %ecx, old_select_set
  movl $82, %eax                     # __NR_select
  movl $old_select_args, %ebx
  int $0x80
  cmpl $1, %eax
  jne fail_oldselect
  movl pipe_fds, %ecx
  btl %ecx, old_select_set
  jnc fail_oldselect_bits
  cmpl $0, old_select_timeout
  jne fail_oldselect_timeout

  # _newselect with nfds=33 uses two guest 32-bit words. Seed padding bits in
  # word 1: successful output must retain only ready fds below nfds.
  movl pipe_fds, %eax
  btsl %eax, newselect_set
  movl $0xfffffffe, newselect_set+4
  movl $142, %eax                    # __NR__newselect
  movl $33, %ebx
  movl $newselect_set, %ecx
  xorl %edx, %edx                    # writefds = NULL
  xorl %esi, %esi                    # exceptfds = NULL
  movl $newselect_timeout, %edi
  int $0x80
  cmpl $1, %eax
  jne fail_newselect
  movl pipe_fds, %ecx
  btl %ecx, newselect_set
  jnc fail_newselect_bits
  cmpl $0, newselect_set+4
  jne fail_set_padding

  # pselect6 time32 with a 32-bit compat sigset_argpack and 8-byte mask.
  movl pipe_fds, %eax
  btsl %eax, pselect_set
  movl $0xfffffffe, pselect_set+4
  movl $308, %eax                    # __NR_pselect6
  movl $33, %ebx
  movl $pselect_set, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  movl $pselect_timeout32, %edi
  movl $sigset_arg32, %ebp
  int $0x80
  cmpl $1, %eax
  jne fail_pselect32
  movl pipe_fds, %ecx
  btl %ecx, pselect_set
  jnc fail_pselect32_bits
  cmpl $0, pselect_set+4
  jne fail_pselect32_padding

  # pselect6_time64 retains 32-bit fd_set words and sigmask pack, but takes a
  # 16-byte timespec.
  movl pipe_fds, %eax
  btsl %eax, pselect64_set
  movl $0xfffffffe, pselect64_set+4
  movl $413, %eax                    # __NR_pselect6_time64
  movl $33, %ebx
  movl $pselect64_set, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  movl $pselect_timeout64, %edi
  movl $sigset_arg32, %ebp
  int $0x80
  cmpl $1, %eax
  jne fail_pselect64
  movl pipe_fds, %ecx
  btl %ecx, pselect64_set
  jnc fail_pselect64_bits
  cmpl $0, pselect64_set+4
  jne fail_pselect64_padding

  # No fds and a 10ms timeval exercises the timeout path and copyback.
  movl $142, %eax                    # __NR__newselect
  xorl %ebx, %ebx                    # nfds = 0
  xorl %ecx, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  movl $timeout_only, %edi
  int $0x80
  testl %eax, %eax
  jne fail_timeout
  cmpl $0, timeout_only
  jne fail_timeout
  cmpl $10000, timeout_only+4
  ja fail_timeout

  # Consume the byte and close both pipe descriptors.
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

  movl $4, %eax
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
fail_oldselect:        movl $23, %ebx; jmp fail_exit
fail_oldselect_bits:   movl $24, %ebx; jmp fail_exit
fail_oldselect_timeout:movl $25, %ebx; jmp fail_exit
fail_newselect:        movl $26, %ebx; jmp fail_exit
fail_newselect_bits:   movl $27, %ebx; jmp fail_exit
fail_set_padding:      movl $28, %ebx; jmp fail_exit
fail_pselect32:        movl $29, %ebx; jmp fail_exit
fail_pselect32_bits:   movl $30, %ebx; jmp fail_exit
fail_pselect32_padding:movl $31, %ebx; jmp fail_exit
fail_pselect64:        movl $32, %ebx; jmp fail_exit
fail_pselect64_bits:   movl $33, %ebx; jmp fail_exit
fail_pselect64_padding:movl $34, %ebx; jmp fail_exit
fail_timeout:          movl $35, %ebx; jmp fail_exit
fail_read:             movl $36, %ebx; jmp fail_exit
fail_close:            movl $37, %ebx; jmp fail_exit
fail:
  movl $1, %ebx
fail_exit:
  movl $1, %eax                      # __NR_exit
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
payload:
  .byte 0x5a
success:
  .ascii "SELECT32_OK\n"
.set success_len, .-success

.section .data
.balign 4
old_select_args:
  .long 4                            # nfds
  .long old_select_set               # readfds
  .long 0                            # writefds
  .long 0                            # exceptfds
  .long old_select_timeout           # timeout
old_select_set:
  .long 0
old_select_timeout:
  .long 1, 0                         # timeval32: one second
newselect_timeout:
  .long 1, 0
pselect_timeout32:
  .long 1, 0                         # timespec32: one second
sigset_arg32:
  .long signal_mask                  # sigset pointer
  .long 8                            # kernel sigset size
signal_mask:
  .long 0, 0
pselect_timeout64:
  .long 1, 0                         # timespec64 seconds low, high
  .long 0, 0                         # nanoseconds low, high
pselect64_set:
  .long 0, 0
newselect_set:
  .long 0, 0
pselect_set:
  .long 0, 0
timeout_only:
  .long 0, 10000

.section .bss
.balign 4
pipe_fds:
  .zero 8
readback:
  .byte 0

.section .note.GNU-stack,"",@progbits
