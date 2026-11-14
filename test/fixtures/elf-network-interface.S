// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-network-interface.S -o /tmp/elf-network-interface && /tmp/elf-network-interface
.global _start
.type _start,@function

.equ SYS_socket, 41
.equ SYS_ioctl, 16
.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM_CLOEXEC, 0x80002
.equ SIOCGIFNAME, 0x8910
.equ SIOCGIFFLAGS, 0x8913
.equ SIOCGIFADDR, 0x8915
.equ SIOCGIFDSTADDR, 0x8917
.equ SIOCGIFBRDADDR, 0x8919
.equ SIOCGIFNETMASK, 0x891b
.equ SIOCGIFMETRIC, 0x891d
.equ SIOCGIFMTU, 0x8921
.equ SIOCGIFHWADDR, 0x8927
.equ SIOCGIFINDEX, 0x8933
.equ SIOCGIFTXQLEN, 0x8942
.equ IFF_LOOPBACK, 0x8

.macro IOCTL_IFREQ command, failure
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $\command, %esi
  lea ifreq(%rip), %rdx
  syscall
  test %rax, %rax
  js \failure
.endm

.section .text
_start:
  # A datagram socket is sufficient for these read-only interface queries.
  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $SOCK_DGRAM_CLOEXEC, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, %r12d

  IOCTL_IFREQ SIOCGIFINDEX, .Lfail_index
  cmpl $0, ifreq+16(%rip)
  jle .Lfail_index

  # Resolve the returned index back to its interface name.
  IOCTL_IFREQ SIOCGIFNAME, .Lfail_name
  cmpl $0x00006f6c, ifreq(%rip) # "lo\0\0"
  jne .Lfail_name

  IOCTL_IFREQ SIOCGIFMTU, .Lfail_mtu
  cmpl $0, ifreq+16(%rip)
  jle .Lfail_mtu

  IOCTL_IFREQ SIOCGIFFLAGS, .Lfail_flags
  testw $IFF_LOOPBACK, ifreq+16(%rip)
  jz .Lfail_flags

  IOCTL_IFREQ SIOCGIFMETRIC, .Lfail_metric
  IOCTL_IFREQ SIOCGIFTXQLEN, .Lfail_txqlen
  IOCTL_IFREQ SIOCGIFHWADDR, .Lfail_hwaddr

  IOCTL_IFREQ SIOCGIFNETMASK, .Lfail_netmask
  cmpw $AF_INET, ifreq+16(%rip)
  jne .Lfail_netmask
  IOCTL_IFREQ SIOCGIFBRDADDR, .Lfail_broadcast
  cmpw $AF_INET, ifreq+16(%rip)
  jne .Lfail_broadcast
  IOCTL_IFREQ SIOCGIFDSTADDR, .Lfail_destination
  cmpw $AF_INET, ifreq+16(%rip)
  jne .Lfail_destination

  IOCTL_IFREQ SIOCGIFADDR, .Lfail_address
  cmpw $AF_INET, ifreq+16(%rip)
  jne .Lfail_address
  cmpl $0x0100007f, ifreq+20(%rip) # 127.0.0.1 in network byte order
  jne .Lfail_address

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

.Lfail_socket:  mov $1, %edi; jmp .Lexit
.Lfail_index:   mov $2, %ebx; jmp .Lclose_failure
.Lfail_mtu:     mov $3, %ebx; jmp .Lclose_failure
.Lfail_flags:   mov $4, %ebx; jmp .Lclose_failure
.Lfail_address: mov $5, %ebx; jmp .Lclose_failure
.Lfail_close:   mov $6, %edi; jmp .Lexit
.Lfail_name:        mov $7, %ebx; jmp .Lclose_failure
.Lfail_metric:      mov $8, %ebx; jmp .Lclose_failure
.Lfail_txqlen:      mov $9, %ebx; jmp .Lclose_failure
.Lfail_hwaddr:      mov $10, %ebx; jmp .Lclose_failure
.Lfail_netmask:     mov $11, %ebx; jmp .Lclose_failure
.Lfail_broadcast:   mov $12, %ebx; jmp .Lclose_failure
.Lfail_destination: mov $13, %ebx; jmp .Lclose_failure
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
  .ascii "network interface: lo getters pass\n"
success_end:

.section .data
.balign 8
ifreq:
  .ascii "lo"
  .zero 14
  .zero 24

.section .note.GNU-stack,"",@progbits
