// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-socket-cookie.S -o /tmp/elf-socket-cookie
// Run only inside the isolated FEX VM.
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_socket, 41
.equ SYS_getsockopt, 55
.equ SYS_exit, 60
.equ AF_INET, 2
.equ SOCK_DGRAM, 2
.equ SOCK_CLOEXEC, 0x80000
.equ SOL_SOCKET, 1
.equ SO_COOKIE, 57
.equ SO_NETNS_COOKIE, 71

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

.macro GETOPT option, value, length, label, code
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $\option, %edx
  lea \value(%rip), %r10
  lea \length(%rip), %r8
  syscall
  CHECK_ZERO \label, \code
.endm

_start:
  movl $-1, socket_fd(%rip)
  mov $SYS_socket, %eax
  mov $(AF_INET), %edi
  mov $(SOCK_DGRAM|SOCK_CLOEXEC), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_socket
  mov %eax, socket_fd(%rip)

  movl $8, cookie_length_a(%rip)
  GETOPT SO_COOKIE, cookie_a, cookie_length_a, cookie_get_fail, 2
  cmpl $8, cookie_length_a(%rip)
  jne .Lfail_cookie_length

  # SO_COOKIE accepts a larger optlen but writes only its eight-byte value
  # and reports the actual length.
  movl $16, cookie_length_b(%rip)
  GETOPT SO_COOKIE, cookie_b, cookie_length_b, cookie_get_wide_fail, 4
  cmpl $8, cookie_length_b(%rip)
  jne .Lfail_cookie_wide_length
  mov cookie_a(%rip), %rax
  cmp cookie_b(%rip), %rax
  jne .Lfail_cookie_stability
  movabs $0xfeedfacecafebeef, %rax
  cmp cookie_b+8(%rip), %rax
  jne .Lfail_cookie_overcopy

  movl $8, netns_length_a(%rip)
  GETOPT SO_NETNS_COOKIE, netns_a, netns_length_a, netns_get_fail, 9
  cmpl $8, netns_length_a(%rip)
  jne .Lfail_netns_length
  movl $8, netns_length_b(%rip)
  GETOPT SO_NETNS_COOKIE, netns_b, netns_length_b, netns_get_again_fail, 11
  mov netns_a(%rip), %rax
  cmp netns_b(%rip), %rax
  jne .Lfail_netns_stability

  # Both invalid lengths are rejected before the output pointer is touched.
  movl $4, cookie_length_short(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_COOKIE, %edx
  movabs $-1, %r10
  lea cookie_length_short(%rip), %r8
  syscall
  CHECK_EQ -22, cookie_short_length_fail, 13
  cmpl $4, cookie_length_short(%rip)
  jne .Lfail_cookie_short_length_written

  movl $16, netns_length_long(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_NETNS_COOKIE, %edx
  movabs $-1, %r10
  lea netns_length_long(%rip), %r8
  syscall
  CHECK_EQ -22, netns_long_length_fail, 15
  cmpl $16, netns_length_long(%rip)
  jne .Lfail_netns_long_length_written

  # With a valid size, optval is copied before optlen; an output fault leaves
  # the original optlen untouched.
  movl $8, cookie_length_fault(%rip)
  mov $SYS_getsockopt, %eax
  mov socket_fd(%rip), %edi
  mov $SOL_SOCKET, %esi
  mov $SO_COOKIE, %edx
  movabs $-1, %r10
  lea cookie_length_fault(%rip), %r8
  syscall
  CHECK_EQ -14, cookie_output_fault_fail, 17
  cmpl $8, cookie_length_fault(%rip)
  jne .Lfail_cookie_fault_length_written

  mov $SYS_close, %eax
  mov socket_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, socket_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_socket:
  FAIL socket_fail, 1
.Lfail_cookie_length:
  FAIL cookie_length_fail, 3
.Lfail_cookie_wide_length:
  FAIL cookie_wide_length_fail, 5
.Lfail_cookie_stability:
  FAIL cookie_stability_fail, 6
.Lfail_cookie_overcopy:
  FAIL cookie_overcopy_fail, 7
.Lfail_netns_length:
  FAIL netns_length_fail, 8
.Lfail_netns_stability:
  FAIL netns_stability_fail, 12
.Lfail_cookie_short_length_written:
  FAIL cookie_short_length_written_fail, 14
.Lfail_netns_long_length_written:
  FAIL netns_long_length_written_fail, 16
.Lfail_cookie_fault_length_written:
  FAIL cookie_fault_length_written_fail, 18
.Lfail_close:
  FAIL close_fail, 19
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
socket_fail: .ascii "SOCKET_FAIL\n"
socket_fail_end:
cookie_get_fail: .ascii "COOKIE_GET_FAIL\n"
cookie_get_fail_end:
cookie_length_fail: .ascii "COOKIE_LENGTH_FAIL\n"
cookie_length_fail_end:
cookie_get_wide_fail: .ascii "COOKIE_GET_WIDE_FAIL\n"
cookie_get_wide_fail_end:
cookie_wide_length_fail: .ascii "COOKIE_WIDE_LENGTH_FAIL\n"
cookie_wide_length_fail_end:
cookie_stability_fail: .ascii "COOKIE_STABILITY_FAIL\n"
cookie_stability_fail_end:
cookie_overcopy_fail: .ascii "COOKIE_OVERCOPY_FAIL\n"
cookie_overcopy_fail_end:
netns_get_fail: .ascii "NETNS_GET_FAIL\n"
netns_get_fail_end:
netns_length_fail: .ascii "NETNS_LENGTH_FAIL\n"
netns_length_fail_end:
netns_get_again_fail: .ascii "NETNS_GET_AGAIN_FAIL\n"
netns_get_again_fail_end:
netns_stability_fail: .ascii "NETNS_STABILITY_FAIL\n"
netns_stability_fail_end:
cookie_short_length_fail: .ascii "COOKIE_SHORT_LENGTH_FAIL\n"
cookie_short_length_fail_end:
cookie_short_length_written_fail: .ascii "COOKIE_SHORT_LENGTH_WRITTEN_FAIL\n"
cookie_short_length_written_fail_end:
netns_long_length_fail: .ascii "NETNS_LONG_LENGTH_FAIL\n"
netns_long_length_fail_end:
netns_long_length_written_fail: .ascii "NETNS_LONG_LENGTH_WRITTEN_FAIL\n"
netns_long_length_written_fail_end:
cookie_output_fault_fail: .ascii "COOKIE_OUTPUT_FAULT_FAIL\n"
cookie_output_fault_fail_end:
cookie_fault_length_written_fail: .ascii "COOKIE_FAULT_LENGTH_WRITTEN_FAIL\n"
cookie_fault_length_written_fail_end:
close_fail: .ascii "CLOSE_FAIL\n"
close_fail_end:
success: .ascii "SOCKET_COOKIE_OPTIONS_OK\n"
success_end:

.section .data
.balign 8
socket_fd: .long -1
cookie_a: .quad 0
cookie_length_a: .long 0
cookie_b: .quad 0
  .quad 0xfeedfacecafebeef
cookie_length_b: .long 0
netns_a: .quad 0
netns_length_a: .long 0
netns_b: .quad 0
netns_length_b: .long 0
cookie_length_short: .long 0
netns_length_long: .long 0
cookie_length_fault: .long 0

.section .note.GNU-stack,"",@progbits
