# SPDX-License-Identifier: MIT
# Build with:
#   clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#     -Wl,--build-id=none test/fixtures/elf-bpf-prog-test-run.S \
#     -o /tmp/elf-bpf-prog-test-run
# This exercises BPF_PROG_TEST_RUN on a small SOCKET_FILTER program without
# requiring a socket attachment or packet I/O.
.section .text
.global _start
.type _start, @function
_start:
  movl $1, prog_load_attr(%rip)         # BPF_PROG_TYPE_SOCKET_FILTER
  movl $2, prog_load_attr+4(%rip)
  lea filter_insns(%rip), %rcx
  mov %rcx, prog_load_attr+8(%rip)
  lea license(%rip), %rcx
  mov %rcx, prog_load_attr+16(%rip)

  mov $321, %eax                        # __NR_bpf
  mov $5, %edi                          # BPF_PROG_LOAD
  lea prog_load_attr(%rip), %rsi
  mov $144, %edx                        # sizeof(union bpf_attr)
  syscall
  test %rax, %rax
  js .Lload_failed
  mov %eax, prog_fd(%rip)

  mov %eax, test_run_attr(%rip)         # test.prog_fd
  movl $14, test_run_attr+8(%rip)       # data_size_in
  movl $14, test_run_attr+12(%rip)      # data_size_out
  lea packet(%rip), %rcx
  mov %rcx, test_run_attr+16(%rip)      # data_in
  lea packet_out(%rip), %rcx
  mov %rcx, test_run_attr+24(%rip)      # data_out
  movl $1, test_run_attr+32(%rip)       # repeat
  movl $192, test_run_attr+44(%rip)     # ctx_size_out = sizeof(struct __sk_buff)
  lea context_out(%rip), %rcx
  mov %rcx, test_run_attr+56(%rip)      # ctx_out

  mov $321, %eax                        # __NR_bpf
  mov $10, %edi                         # BPF_PROG_TEST_RUN
  lea test_run_attr(%rip), %rsi
  mov $80, %edx                         # through test.batch_size
  syscall
  test %rax, %rax
  js .Ltest_run_failed

  cmpl $42, test_run_attr+4(%rip)       # retval
  jne .Lretval_failed
  cmpl $14, test_run_attr+12(%rip)      # returned packet size
  jne .Lsize_failed
  cmpl $192, test_run_attr+44(%rip)     # returned context size
  jne .Lcontext_size_failed
  cmpl $14, context_out+160(%rip)       # __sk_buff.wire_len
  jne .Lcontext_failed
  lea packet(%rip), %rsi
  lea packet_out(%rip), %rdi
  mov $14, %ecx
  repe cmpsb
  jne .Lpacket_failed

  mov $3, %eax                          # close program fd
  mov prog_fd(%rip), %edi
  syscall
  mov $1, %eax                          # write success token
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $21, %edx
  syscall
  mov $60, %eax                         # exit 7
  mov $7, %edi
  syscall

.Lload_failed:
  mov $11, %edi
  jmp .Lexit
.Ltest_run_failed:
  mov $12, %edi
  jmp .Lclose_exit
.Lretval_failed:
  mov $13, %edi
  jmp .Lclose_exit
.Lsize_failed:
  mov $14, %edi
  jmp .Lclose_exit
.Lcontext_size_failed:
  mov $16, %edi
  jmp .Lclose_exit
.Lcontext_failed:
  mov $17, %edi
  jmp .Lclose_exit
.Lpacket_failed:
  mov $15, %edi
.Lclose_exit:
  mov %edi, exit_code(%rip)
  mov $3, %eax
  mov prog_fd(%rip), %edi
  syscall
  mov exit_code(%rip), %edi
.Lexit:
  mov $60, %eax
  syscall

.size _start, .-_start

.section .rodata
.align 8
filter_insns:
  .byte 0xb7, 0x00, 0x00, 0x00          # BPF_ALU64 | BPF_MOV | BPF_K, r0 = 42
  .long 42
  .byte 0x95, 0x00, 0x00, 0x00          # BPF_JMP | BPF_EXIT
  .long 0
license:
  .asciz "GPL"
success_token:
  .ascii "BPF_PROG_TEST_RUN_OK\n"
packet:
  .ascii "0123456789abcd"

.section .bss
.align 8
prog_load_attr:
  .zero 144
test_run_attr:
  .zero 80
packet_out:
  .zero 14
context_out:
  .zero 192
prog_fd:
  .long 0
exit_code:
  .long 0

.section .note.GNU-stack,"",@progbits
