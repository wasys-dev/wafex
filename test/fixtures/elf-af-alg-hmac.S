// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-af-alg-hmac.S -o /tmp/elf-af-alg-hmac
// Run only in the isolated Linux/FEX VM; AF_ALG availability is kernel-config
// dependent. The failure token identifies the syscall stage.
.global _start
.type _start,@function

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_socket, 41
.equ SYS_bind, 49
.equ SYS_accept, 43
.equ SYS_setsockopt, 54
.equ SYS_exit, 60

.equ AF_ALG, 38
.equ SOCK_SEQPACKET, 5
.equ SOCK_CLOEXEC, 0x80000
.equ SOL_ALG, 279
.equ ALG_SET_KEY, 1
.equ ALG_SET_AEAD_AUTHSIZE, 5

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

.macro CHECK_NONNEG label, code
  test %rax, %rax
  jns .Lok_\@
  FAIL \label, \code
.Lok_\@:
.endm

_start:
  mov $SYS_socket, %eax
  mov $AF_ALG, %edi
  mov $(SOCK_SEQPACKET | SOCK_CLOEXEC), %esi
  xor %edx, %edx
  syscall
  CHECK_NONNEG afalg_socket_fail, 1
  mov %eax, listener_fd(%rip)

  mov $SYS_bind, %eax
  mov listener_fd(%rip), %edi
  lea alg_address(%rip), %rsi
  mov $88, %edx
  syscall
  CHECK_ZERO afalg_bind_fail, 2

  // HMAC is not an AEAD algorithm. Passing a null optval with an authsize
  // encoded in optlen must reach AF_ALG's unsupported-setauthsize
  // ENOPROTOOPT path, without the adapter trying to read that pointer.
  mov $SYS_setsockopt, %eax
  mov listener_fd(%rip), %edi
  mov $SOL_ALG, %esi
  mov $ALG_SET_AEAD_AUTHSIZE, %edx
  xor %r10d, %r10d
  mov $16, %r8d
  syscall
  CHECK_EQ -92, afalg_authsize_fail, 3

  mov $SYS_setsockopt, %eax
  mov listener_fd(%rip), %edi
  mov $SOL_ALG, %esi
  mov $ALG_SET_KEY, %edx
  lea binary_key(%rip), %r10
  mov $5, %r8d
  syscall
  CHECK_ZERO afalg_setkey_fail, 4

  mov $SYS_accept, %eax
  mov listener_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  CHECK_NONNEG afalg_accept_fail, 5
  mov %eax, operation_fd(%rip)

  mov $SYS_write, %eax
  mov operation_fd(%rip), %edi
  lea message(%rip), %rsi
  mov $message_end-message, %edx
  syscall
  CHECK_EQ message_end-message, afalg_write_fail, 6

  mov $SYS_read, %eax
  mov operation_fd(%rip), %edi
  lea actual_digest(%rip), %rsi
  mov $32, %edx
  syscall
  CHECK_EQ 32, afalg_read_fail, 7

  lea actual_digest(%rip), %rsi
  lea expected_digest(%rip), %rdi
  mov $32, %ecx
  repe cmpsb
  jne .Ldigest_mismatch

  mov $SYS_close, %eax
  mov operation_fd(%rip), %edi
  syscall
  mov $SYS_close, %eax
  mov listener_fd(%rip), %edi
  syscall

  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_end-success_token, %edx
  syscall
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.Ldigest_mismatch:
  FAIL afalg_digest_fail, 8

.section .data
.balign 8
listener_fd: .long -1
operation_fd: .long -1
.section .rodata
.balign 8
alg_address:
  .short AF_ALG
  .ascii "hash"
  .zero 10
  .long 0, 0
  .ascii "hmac(sha256)"
  .zero 52
binary_key:
  .byte 0x00, 0x01, 0x02, 0x00, 0xff
message:
  .ascii "FEX AF_ALG\n"
message_end:
expected_digest:
  .byte 0xe9, 0x5e, 0xe3, 0xa2, 0x46, 0xab, 0x64, 0x14
  .byte 0xb3, 0xf2, 0x86, 0xd9, 0x3e, 0xa8, 0x8e, 0x95
  .byte 0x6a, 0x4f, 0xf8, 0x86, 0x33, 0x8b, 0xb9, 0xc7
  .byte 0x0f, 0x8f, 0xbd, 0x92, 0x78, 0x88, 0x77, 0xbf
success_token:
  .ascii "AFALG_HMAC_OK\n"
success_token_end:
afalg_socket_fail:
  .ascii "AFALG_SOCKET_FAIL\n"
afalg_socket_fail_end:
afalg_bind_fail:
  .ascii "AFALG_BIND_FAIL\n"
afalg_bind_fail_end:
afalg_authsize_fail:
  .ascii "AFALG_AUTHSIZE_FAIL\n"
afalg_authsize_fail_end:
afalg_setkey_fail:
  .ascii "AFALG_SETKEY_FAIL\n"
afalg_setkey_fail_end:
afalg_accept_fail:
  .ascii "AFALG_ACCEPT_FAIL\n"
afalg_accept_fail_end:
afalg_write_fail:
  .ascii "AFALG_WRITE_FAIL\n"
afalg_write_fail_end:
afalg_read_fail:
  .ascii "AFALG_READ_FAIL\n"
afalg_read_fail_end:
afalg_digest_fail:
  .ascii "AFALG_DIGEST_FAIL\n"
afalg_digest_fail_end:
.section .bss
.balign 8
actual_digest:
  .zero 32
.section .note.GNU-stack,"",@progbits
