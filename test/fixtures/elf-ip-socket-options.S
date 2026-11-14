// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-ip-socket-options.S -o /tmp/elf-ip-socket-options && /tmp/elf-ip-socket-options
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_exit, 60

.equ AF_INET, 2
.equ AF_INET6, 10
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_IP, 0
.equ IPPROTO_UDP, 17
.equ IPPROTO_IPV6, 41
.equ IP_TOS, 1
.equ IP_TTL, 2
.equ IP_PKTINFO, 8
.equ IP_RECVTTL, 12
.equ IPV6_UNICAST_HOPS, 16
.equ IPV6_V6ONLY, 26
.equ IPV6_RECVPKTINFO, 49
.equ IPV6_RECVHOPLIMIT, 51

.section .text
_start:
  movl $-1, ipv4_fd(%rip)
  movl $-1, ipv6_fd(%rip)

  mov $SYS_socket, %eax
  mov $AF_INET, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_ipv4_socket
  mov %eax, ipv4_fd(%rip)

  # IP_TTL accepts both a one-byte and a four-byte value. A zero-length
  # pointer must not be read; Linux rejects the missing TTL byte with EINVAL.
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TTL, %edx
  mov $1, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-22, %rax
  jne .Lfail_ipv4_ttl_zero

  movb $37, ip4_ttl_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TTL, %edx
  lea ip4_ttl_value(%rip), %r10
  mov $1, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_ttl_byte

  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TTL, %edx
  lea ip4_ttl_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_ttl_byte_get
  cmpb $37, ip4_ttl_out(%rip)
  jne .Lfail_ipv4_ttl_byte_value
  cmpl $1, optlen(%rip)
  jne .Lfail_ipv4_ttl_byte_len

  movl $61, ip4_ttl_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TTL, %edx
  lea ip4_ttl_value(%rip), %r10
  mov $4, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_ttl_int

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TTL, %edx
  lea ip4_ttl_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_ttl_int_get
  cmpl $61, ip4_ttl_out(%rip)
  jne .Lfail_ipv4_ttl_int_value
  cmpl $4, optlen(%rip)
  jne .Lfail_ipv4_ttl_int_len

  # IPv4 short integer setters consume only the first byte when optlen is
  # between one and three. The low byte of 0x11223344 is 0x44 on x86-64.
  movl $0x11223344, ip4_tos_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TOS, %edx
  lea ip4_tos_value(%rip), %r10
  mov $3, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_tos

  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_TOS, %edx
  lea ip4_tos_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_tos_get
  cmpb $0x44, ip4_tos_out(%rip)
  jne .Lfail_ipv4_tos_value
  cmpl $1, optlen(%rip)
  jne .Lfail_ipv4_tos_len

  # Zero-length IP_PKTINFO sets false without reading optval. A one-byte
  # value then enables it; the getter preserves Linux's one-byte short result.
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_PKTINFO, %edx
  mov $1, %r10d
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_pktinfo_zero

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_PKTINFO, %edx
  lea ip4_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_pktinfo_zero_get
  cmpl $0, ip4_option_out(%rip)
  jne .Lfail_ipv4_pktinfo_zero_value

  movb $1, ip4_bool_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_PKTINFO, %edx
  lea ip4_bool_value(%rip), %r10
  mov $1, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_pktinfo_one

  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_PKTINFO, %edx
  lea ip4_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_pktinfo_one_get
  cmpb $1, ip4_option_out(%rip)
  jne .Lfail_ipv4_pktinfo_one_value
  cmpl $1, optlen(%rip)
  jne .Lfail_ipv4_pktinfo_one_len

  # Repeating the zero-length form disables it without reading the invalid
  # optval pointer.
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_PKTINFO, %edx
  mov $1, %r10d
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_pktinfo_zero_clear

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_PKTINFO, %edx
  lea ip4_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_pktinfo_zero_clear_get
  cmpl $0, ip4_option_out(%rip)
  jne .Lfail_ipv4_pktinfo_zero_clear_value

  movb $1, ip4_bool_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_RECVTTL, %edx
  lea ip4_bool_value(%rip), %r10
  mov $1, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_recvttl

  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv4_fd(%rip), %edi
  mov $IPPROTO_IP, %esi
  mov $IP_RECVTTL, %edx
  lea ip4_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_recvttl_get
  cmpb $1, ip4_option_out(%rip)
  jne .Lfail_ipv4_recvttl_value
  cmpl $1, optlen(%rip)
  jne .Lfail_ipv4_recvttl_len

  mov $SYS_socket, %eax
  mov $AF_INET6, %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_UDP, %edx
  syscall
  test %rax, %rax
  js .Lfail_ipv6_socket
  mov %eax, ipv6_fd(%rip)

  movl $1, ipv6_int_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_V6ONLY, %edx
  lea ipv6_int_value(%rip), %r10
  mov $4, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_v6only

  movl $1, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_V6ONLY, %edx
  lea ipv6_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_v6only_get
  cmpb $1, ipv6_option_out(%rip)
  jne .Lfail_ipv6_v6only_value
  cmpl $1, optlen(%rip)
  jne .Lfail_ipv6_v6only_len

  # IPv6 uses a required 4-byte integer, but a NULL optval means zero.
  mov $SYS_setsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVPKTINFO, %edx
  xor %r10d, %r10d
  mov $4, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_pktinfo_null

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVPKTINFO, %edx
  lea ipv6_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_pktinfo_null_get
  cmpl $0, ipv6_option_out(%rip)
  jne .Lfail_ipv6_pktinfo_null_value

  movl $1, ipv6_int_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVPKTINFO, %edx
  lea ipv6_int_value(%rip), %r10
  mov $4, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_pktinfo_one

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVPKTINFO, %edx
  lea ipv6_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_pktinfo_one_get
  cmpl $1, ipv6_option_out(%rip)
  jne .Lfail_ipv6_pktinfo_one_value

  movl $37, ipv6_int_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_UNICAST_HOPS, %edx
  lea ipv6_int_value(%rip), %r10
  mov $4, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_hops

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_UNICAST_HOPS, %edx
  lea ipv6_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_hops_get
  cmpl $37, ipv6_option_out(%rip)
  jne .Lfail_ipv6_hops_value

  movl $1, ipv6_int_value(%rip)
  mov $SYS_setsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVHOPLIMIT, %edx
  lea ipv6_int_value(%rip), %r10
  mov $4, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_hoplimit

  movl $4, optlen(%rip)
  mov $SYS_getsockopt, %eax
  mov ipv6_fd(%rip), %edi
  mov $IPPROTO_IPV6, %esi
  mov $IPV6_RECVHOPLIMIT, %edx
  lea ipv6_option_out(%rip), %r10
  lea optlen(%rip), %r8
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_hoplimit_get
  cmpl $1, ipv6_option_out(%rip)
  jne .Lfail_ipv6_hoplimit_value

  mov $SYS_close, %eax
  mov ipv4_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_ipv4_close
  movl $-1, ipv4_fd(%rip)

  mov $SYS_close, %eax
  mov ipv6_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_ipv6_close
  movl $-1, ipv6_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_ipv4_socket:             mov $1, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_zero:           mov $2, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_byte:           mov $3, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_byte_get:       mov $4, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_byte_value:      mov $5, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_byte_len:        mov $6, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_int:            mov $8, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_int_get:        mov $9, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_int_value:      mov $10, %r12d; jmp .Lcleanup
