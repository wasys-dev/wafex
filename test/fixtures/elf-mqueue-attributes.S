// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-mqueue-attributes.S -o /tmp/elf-mqueue-attributes && /tmp/elf-mqueue-attributes
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_getpid, 39
.equ SYS_write, 1
.equ SYS_mq_open, 240
.equ SYS_mq_unlink, 241
.equ SYS_mq_getsetattr, 245
.equ SYS_exit, 60

.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ O_NONBLOCK, 0x800
.equ QUEUE_PREFIX_LEN, 12

.section .text
_start:
  mov $SYS_getpid, %eax
  syscall
  lea pid_digits_end-1(%rip), %rdi
  movb $0, (%rdi)
  mov $10, %r8d
.Lpid_to_ascii:
  dec %rdi
  xor %edx, %edx
  div %r8
  addb $'0', %dl
  movb %dl, (%rdi)
  test %rax, %rax
  jnz .Lpid_to_ascii
  mov %rdi, %r12

  lea queue_prefix(%rip), %rsi
  lea queue_name(%rip), %rdi
  mov $QUEUE_PREFIX_LEN, %ecx
  rep movsb
  mov %r12, %rsi
  lea queue_name+QUEUE_PREFIX_LEN(%rip), %rdi
.Lcopy_pid:
  lodsb
  stosb
  test %al, %al
  jnz .Lcopy_pid

  mov $SYS_mq_unlink, %eax
  lea queue_name(%rip), %rdi
  syscall

  mov $SYS_mq_open, %eax
  lea queue_name(%rip), %rdi
  mov $(O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC), %esi
  mov $0600, %edx
  lea queue_attr(%rip), %r10
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, queue_fd(%rip)

  # Query must report the descriptor's current flags and immutable queue
  # attributes in the x86-64 64-byte mq_attr layout.
  mov $SYS_mq_getsetattr, %eax
  mov queue_fd(%rip), %edi
  xor %esi, %esi
  lea old_attr(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_query
  cmpq $0, old_attr(%rip)
  jne .Lfail_initial_flags
  cmpq $2, old_attr+8(%rip)
  jne .Lfail_maxmsg
  cmpq $64, old_attr+16(%rip)
  jne .Lfail_msgsize

  # The kernel consumes only mq_flags for this operation. Deliberately put
  # unrelated values in the remaining input fields and verify they survive.
  movq $O_NONBLOCK, new_attr(%rip)
  movq $999, new_attr+8(%rip)
  movq $777, new_attr+16(%rip)
  mov $SYS_mq_getsetattr, %eax
  mov queue_fd(%rip), %edi
  lea new_attr(%rip), %rsi
  lea old_attr(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_set_nonblock
  cmpq $0, old_attr(%rip)
  jne .Lfail_old_flags
  cmpq $2, old_attr+8(%rip)
  jne .Lfail_old_maxmsg
  cmpq $64, old_attr+16(%rip)
  jne .Lfail_old_msgsize

  mov $SYS_mq_getsetattr, %eax
  mov queue_fd(%rip), %edi
  xor %esi, %esi
  lea old_attr(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_requery
  cmpq $O_NONBLOCK, old_attr(%rip)
  jne .Lfail_new_flags
  cmpq $2, old_attr+8(%rip)
  jne .Lfail_new_maxmsg
  cmpq $64, old_attr+16(%rip)
  jne .Lfail_new_msgsize

  movq $0, new_attr(%rip)
  mov $SYS_mq_getsetattr, %eax
  mov queue_fd(%rip), %edi
  lea new_attr(%rip), %rsi
  lea old_attr(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_clear_nonblock
  cmpq $O_NONBLOCK, old_attr(%rip)
  jne .Lfail_clear_old_flags

  mov $SYS_close, %eax
  mov queue_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, queue_fd(%rip)

  mov $SYS_mq_unlink, %eax
  lea queue_name(%rip), %rdi
  syscall
  test %rax, %rax
  jne .Lfail_unlink

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_open:             mov $1, %r12d; jmp .Lcleanup
.Lfail_query:            mov $2, %r12d; jmp .Lcleanup
.Lfail_initial_flags:    mov $3, %r12d; jmp .Lcleanup
.Lfail_maxmsg:           mov $4, %r12d; jmp .Lcleanup
.Lfail_msgsize:          mov $5, %r12d; jmp .Lcleanup
.Lfail_set_nonblock:     mov $6, %r12d; jmp .Lcleanup
.Lfail_old_flags:        mov $8, %r12d; jmp .Lcleanup
.Lfail_old_maxmsg:       mov $9, %r12d; jmp .Lcleanup
.Lfail_old_msgsize:      mov $10, %r12d; jmp .Lcleanup
.Lfail_requery:          mov $11, %r12d; jmp .Lcleanup
.Lfail_new_flags:        mov $12, %r12d; jmp .Lcleanup
.Lfail_new_maxmsg:       mov $13, %r12d; jmp .Lcleanup
.Lfail_new_msgsize:      mov $14, %r12d; jmp .Lcleanup
.Lfail_clear_nonblock:   mov $15, %r12d; jmp .Lcleanup
.Lfail_clear_old_flags:  mov $16, %r12d; jmp .Lcleanup
.Lfail_close:            mov $17, %r12d; jmp .Lcleanup
.Lfail_unlink:           mov $18, %r12d
.Lcleanup:
  mov queue_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_unlink
  mov $SYS_close, %eax
  syscall
.Lcleanup_unlink:
  mov $SYS_mq_unlink, %eax
  lea queue_name(%rip), %rdi
  syscall
  mov %r12d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
queue_prefix:
  .ascii "fex-mq-attr-"
success:
  .ascii "mq attributes: query, O_NONBLOCK set and clear pass\n"
success_end:

.section .data
.balign 8
queue_fd:
  .long -1
  .long 0
queue_name:
  .zero 32
pid_digits:
  .zero 16
pid_digits_end:
queue_attr:
  .quad 0, 2, 64, 0, 0, 0, 0, 0
new_attr:
  .quad 0, 0, 0, 0, 0, 0, 0, 0
old_attr:
  .quad 0, 0, 0, 0, 0, 0, 0, 0

.section .note.GNU-stack,"",@progbits
