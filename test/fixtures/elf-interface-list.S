// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-interface-list.S -o /tmp/elf-interface-list && /tmp/elf-interface-list
.global _start
.type _start,@function

.equ SYS_socket, 41
.equ SYS_ioctl, 16
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM_CLOEXEC, 0x80002
.equ SIOCGIFCONF, 0x8912
.equ PROT_READ_WRITE, 3
.equ MAP_PRIVATE_ANONYMOUS, 0x22
.equ IFREQ_SIZE, 40

.section .text
_start:
  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $SOCK_DGRAM_CLOEXEC, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, %r12d

  # NULL buffer requests the required byte count; it does not assume how many
  # interfaces exist in the current namespace.
  movl $0, ifconf(%rip)
  movq $0, ifconf+8(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $SIOCGIFCONF, %esi
  lea ifconf(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_query
  mov ifconf(%rip), %r14d
  test %r14d, %r14d
  jle .Lfail_empty

  # Allocate exactly the reported capacity and enumerate again.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov %r14d, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_mmap
  mov %rax, %r13

  mov %r13, ifconf+8(%rip)
  mov %r14d, ifconf(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $SIOCGIFCONF, %esi
  lea ifconf(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_list
  mov ifconf(%rip), %r15d
  test %r15d, %r15d
  js .Lfail_length
  cmp %r14d, %r15d
  ja .Lfail_length
  mov %r15d, %eax
  xor %edx, %edx
  mov $IFREQ_SIZE, %ecx
  div %ecx
  test %edx, %edx
  jnz .Lfail_length

  # Search returned ifreq.name entries for "lo" without expecting a fixed
  # interface count or ordering.
  mov %r15d, %ebp
  mov %r13, %rbx
.Lsearch:
  cmp $IFREQ_SIZE, %ebp
  jb .Lfail_no_loopback
  cmpl $0x00006f6c, (%rbx)    # "lo\0\0"
  je .Lfound_loopback
  add $IFREQ_SIZE, %rbx
  sub $IFREQ_SIZE, %ebp
  jmp .Lsearch

.Lfound_loopback:
  mov $SYS_munmap, %eax
  mov %r13, %rdi
  mov %r14d, %esi
  # munmap rounds the dynamically queried allocation length to page units.
  syscall
  test %rax, %rax
  jne .Lfail_munmap

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_socket:      mov $1, %edi; jmp .Lexit
.Lfail_query:       mov $2, %ebx; jmp .Lclose_failure
.Lfail_empty:       mov $3, %ebx; jmp .Lclose_failure
.Lfail_mmap:        mov $4, %ebx; jmp .Lclose_failure
.Lfail_list:        mov $5, %ebx; jmp .Lunmap_close_failure
.Lfail_length:      mov $6, %ebx; jmp .Lunmap_close_failure
.Lfail_no_loopback: mov $7, %ebx; jmp .Lunmap_close_failure
.Lfail_munmap:      mov $8, %ebx; jmp .Lclose_failure
.Lfail_close:       mov $9, %edi; jmp .Lexit
.Lunmap_close_failure:
  mov $SYS_munmap, %eax
  mov %r13, %rdi
  mov %r14d, %esi
  syscall
.Lclose_failure:
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  mov %ebx, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
success:
  .ascii "network interface list: lo found\n"
success_end:

.section .data
.balign 8
ifconf:
  .long 0
  .long 0
  .quad 0

.section .note.GNU-stack,"",@progbits