.Lfail_ipv4_ttl_int_len:        mov $11, %r12d; jmp .Lcleanup
.Lfail_ipv4_tos:                mov $12, %r12d; jmp .Lcleanup
.Lfail_ipv4_tos_get:            mov $13, %r12d; jmp .Lcleanup
.Lfail_ipv4_tos_value:          mov $14, %r12d; jmp .Lcleanup
.Lfail_ipv4_tos_len:            mov $15, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_zero:       mov $16, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_zero_get:   mov $17, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_zero_value: mov $18, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_one:        mov $19, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_one_get:    mov $20, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_one_value:  mov $21, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_one_len:    mov $22, %r12d; jmp .Lcleanup
.Lfail_ipv4_recvttl:            mov $23, %r12d; jmp .Lcleanup
.Lfail_ipv4_recvttl_get:        mov $24, %r12d; jmp .Lcleanup
.Lfail_ipv4_recvttl_value:      mov $25, %r12d; jmp .Lcleanup
.Lfail_ipv4_recvttl_len:        mov $26, %r12d; jmp .Lcleanup
.Lfail_ipv6_socket:             mov $27, %r12d; jmp .Lcleanup
.Lfail_ipv6_v6only:             mov $28, %r12d; jmp .Lcleanup
.Lfail_ipv6_v6only_get:         mov $29, %r12d; jmp .Lcleanup
.Lfail_ipv6_v6only_value:       mov $30, %r12d; jmp .Lcleanup
.Lfail_ipv6_v6only_len:         mov $31, %r12d; jmp .Lcleanup
.Lfail_ipv6_pktinfo_null:       mov $32, %r12d; jmp .Lcleanup
.Lfail_ipv6_pktinfo_null_get:   mov $33, %r12d; jmp .Lcleanup
.Lfail_ipv6_pktinfo_null_value: mov $34, %r12d; jmp .Lcleanup
.Lfail_ipv6_pktinfo_one:        mov $35, %r12d; jmp .Lcleanup
.Lfail_ipv6_pktinfo_one_get:    mov $36, %r12d; jmp .Lcleanup
.Lfail_ipv6_pktinfo_one_value:  mov $37, %r12d; jmp .Lcleanup
.Lfail_ipv6_hops:               mov $38, %r12d; jmp .Lcleanup
.Lfail_ipv6_hops_get:           mov $39, %r12d; jmp .Lcleanup
.Lfail_ipv6_hops_value:         mov $40, %r12d; jmp .Lcleanup
.Lfail_ipv6_hoplimit:           mov $41, %r12d; jmp .Lcleanup
.Lfail_ipv6_hoplimit_get:       mov $42, %r12d; jmp .Lcleanup
.Lfail_ipv6_hoplimit_value:     mov $43, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_zero_clear:       mov $46, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_zero_clear_get:   mov $47, %r12d; jmp .Lcleanup
.Lfail_ipv4_pktinfo_zero_clear_value: mov $48, %r12d; jmp .Lcleanup
.Lfail_ipv4_close:              mov $44, %r12d; jmp .Lcleanup
.Lfail_ipv6_close:              mov $45, %r12d
.Lcleanup:
  mov ipv4_fd(%rip), %edi
  test %edi, %edi
  js .Lcleanup_ipv6
  mov $SYS_close, %eax
  syscall
.Lcleanup_ipv6:
  mov ipv6_fd(%rip), %edi
  test %edi, %edi
  js .Lexit_status
  mov $SYS_close, %eax
  syscall
.Lexit_status:
  mov %r12d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
success:
  .ascii "IP socket options: IPv4 and IPv6 scalar values pass\n"
success_end:

.section .data
.balign 8
ipv4_fd:
  .long -1
ipv6_fd:
  .long -1
optlen:
  .long 0
ip4_ttl_value:
  .long 0
ip4_ttl_out:
  .long 0
ip4_tos_value:
  .long 0
ip4_tos_out:
  .long 0
ip4_bool_value:
  .byte 0
  .zero 3
ip4_option_out:
  .long 0
ipv6_int_value:
  .long 0
ipv6_option_out:
  .long 0

.section .note.GNU-stack,"",@progbits
