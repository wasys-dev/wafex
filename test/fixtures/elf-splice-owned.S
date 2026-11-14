# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-splice-owned.S -o /tmp/elf-splice-owned && /tmp/elf-splice-owned
.section .text
.global _start
.type _start,@function
_start:
  movq $2, splice_in_offset(%rip)
  movq $0, splice_out_offset(%rip)

  mov $257, %eax                 # __NR_openat
  mov $-100, %edi                # AT_FDCWD
  lea input_path(%rip), %rsi
  mov $0x242, %edx                # O_CREAT | O_TRUNC | O_RDWR
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_open_input
  mov %eax, input_fd(%rip)

  mov $1, %eax                   # __NR_write
  mov input_fd(%rip), %edi
  lea input_bytes(%rip), %rsi
  mov $10, %edx
  syscall
  cmp $10, %rax
  jne fail_write_input

  mov $257, %eax
  mov $-100, %edi
  lea output_path(%rip), %rsi
  mov $0x242, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_open_output
  mov %eax, output_fd(%rip)

  mov $293, %eax                 # __NR_pipe2
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_pipe

  # File -> pipe with explicit input offset and SPLICE_F_MOVE.
  mov $275, %eax                 # __NR_splice
  mov input_fd(%rip), %edi
  lea splice_in_offset(%rip), %rsi
  mov pipe_fds+4(%rip), %edx    # pipe write end
  xor %r10d, %r10d               # NULL output offset
  mov $3, %r8d
  mov $1, %r9d                   # SPLICE_F_MOVE
  syscall
  cmp $3, %rax
  jne fail_file_to_pipe
  cmpq $5, splice_in_offset(%rip)
  jne fail_file_offset

  # Pipe -> file with explicit output offset. The input pipe offset must be NULL.
  mov $275, %eax
  mov pipe_fds(%rip), %edi      # pipe read end
  xor %esi, %esi
  mov output_fd(%rip), %edx
  lea splice_out_offset(%rip), %r10
  mov $3, %r8d
  mov $1, %r9d
  syscall
  cmp $3, %rax
  jne fail_pipe_to_file
  cmpq $3, splice_out_offset(%rip)
  jne fail_output_offset

  # The explicit output offset left the output descriptor position untouched.
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx                   # SEEK_CUR
  mov $8, %eax                   # __NR_lseek
  syscall
  test %rax, %rax
  jne fail_explicit_position
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $2, %edx                   # SEEK_END
  mov $8, %eax
  syscall
  cmp $3, %rax
  jne fail_output_end

  # File -> pipe and pipe -> file with NULL offsets advance the file positions.
  mov input_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  test %rax, %rax
  jne fail_input_rewind
  mov output_fd(%rip), %edi
  mov $3, %esi
  xor %edx, %edx                 # SEEK_SET
  mov $8, %eax
  syscall
  cmp $3, %rax
  jne fail_output_position_setup
  mov $275, %eax
  mov input_fd(%rip), %edi
  xor %esi, %esi                 # NULL input offset
  mov pipe_fds+4(%rip), %edx
  xor %r10d, %r10d
  mov $2, %r8d
  mov $4, %r9d                   # SPLICE_F_MORE
  syscall
  cmp $2, %rax
  jne fail_file_to_pipe_null
  mov $275, %eax
  mov pipe_fds(%rip), %edi
  xor %esi, %esi
  mov output_fd(%rip), %edx
  xor %r10d, %r10d               # NULL output offset
  mov $2, %r8d
  xor %r9d, %r9d
  syscall
  cmp $2, %rax
  jne fail_pipe_to_file_null
  mov input_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $2, %rax
  jne fail_input_position
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $5, %rax
  jne fail_output_position

  # An offset on the pipe input side yields ESPIPE before dereferencing it.
  mov $275, %eax
  mov pipe_fds(%rip), %edi
  mov $-1, %rsi                  # UINT64_MAX
  mov output_fd(%rip), %edx
  xor %r10d, %r10d
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-29, %rax                 # -ESPIPE
  jne fail_pipe_input_espipe

  # The output pipe-side offset has the same ESPIPE behavior.
  mov $275, %eax
  mov input_fd(%rip), %edi
  xor %esi, %esi
  mov pipe_fds+4(%rip), %edx
  mov $-1, %r10
  mov $1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-29, %rax
  jne fail_pipe_output_espipe

  # Invalid flags are rejected before looking up descriptors or offsets.
  mov $275, %eax
  mov $-1, %edi
  mov $-1, %rsi
  mov $-1, %edx
  mov $-1, %r10
  mov $1, %r8d
  mov $0x10, %r9d
  syscall
  cmp $-22, %rax                 # -EINVAL
  jne fail_bad_flags

  # Verify the full file->pipe->file result and output positions.
  mov output_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  test %rax, %rax
  js fail_output_rewind
  mov $0, %eax
  mov output_fd(%rip), %edi
  lea transfer_buffer(%rip), %rsi
  mov $5, %edx
  syscall
  cmp $5, %rax
  jne fail_output_read
  lea transfer_buffer(%rip), %rsi
  lea expected_output(%rip), %rdi
  mov $5, %ecx
  cld
  repe cmpsb
  jne fail_output_contents

  mov $3, %eax                   # __NR_close
  mov pipe_fds(%rip), %edi
  syscall
  mov $3, %eax
  mov pipe_fds+4(%rip), %edi
  syscall
  mov $3, %eax
  mov input_fd(%rip), %edi
  syscall
  mov $3, %eax
  mov output_fd(%rip), %edi
  syscall
  mov $87, %eax                  # __NR_unlink
  lea input_path(%rip), %rdi
  syscall
  mov $87, %eax
  lea output_path(%rip), %rdi
  syscall

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_open_input:            mov $21, %edi; jmp .Lfail
fail_write_input:           mov $22, %edi; jmp .Lfail
fail_open_output:           mov $23, %edi; jmp .Lfail
fail_pipe:                  mov $24, %edi; jmp .Lfail
fail_file_to_pipe:          mov $25, %edi; jmp .Lfail
fail_file_offset:           mov $26, %edi; jmp .Lfail
fail_pipe_to_file:          mov $27, %edi; jmp .Lfail
fail_output_offset:         mov $28, %edi; jmp .Lfail
fail_explicit_position:     mov $29, %edi; jmp .Lfail
fail_output_end:            mov $30, %edi; jmp .Lfail
fail_input_rewind:          mov $31, %edi; jmp .Lfail
fail_output_position_setup: mov $42, %edi; jmp .Lfail
fail_file_to_pipe_null:     mov $32, %edi; jmp .Lfail
fail_pipe_to_file_null:    mov $33, %edi; jmp .Lfail
fail_input_position:        mov $34, %edi; jmp .Lfail
fail_output_position:       mov $35, %edi; jmp .Lfail
fail_pipe_input_espipe:     mov $36, %edi; jmp .Lfail
fail_pipe_output_espipe:    mov $37, %edi; jmp .Lfail
fail_bad_flags:             mov $38, %edi; jmp .Lfail
fail_output_rewind:         mov $39, %edi; jmp .Lfail
fail_output_read:           mov $40, %edi; jmp .Lfail
fail_output_contents:       mov $41, %edi
.Lfail:
  mov %edi, %r12d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r12d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
input_path:
  .asciz "fex-splice-owned-input.tmp"
output_path:
  .asciz "fex-splice-owned-output.tmp"
input_bytes:
  .ascii "0123456789"
expected_output:
  .ascii "23401"
success_message:
  .ascii "SPLICE_OWNED_OK\n"
success_message_end:
failure_message:
  .ascii "SPLICE_OWNED_FAIL\n"
failure_message_end:

.section .bss
.align 8
input_fd:          .long 0
output_fd:         .long 0
pipe_fds:          .long 0
                   .long 0
splice_in_offset:  .skip 8
splice_out_offset: .skip 8
transfer_buffer:   .skip 8
