// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-tcp-saved-syn.S -o /tmp/elf-tcp-saved-syn
// Run only inside the isolated FEX VM. This creates a loopback TCP connection
// and checks TCP_SAVED_SYN's short-buffer, fault, consume, and reread behavior.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_socket, 41
.equ SYS_connect, 42
.equ SYS_accept, 43
.equ SYS_bind, 49
.equ SYS_listen, 50
.equ SYS_getsockname, 51
.equ SYS_setsockopt, 54
.equ SYS_getsockopt, 55
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_STREAM, 1
.equ SOCK_CLOEXEC, 0x80000
.equ IPPROTO_TCP, 6
.equ TCP_SAVE_SYN, 27
.equ TCP_SAVED_SYN, 28
.equ PROT_READ_WRITE, 3
.equ MAP_PRIVATE_ANONYMOUS, 0x22

.macro FAIL label, code
  mov $SYS_write, %eax
  mov $2, %edi
  lea \label(%rip), %rsi
  mov $(\label\()_end-\label), %edx
  syscall
  mov $SYS_exit, %eax
  mov $\code, %edi
  syscall
.endm

.macro CHECK_ZERO label, code
  test %rax, %rax
  jz .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

.macro CHECK_EQ expected, label, code
  cmp $\expected, %rax
  je .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

.macro CHECK_NEG errno_value, label, code
  cmp $-\errno_value, %rax
  je .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

_start:
  movl $-1, server_fd(%rip)
  movl $-1, client_fd(%rip)
  movl $-1, accepted_fd(%rip)

  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_STREAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_TCP, %edx
  syscall
  test %rax, %rax
  js .Lfail_server_socket
  mov %eax, server_fd(%rip)

  movl $1, save_syn_value(%rip)
  mov $SYS_setsockopt, %eax
  mov server_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVE_SYN, %edx
  lea save_syn_value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_ZERO save_syn_set_fail, 2

  movl $4, save_syn_length(%rip)
  mov $SYS_getsockopt, %eax
  mov server_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVE_SYN, %edx
  lea save_syn_result(%rip), %r10
  lea save_syn_length(%rip), %r8
  syscall
  CHECK_ZERO save_syn_get_fail, 3
  cmpl $4, save_syn_length(%rip)
  jne .Lfail_save_syn_length
  cmpl $1, save_syn_result(%rip)
  jne .Lfail_save_syn_value

  movl $3, save_syn_value(%rip)
  mov $SYS_setsockopt, %eax
  mov server_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVE_SYN, %edx
  lea save_syn_value(%rip), %r10
  mov $4, %r8d
  syscall
  CHECK_NEG 22, save_syn_invalid_fail, 5

  mov $SYS_bind, %eax
  mov server_fd(%rip), %edi
  lea server_address(%rip), %rsi
  mov $16, %edx
  syscall
  CHECK_ZERO bind_fail, 6

  movl $16, address_length(%rip)
  mov $SYS_getsockname, %eax
  mov server_fd(%rip), %edi
  lea server_address(%rip), %rsi
  lea address_length(%rip), %rdx
  syscall
  CHECK_ZERO getsockname_fail, 7
  cmpl $16, address_length(%rip)
  jne .Lfail_address_length

  mov $SYS_listen, %eax
  mov server_fd(%rip), %edi
  mov $4, %esi
  syscall
  CHECK_ZERO listen_fail, 8

  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_STREAM|SOCK_CLOEXEC), %esi
  mov $IPPROTO_TCP, %edx
  syscall
  test %rax, %rax
  js .Lfail_client_socket
  mov %eax, client_fd(%rip)

  mov $SYS_connect, %eax
  mov client_fd(%rip), %edi
  lea server_address(%rip), %rsi
  mov $16, %edx
  syscall
  CHECK_ZERO connect_fail, 9

  mov $SYS_accept, %eax
  mov server_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_accept
  mov %eax, accepted_fd(%rip)

  # A short buffer returns EINVAL and the required size without consuming the
  # saved SYN. It must not write any bytes to the short output buffer.
  movb $0xA5, short_buffer(%rip)
  movl $8, saved_syn_length(%rip)
  mov $SYS_getsockopt, %eax
  mov accepted_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVED_SYN, %edx
  lea short_buffer(%rip), %r10
  lea saved_syn_length(%rip), %r8
  syscall
  CHECK_NEG 22, saved_syn_short_fail, 10
  mov saved_syn_length(%rip), %eax
  cmp $8, %eax
  ja .Lok_short_length
  FAIL saved_syn_short_length_fail, 11
