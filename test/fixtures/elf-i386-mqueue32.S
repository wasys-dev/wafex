// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-mqueue32.S -o /tmp/elf-i386-mqueue32
// Exercise x86 mq_attr32/timespec32 plus the x86 time64 syscall entries.

.section .text
.global _start
.type _start,@function
_start:
  # Give the raw syscall a unique queue name without libc's leading-slash
  # normalization.
  movl $20, %eax                     # __NR_getpid
  int $0x80
  movl %eax, %ecx
  leal queue_pid+7, %edi
  movl $8, %edx
.Lmake_pid:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Lpid_digit
  addl $('a'-10), %eax
  jmp .Lpid_store
.Lpid_digit:
  addl $'0', %eax
.Lpid_store:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Lmake_pid

  # mq_open(O_CREAT|O_EXCL|O_RDWR, 0600, mq_attr32 {0,2,64,0,...}).
  movl $277, %eax                    # __NR_mq_open
  movl $queue_name, %ebx
  movl $0xc2, %ecx                   # O_CREAT|O_EXCL|O_RDWR
  movl $0600, %edx
  movl $queue_attr, %esi
  int $0x80
  testl %eax, %eax
  js fail_open
  movl %eax, queue_fd

  # Send and receive with 32-bit absolute timespec pointers.
  movl $279, %eax                    # __NR_mq_timedsend
  movl queue_fd, %ebx
  movl $message, %ecx
  movl $5, %edx
  movl $7, %esi
  movl $timeout32, %edi
  int $0x80
  testl %eax, %eax
  jne fail_send32

  movl $280, %eax                    # __NR_mq_timedreceive
  movl queue_fd, %ebx
  movl $receive_buffer, %ecx
  movl $64, %edx
  movl $receive_priority, %esi
  movl $timeout32, %edi
  int $0x80
  cmpl $5, %eax
  jne fail_receive32
  cmpl $0x216b714d, receive_buffer  # "Mqk!"
  jne fail_payload32
  cmpb $'?', receive_buffer+4
  jne fail_payload32
  cmpl $7, receive_priority
  jne fail_priority32

  # The time64 entry uses the same x86 message/name ABI and a 16-byte timeout.
  movl $418, %eax                    # __NR_mq_timedsend_time64
  movl queue_fd, %ebx
  movl $message, %ecx
  movl $5, %edx
  movl $9, %esi
  movl $timeout64, %edi
  int $0x80
  testl %eax, %eax
  jne fail_send64

  movl $419, %eax                    # __NR_mq_timedreceive_time64
  movl queue_fd, %ebx
  movl $receive_buffer, %ecx
  movl $64, %edx
  movl $receive_priority, %esi
  movl $timeout64, %edi
  int $0x80
  cmpl $5, %eax
  jne fail_receive64
  cmpl $0x216b714d, receive_buffer
  jne fail_payload64
  cmpb $'?', receive_buffer+4
  jne fail_payload64
  cmpl $9, receive_priority
  jne fail_priority64

  # Query the 32-byte x86 mq_attr wire object.
  movl $282, %eax                    # __NR_mq_getsetattr
  movl queue_fd, %ebx
  xorl %ecx, %ecx
  movl $old_attr, %edx
  int $0x80
  testl %eax, %eax
  jne fail_getattr
  cmpl $0, old_attr
  jne fail_initial_flags
  cmpl $2, old_attr+4
  jne fail_attr_values
  cmpl $64, old_attr+8
  jne fail_attr_values
  cmpl $0, old_attr+12
  jne fail_attr_values
  cmpl $0, old_attr+16
  jne fail_attr_padding
  cmpl $0, old_attr+20
  jne fail_attr_padding
  cmpl $0, old_attr+24
  jne fail_attr_padding
  cmpl $0, old_attr+28
  jne fail_attr_padding

  # Set O_NONBLOCK and confirm the previous/current flag values.
  movl $282, %eax
  movl queue_fd, %ebx
  movl $new_attr, %ecx
  movl $old_attr, %edx
  int $0x80
  testl %eax, %eax
  jne fail_setattr
  cmpl $0, old_attr
  jne fail_old_flags

  movl $282, %eax
  movl queue_fd, %ebx
  xorl %ecx, %ecx
  movl $old_attr, %edx
  int $0x80
  testl %eax, %eax
  jne fail_getattr_after
  cmpl $0x800, old_attr
  jne fail_new_flags

  # Close and unlink the queue.
  movl $6, %eax                      # __NR_close
  movl queue_fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $-1, queue_fd
  movl $278, %eax                    # __NR_mq_unlink
  movl $queue_name, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup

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

fail_open:           movl $21, %ebp; jmp fail_cleanup_exit
fail_send32:         movl $22, %ebp; jmp fail_cleanup_exit
fail_receive32:      movl $23, %ebp; jmp fail_cleanup_exit
fail_payload32:      movl $24, %ebp; jmp fail_cleanup_exit
fail_priority32:     movl $25, %ebp; jmp fail_cleanup_exit
fail_send64:         movl $26, %ebp; jmp fail_cleanup_exit
fail_receive64:      movl $27, %ebp; jmp fail_cleanup_exit
fail_payload64:      movl $28, %ebp; jmp fail_cleanup_exit
fail_priority64:     movl $29, %ebp; jmp fail_cleanup_exit
fail_getattr:        movl $30, %ebp; jmp fail_cleanup_exit
fail_initial_flags:  movl $31, %ebp; jmp fail_cleanup_exit
fail_attr_values:    movl $32, %ebp; jmp fail_cleanup_exit
fail_attr_padding:   movl $33, %ebp; jmp fail_cleanup_exit
fail_setattr:        movl $34, %ebp; jmp fail_cleanup_exit
fail_old_flags:      movl $35, %ebp; jmp fail_cleanup_exit
fail_getattr_after:  movl $36, %ebp; jmp fail_cleanup_exit
fail_new_flags:      movl $37, %ebp; jmp fail_cleanup_exit
fail_cleanup:        movl $38, %ebp; jmp fail_cleanup_exit
fail:
  movl $1, %ebp
fail_cleanup_exit:
  movl queue_fd, %ebx
  cmpl $0, %ebx
  jl .Lunlink_failed_queue
  movl $6, %eax                      # __NR_close
  int $0x80
  movl $-1, queue_fd
.Lunlink_failed_queue:
  movl $278, %eax                    # __NR_mq_unlink
  movl $queue_name, %ebx
  int $0x80
  movl %ebp, %ebx
  movl $1, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
message:
  .ascii "Mqk!"
  .byte '?'
success:
  .ascii "MQUEUE32_OK\n"
.set success_len, .-success

.section .data
.balign 4
queue_fd:
  .long -1
queue_name:
  .ascii "fex-mq32-"
queue_pid:
  .ascii "00000000"
  .byte 0
queue_attr:
  .long 0, 2, 64, 0
  .long 0, 0, 0, 0
new_attr:
  .long 0x800, 0, 0, 0
  .long 0, 0, 0, 0
old_attr:
  .zero 32
timeout32:
  .long 0x7fffffff, 0
timeout64:
  .long 0x7fffffff, 0
  .long 0, 0

.section .bss
.balign 4
receive_buffer:
  .zero 64
receive_priority:
  .long 0

.section .note.GNU-stack,"",@progbits
