# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-file-transfer.S -o /tmp/elf-file-transfer && /tmp/elf-file-transfer
.section .text
.global _start
.type _start,@function
_start:
  movq $2, send_offset(%rip)
  movq $4, range_in_offset(%rip)
  movq $5, range_out_offset(%rip)

  # Use private temporary files in the current directory and clean up below.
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
  lea source_bytes(%rip), %rsi
  mov $10, %edx
  syscall
  cmp $10, %rax
  jne fail_write_input

  mov $257, %eax                 # __NR_openat
  mov $-100, %edi
  lea output_path(%rip), %rsi
  mov $0x242, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_open_output
  mov %eax, output_fd(%rip)

  # Explicit sendfile offset advances only the offset value and output f_pos.
  mov $40, %eax                  # __NR_sendfile
  mov output_fd(%rip), %edi
  mov input_fd(%rip), %esi
  lea send_offset(%rip), %rdx
  mov $3, %r10d
  syscall
  cmp $3, %rax
  jne fail_sendfile_explicit
  cmpq $5, send_offset(%rip)
  jne fail_sendfile_offset
  mov input_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx                   # SEEK_CUR
  mov $8, %eax                   # __NR_lseek
  syscall
  cmp $10, %rax
  jne fail_sendfile_input_position
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $3, %rax
  jne fail_sendfile_output_position

  # Confirm explicit-offset bytes, then exercise NULL-offset file positions.
  mov output_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx                 # SEEK_SET
  mov $8, %eax
  syscall
  test %rax, %rax
  js fail_output_rewind
  mov $0, %eax                   # __NR_read
  mov output_fd(%rip), %edi
  lea transfer_buffer(%rip), %rsi
  mov $3, %edx
  syscall
  cmp $3, %rax
  jne fail_sendfile_contents
  cmpb $'2', transfer_buffer(%rip)
  jne fail_sendfile_contents
  cmpb $'3', transfer_buffer+1(%rip)
  jne fail_sendfile_contents
  cmpb $'4', transfer_buffer+2(%rip)
  jne fail_sendfile_contents

  mov input_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  test %rax, %rax
  js fail_input_rewind
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $2, %edx                   # SEEK_END
  mov $8, %eax
  syscall
  cmp $3, %rax
  jne fail_output_end
  mov $40, %eax
  mov output_fd(%rip), %edi
  mov input_fd(%rip), %esi
  xor %edx, %edx                 # NULL offset uses both f_pos values
  mov $2, %r10d
  syscall
  cmp $2, %rax
  jne fail_sendfile_null
  mov input_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $2, %rax
  jne fail_sendfile_null_input_position
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $5, %rax
  jne fail_sendfile_null_output_position

  # Explicit copy_file_range offsets are copied in and out in argument order;
  # the explicit offsets do not change either open-file-description position.
  mov $326, %eax                 # __NR_copy_file_range
  mov input_fd(%rip), %edi
  lea range_in_offset(%rip), %rsi
  mov output_fd(%rip), %edx
  lea range_out_offset(%rip), %r10
  mov $3, %r8d
  xor %r9d, %r9d
  syscall
  cmp $3, %rax
  jne fail_copy_range_explicit
  cmpq $7, range_in_offset(%rip)
  jne fail_copy_range_in_offset
  cmpq $8, range_out_offset(%rip)
  jne fail_copy_range_out_offset
  mov input_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $2, %rax
  jne fail_copy_range_input_position
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $5, %rax
  jne fail_copy_range_output_position

  # NULL offsets use and update the descriptors' positions.
  mov input_fd(%rip), %edi
  mov $2, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  cmp $2, %rax
  jne fail_copy_range_null_seek
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $2, %edx
  mov $8, %eax
  syscall
  cmp $8, %rax
  jne fail_copy_range_null_seek
  mov $326, %eax
  mov input_fd(%rip), %edi
  xor %esi, %esi                 # NULL input offset
  mov output_fd(%rip), %edx
  xor %r10d, %r10d                # NULL output offset
  mov $2, %r8d
  xor %r9d, %r9d
  syscall
  cmp $2, %rax
  jne fail_copy_range_null
  mov input_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $4, %rax
  jne fail_copy_range_null_input_position
  mov output_fd(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  mov $8, %eax
  syscall
  cmp $10, %rax
  jne fail_copy_range_null_output_position

  # Validate the complete resulting output file.
  mov output_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  test %rax, %rax
  js fail_output_final_rewind
  mov $0, %eax
  mov output_fd(%rip), %edi
  lea transfer_buffer(%rip), %rsi
  mov $10, %edx
  syscall
  cmp $10, %rax
  jne fail_output_final_read
  lea transfer_buffer(%rip), %rsi
  lea expected_output(%rip), %rdi
  mov $10, %ecx
  cld
  repe cmpsb
  jne fail_output_final_contents

  # Open a second output and deliberately pass a read-only offset. Linux moves
  # two bytes before its offset copyout faults, so EFAULT must not roll data back.
  mov $257, %eax
  mov $-100, %edi
  lea fault_path(%rip), %rsi
  mov $0x242, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_open_fault
  mov %eax, fault_fd(%rip)
  mov $40, %eax
  mov fault_fd(%rip), %edi
  mov input_fd(%rip), %esi
  lea readonly_send_offset(%rip), %rdx
  mov $2, %r10d
  syscall
  cmp $-14, %rax                # -EFAULT from offset copyout after transfer
  jne fail_sendfile_copyout_fault
  mov fault_fd(%rip), %edi
  xor %esi, %esi
  mov $2, %edx
  mov $8, %eax
  syscall
  cmp $2, %rax
  jne fail_sendfile_copyout_size
  mov fault_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  test %rax, %rax
  js fail_sendfile_copyout_rewind
  mov $0, %eax
  mov fault_fd(%rip), %edi
  lea transfer_buffer(%rip), %rsi
  mov $2, %edx
  syscall
  cmp $2, %rax
  jne fail_sendfile_copyout_read
  cmpb $'0', transfer_buffer(%rip)
  jne fail_sendfile_copyout_data
  cmpb $'1', transfer_buffer+1(%rip)
  jne fail_sendfile_copyout_data

  # copy_file_range still attempts off_out copyout after off_in faults. The
  # file contents and second output offset remain committed.
  mov $326, %eax
  mov input_fd(%rip), %edi
  lea readonly_range_in_offset(%rip), %rsi
  mov fault_fd(%rip), %edx
  lea range_fault_out_offset(%rip), %r10
  mov $2, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-14, %rax
  jne fail_range_copyout_fault
  cmpq $2, range_fault_out_offset(%rip)
  jne fail_range_copyout_offset
  mov fault_fd(%rip), %edi
  xor %esi, %esi
  mov $2, %edx
  mov $8, %eax
  syscall
  cmp $2, %rax
  jne fail_range_copyout_size
  mov fault_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax
  syscall
  test %rax, %rax
  js fail_range_copyout_rewind
  mov $0, %eax
  mov fault_fd(%rip), %edi
  lea transfer_buffer(%rip), %rsi
  mov $2, %edx
  syscall
  cmp $2, %rax
  jne fail_range_copyout_read
  cmpb $'6', transfer_buffer(%rip)
  jne fail_range_copyout_data
  cmpb $'7', transfer_buffer+1(%rip)
  jne fail_range_copyout_data

  # Close and remove temporary files.
  mov $3, %eax
  mov input_fd(%rip), %edi
  syscall
  mov $3, %eax
  mov output_fd(%rip), %edi
  syscall
  mov $3, %eax
  mov fault_fd(%rip), %edi
  syscall
  mov $87, %eax                  # __NR_unlink
  lea input_path(%rip), %rdi
  syscall
  mov $87, %eax
  lea output_path(%rip), %rdi
  syscall
  mov $87, %eax
  lea fault_path(%rip), %rdi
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

fail_open_input:                       mov $21, %edi; jmp .Lfail
fail_write_input:                      mov $22, %edi; jmp .Lfail
fail_open_output:                      mov $23, %edi; jmp .Lfail
fail_sendfile_explicit:                mov $24, %edi; jmp .Lfail
fail_sendfile_offset:                  mov $25, %edi; jmp .Lfail
fail_sendfile_input_position:          mov $26, %edi; jmp .Lfail
fail_sendfile_output_position:         mov $27, %edi; jmp .Lfail
fail_output_rewind:                    mov $28, %edi; jmp .Lfail
fail_sendfile_contents:                mov $29, %edi; jmp .Lfail
fail_input_rewind:                     mov $30, %edi; jmp .Lfail
fail_output_end:                       mov $31, %edi; jmp .Lfail
fail_sendfile_null:                    mov $32, %edi; jmp .Lfail
fail_sendfile_null_input_position:     mov $33, %edi; jmp .Lfail
fail_sendfile_null_output_position:    mov $34, %edi; jmp .Lfail
fail_copy_range_explicit:              mov $35, %edi; jmp .Lfail
fail_copy_range_in_offset:             mov $36, %edi; jmp .Lfail
fail_copy_range_out_offset:            mov $37, %edi; jmp .Lfail
fail_copy_range_input_position:        mov $38, %edi; jmp .Lfail
fail_copy_range_output_position:       mov $39, %edi; jmp .Lfail
fail_copy_range_null_seek:             mov $40, %edi; jmp .Lfail
fail_copy_range_null:                  mov $41, %edi; jmp .Lfail
fail_copy_range_null_input_position:   mov $42, %edi; jmp .Lfail
fail_copy_range_null_output_position:  mov $43, %edi; jmp .Lfail
fail_output_final_rewind:              mov $44, %edi; jmp .Lfail
fail_output_final_read:                mov $45, %edi; jmp .Lfail
fail_output_final_contents:            mov $46, %edi; jmp .Lfail
fail_open_fault:                       mov $47, %edi; jmp .Lfail
fail_sendfile_copyout_fault:           mov $48, %edi; jmp .Lfail
fail_sendfile_copyout_size:            mov $49, %edi; jmp .Lfail
fail_sendfile_copyout_rewind:          mov $50, %edi; jmp .Lfail
fail_sendfile_copyout_read:            mov $51, %edi; jmp .Lfail
fail_sendfile_copyout_data:            mov $52, %edi; jmp .Lfail
fail_range_copyout_fault:              mov $53, %edi; jmp .Lfail
fail_range_copyout_offset:             mov $54, %edi; jmp .Lfail
fail_range_copyout_size:               mov $55, %edi; jmp .Lfail
fail_range_copyout_rewind:             mov $56, %edi; jmp .Lfail
fail_range_copyout_read:               mov $57, %edi; jmp .Lfail
fail_range_copyout_data:               mov $58, %edi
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
  .asciz "fex-file-transfer-input.tmp"
output_path:
  .asciz "fex-file-transfer-output.tmp"
fault_path:
  .asciz "fex-file-transfer-fault.tmp"
source_bytes:
  .ascii "0123456789"
expected_output:
  .ascii "2340145623"
# These offsets are readable by the syscalls but reside in a read-only segment.
readonly_send_offset:
  .quad 0
readonly_range_in_offset:
  .quad 6
success_message:
  .ascii "FILE_TRANSFER_OK\n"
success_message_end:
failure_message:
  .ascii "FILE_TRANSFER_FAIL\n"
failure_message_end:

.section .bss
.align 8
input_fd:                .long 0
output_fd:               .long 0
fault_fd:                .long 0
send_offset:             .skip 8
range_in_offset:         .skip 8
range_out_offset:        .skip 8
range_fault_out_offset:  .skip 8
transfer_buffer:         .skip 16
