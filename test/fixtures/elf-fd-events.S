// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-fd-events.S \
//   -o /tmp/elf-fd-events

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_poll, 7
.equ SYS_epoll_wait, 232
.equ SYS_epoll_ctl, 233
.equ SYS_epoll_create1, 291
.equ SYS_pipe2, 293
.equ EPOLL_CTL_ADD, 1
.equ EPOLL_CTL_DEL, 2
.equ EPOLLIN, 1
.equ POLLIN, 1

.section .rodata
.Lwrite_data:
  .ascii "Q"
.Lsuccess:
  .ascii "FD_EVENTS_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  // pipe2 + write make one readable byte for both poll and epoll.
  mov $SYS_pipe2, %eax
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  jne .Lfail_pipe

  mov $SYS_write, %eax
  mov pipe_fds+4(%rip), %edi
  lea .Lwrite_data(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_pipe_write

  // Verify poll observes the same pipe before creating the epoll instance.
  mov pipe_fds(%rip), %eax
  mov %eax, poll_fd(%rip)
  movw $POLLIN, poll_fd+4(%rip)
  mov $SYS_poll, %eax
  lea poll_fd(%rip), %rdi
  mov $1, %esi
  xor %edx, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_poll
  testw $POLLIN, poll_fd+6(%rip)
  jz .Lfail_poll_mask

  mov $SYS_epoll_create1, %eax
  xor %edi, %edi
  syscall
  test %rax, %rax
  js .Lfail_epoll_create
  mov %eax, epoll_fd(%rip)

  // x86-64 epoll_event is packed: events at byte 0, data at byte 4.
  movl $EPOLLIN, epoll_add_event(%rip)
  movabs $0xfedcba9876543210, %rax
  movq %rax, epoll_add_event+4(%rip)
  mov $SYS_epoll_ctl, %eax
  mov epoll_fd(%rip), %edi
  mov $EPOLL_CTL_ADD, %esi
  mov pipe_fds(%rip), %edx
  lea epoll_add_event(%rip), %r10
  syscall
  test %rax, %rax
  jne .Lfail_epoll_add

  mov $SYS_epoll_wait, %eax
  mov epoll_fd(%rip), %edi
  lea epoll_result(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  syscall
  cmp $1, %rax
  jne .Lfail_epoll_wait
  testl $EPOLLIN, epoll_result(%rip)
  jz .Lfail_epoll_mask
  movabs $0xfedcba9876543210, %r8
  cmpq %r8, epoll_result+4(%rip)
  jne .Lfail_epoll_data

  mov $SYS_read, %eax
  mov pipe_fds(%rip), %edi
  lea read_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_read
  cmpb $'Q', read_byte(%rip)
  jne .Lfail_read_data

  // Linux ignores the event pointer for DEL, including this invalid address.
  mov $SYS_epoll_ctl, %eax
  mov epoll_fd(%rip), %edi
  mov $EPOLL_CTL_DEL, %esi
  mov pipe_fds(%rip), %edx
  movabs $0xfffffffffffff000, %r10
  syscall
  test %rax, %rax
  jne .Lfail_epoll_del

  mov $SYS_close, %eax
  mov pipe_fds(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  mov $SYS_close, %eax
  mov pipe_fds+4(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  mov $SYS_close, %eax
  mov epoll_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_output

  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_pipe:          mov $1, %edi; jmp .Lexit_fail
.Lfail_pipe_write:    mov $2, %edi; jmp .Lexit_fail
.Lfail_poll:          mov $3, %edi; jmp .Lexit_fail
.Lfail_poll_mask:     mov $4, %edi; jmp .Lexit_fail
.Lfail_epoll_create:  mov $5, %edi; jmp .Lexit_fail
.Lfail_epoll_add:     mov $6, %edi; jmp .Lexit_fail
.Lfail_epoll_wait:    mov $7, %edi; jmp .Lexit_fail
.Lfail_epoll_mask:    mov $8, %edi; jmp .Lexit_fail
.Lfail_epoll_data:    mov $9, %edi; jmp .Lexit_fail
.Lfail_read:          mov $10, %edi; jmp .Lexit_fail
.Lfail_read_data:     mov $11, %edi; jmp .Lexit_fail
.Lfail_epoll_del:     mov $12, %edi; jmp .Lexit_fail
.Lfail_close:         mov $13, %edi; jmp .Lexit_fail
.Lfail_output:        mov $14, %edi
.Lexit_fail:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .bss
.balign 8
pipe_fds:
  .zero 8
epoll_fd:
  .zero 4
poll_fd:
  .zero 8
read_byte:
  .zero 1
.balign 8
epoll_add_event:
  .zero 12
epoll_result:
  .zero 12

.section .note.GNU-stack,"",@progbits