.Lok_short_length:
  cmpb $0xA5, short_buffer(%rip)
  je .Lok_short_buffer
  FAIL saved_syn_short_buffer_fail, 12
.Lok_short_buffer:

  # Create a known-unmapped guest range. The helper must reject this before
  # issuing the consuming getsockopt, so the next valid read still succeeds.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  cmp $-4095, %rax
  jae .Lfail_mmap
  mov %rax, unmapped_address(%rip)
  mov $SYS_munmap, %eax
  mov unmapped_address(%rip), %rdi
  mov $4096, %esi
  syscall
  CHECK_ZERO munmap_fail, 14

  mov saved_syn_length(%rip), %eax
  mov %eax, bad_buffer_length(%rip)
  mov $SYS_getsockopt, %eax
  mov accepted_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVED_SYN, %edx
  mov unmapped_address(%rip), %r10
  lea bad_buffer_length(%rip), %r8
  syscall
  CHECK_NEG 14, saved_syn_bad_buffer_fail, 15
  mov saved_syn_length(%rip), %eax
  cmp bad_buffer_length(%rip), %eax
  je .Lok_bad_buffer_retained
  FAIL saved_syn_bad_buffer_length_fail, 16
.Lok_bad_buffer_retained:

  # The valid call consumes exactly one saved SYN. Mode 1 starts at the IPv4
  # network header, so validate the IPv4 protocol and TCP SYN flag.
  movl $512, saved_syn_length(%rip)
  mov $SYS_getsockopt, %eax
  mov accepted_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVED_SYN, %edx
  lea saved_syn_buffer(%rip), %r10
  lea saved_syn_length(%rip), %r8
  syscall
  CHECK_ZERO saved_syn_read_fail, 17
  mov saved_syn_length(%rip), %eax
  cmp $40, %eax
  jae .Lok_saved_length_min
  FAIL saved_syn_length_min_fail, 18
.Lok_saved_length_min:
  cmp $512, %eax
  jbe .Lok_saved_length_max
  FAIL saved_syn_length_max_fail, 19
.Lok_saved_length_max:
  cmpb $4, saved_syn_buffer(%rip)
  jae .Lok_ip_version_atleast4
  FAIL saved_syn_ip_version_fail, 20
.Lok_ip_version_atleast4:
  movzbl saved_syn_buffer(%rip), %eax
  shr $4, %al
  cmp $4, %al
  je .Lok_ip_version
  FAIL saved_syn_ip_version_fail, 20
.Lok_ip_version:
  cmpb $6, saved_syn_buffer+9(%rip)
  je .Lok_protocol
  FAIL saved_syn_protocol_fail, 21
.Lok_protocol:
  movzbl saved_syn_buffer(%rip), %eax
  and $0x0f, %eax
  shl $2, %eax
  cmp $20, %eax
  jae .Lok_tcp_offset
  FAIL saved_syn_ihl_fail, 22
.Lok_tcp_offset:
  lea saved_syn_buffer(%rip), %rsi
  add %rax, %rsi
  testb $0x02, 13(%rsi)
  jnz .Lok_syn_flag
  FAIL saved_syn_flag_fail, 23
.Lok_syn_flag:

  # A consumed one-shot value is reported as an empty successful result.
  movl $512, saved_syn_length(%rip)
  mov $SYS_getsockopt, %eax
  mov accepted_fd(%rip), %edi
  mov $IPPROTO_TCP, %esi
  mov $TCP_SAVED_SYN, %edx
  lea saved_syn_buffer(%rip), %r10
  lea saved_syn_length(%rip), %r8
  syscall
  CHECK_ZERO saved_syn_reread_fail, 24
  cmpl $0, saved_syn_length(%rip)
  je .Lok_reread_empty
  FAIL saved_syn_reread_length_fail, 25
.Lok_reread_empty:

  mov $SYS_close, %eax
  mov accepted_fd(%rip), %edi
  syscall
  CHECK_ZERO close_fail, 26
  mov $SYS_close, %eax
  mov client_fd(%rip), %edi
  syscall
  CHECK_ZERO close_fail, 26
  mov $SYS_close, %eax
  mov server_fd(%rip), %edi
  syscall
  CHECK_ZERO close_fail, 26

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.Lfail_server_socket:
  FAIL server_socket_fail, 1
.Lfail_save_syn_length:
  FAIL save_syn_length_fail, 4
.Lfail_save_syn_value:
  FAIL save_syn_value_fail, 4
.Lfail_address_length:
  FAIL address_length_fail, 13
.Lfail_client_socket:
  FAIL client_socket_fail, 27
