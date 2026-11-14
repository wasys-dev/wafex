// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-ethtool-query.S -o /tmp/elf-ethtool-query && /tmp/elf-ethtool-query
.global _start
.type _start,@function

.equ SYS_socket, 41
.equ SYS_ioctl, 16
.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM_CLOEXEC, 0x80002
.equ SIOCETHTOOL, 0x8946
.equ ETHTOOL_GSET, 1
.equ ETHTOOL_GDRVINFO, 3
.equ ETHTOOL_GLINK, 10
.equ EOPNOTSUPP, 95

.section .text
_start:
  # These queries never alter interface state. Loopback implements GLINK; its
  # older settings/driver-info operations may legitimately be unsupported.
  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $SOCK_DGRAM_CLOEXEC, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, %r12d

  movl $ETHTOOL_GDRVINFO, drvinfo(%rip)
  lea drvinfo(%rip), %rax
  mov %rax, ifreq+16(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $SIOCETHTOOL, %esi
  lea ifreq(%rip), %rdx
  syscall
  test %rax, %rax
  js .Ldrvinfo_error
  cmpl $ETHTOOL_GDRVINFO, drvinfo(%rip)
  jne .Lfail_drvinfo_data
  jmp .Lquery_gset
.Ldrvinfo_error:
  cmp $-EOPNOTSUPP, %rax
  jne .Lfail_drvinfo

.Lquery_gset:
  movl $ETHTOOL_GSET, settings(%rip)
  lea settings(%rip), %rax
  mov %rax, ifreq+16(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $SIOCETHTOOL, %esi
  lea ifreq(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lgset_error
  cmpl $ETHTOOL_GSET, settings(%rip)
  jne .Lfail_gset_data
  jmp .Lquery_glink
.Lgset_error:
  cmp $-EOPNOTSUPP, %rax
  jne .Lfail_gset

.Lquery_glink:
  movl $ETHTOOL_GLINK, link_value(%rip)
  lea link_value(%rip), %rax
  mov %rax, ifreq+16(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $SIOCETHTOOL, %esi
  lea ifreq(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_glink
  cmpl $ETHTOOL_GLINK, link_value(%rip)
  jne .Lfail_glink_data
  cmpl $1, link_value+4(%rip)
  jne .Lfail_glink_data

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
.Lfail_drvinfo:     mov $2, %ebx; jmp .Lclose_failure
.Lfail_drvinfo_data: mov $3, %ebx; jmp .Lclose_failure
.Lfail_gset:        mov $4, %ebx; jmp .Lclose_failure
.Lfail_gset_data:   mov $5, %ebx; jmp .Lclose_failure
.Lfail_glink:       mov $6, %ebx; jmp .Lclose_failure
.Lfail_glink_data:  mov $7, %ebx; jmp .Lclose_failure
.Lfail_close:       mov $8, %edi; jmp .Lexit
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
  .ascii "network ethtool: fixed query structures pass\n"
success_end:

.section .data
.balign 8
ifreq:
  .ascii "lo"
  .zero 14
  .quad 0
  .zero 16
.balign 8
drvinfo:
  .long 0
  .zero 192
.balign 8
settings:
  .long 0
  .zero 40
.balign 8
link_value:
  .long 0
  .long 0

.section .note.GNU-stack,"",@progbits