.Lfail_accept:
  FAIL accept_fail, 29
.Lfail_mmap:
  FAIL mmap_fail, 28
.size _start, .-_start

.section .rodata
server_socket_fail: .ascii "SERVER_SOCKET_FAIL\n"
server_socket_fail_end:
save_syn_set_fail: .ascii "SAVE_SYN_SET_FAIL\n"
save_syn_set_fail_end:
save_syn_get_fail: .ascii "SAVE_SYN_GET_FAIL\n"
save_syn_get_fail_end:
save_syn_length_fail: .ascii "SAVE_SYN_LENGTH_FAIL\n"
save_syn_length_fail_end:
save_syn_value_fail: .ascii "SAVE_SYN_VALUE_FAIL\n"
save_syn_value_fail_end:
save_syn_invalid_fail: .ascii "SAVE_SYN_INVALID_FAIL\n"
save_syn_invalid_fail_end:
bind_fail: .ascii "BIND_FAIL\n"
bind_fail_end:
getsockname_fail: .ascii "GETSOCKNAME_FAIL\n"
getsockname_fail_end:
address_length_fail: .ascii "ADDRESS_LENGTH_FAIL\n"
address_length_fail_end:
listen_fail: .ascii "LISTEN_FAIL\n"
listen_fail_end:
client_socket_fail: .ascii "CLIENT_SOCKET_FAIL\n"
client_socket_fail_end:
connect_fail: .ascii "CONNECT_FAIL\n"
connect_fail_end:
accept_fail: .ascii "ACCEPT_FAIL\n"
accept_fail_end:
saved_syn_short_fail: .ascii "SAVED_SYN_SHORT_FAIL\n"
saved_syn_short_fail_end:
saved_syn_short_length_fail: .ascii "SAVED_SYN_SHORT_LENGTH_FAIL\n"
saved_syn_short_length_fail_end:
saved_syn_short_buffer_fail: .ascii "SAVED_SYN_SHORT_BUFFER_FAIL\n"
saved_syn_short_buffer_fail_end:
mmap_fail: .ascii "MMAP_FAIL\n"
mmap_fail_end:
munmap_fail: .ascii "MUNMAP_FAIL\n"
munmap_fail_end:
saved_syn_bad_buffer_fail: .ascii "SAVED_SYN_BAD_BUFFER_FAIL\n"
saved_syn_bad_buffer_fail_end:
saved_syn_bad_buffer_length_fail: .ascii "SAVED_SYN_BAD_BUFFER_LENGTH_FAIL\n"
saved_syn_bad_buffer_length_fail_end:
saved_syn_read_fail: .ascii "SAVED_SYN_READ_FAIL\n"
saved_syn_read_fail_end:
saved_syn_length_min_fail: .ascii "SAVED_SYN_LENGTH_MIN_FAIL\n"
saved_syn_length_min_fail_end:
saved_syn_length_max_fail: .ascii "SAVED_SYN_LENGTH_MAX_FAIL\n"
saved_syn_length_max_fail_end:
saved_syn_ip_version_fail: .ascii "SAVED_SYN_IP_VERSION_FAIL\n"
saved_syn_ip_version_fail_end:
saved_syn_protocol_fail: .ascii "SAVED_SYN_PROTOCOL_FAIL\n"
saved_syn_protocol_fail_end:
saved_syn_ihl_fail: .ascii "SAVED_SYN_IHL_FAIL\n"
saved_syn_ihl_fail_end:
saved_syn_flag_fail: .ascii "SAVED_SYN_FLAG_FAIL\n"
saved_syn_flag_fail_end:
saved_syn_reread_fail: .ascii "SAVED_SYN_REREAD_FAIL\n"
saved_syn_reread_fail_end:
saved_syn_reread_length_fail: .ascii "SAVED_SYN_REREAD_LENGTH_FAIL\n"
saved_syn_reread_length_fail_end:
close_fail: .ascii "CLOSE_FAIL\n"
close_fail_end:
success: .ascii "TCP_SAVED_SYN_OK\n"
success_end:

.section .data
.balign 8
server_fd: .long 0
client_fd: .long 0
accepted_fd: .long 0
save_syn_value: .long 0
save_syn_length: .long 0
save_syn_result: .long 0
address_length: .long 0
server_address:
  .short AF_INET
  .byte 0, 0
  .byte 127, 0, 0, 1
  .quad 0
saved_syn_length: .long 0
bad_buffer_length: .long 0
unmapped_address: .quad 0
.balign 16
short_buffer: .space 8
.balign 16
saved_syn_buffer: .space 512
