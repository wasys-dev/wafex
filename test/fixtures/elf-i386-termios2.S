# SPDX-License-Identifier: MIT
# Build with:
#   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
#     -Wl,-e,_start test/fixtures/elf-i386-termios2.S -o /tmp/elf-i386-termios2
# Run only in the isolated Linux/Wasm VM: this opens and configures its own PTY.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_ioctl, 54
.equ SYS_openat, 295
.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_NOCTTY, 0x100
.equ O_CLOEXEC, 0x80000
.equ TCGETS2, 0x802C542A
.equ TCSETS2, 0x402C542B
.equ TCSETSW2, 0x402C542C
.equ TCSETSF2, 0x402C542D
.equ CBAUD, 0x100f
.equ BOTHER, 0x1000
.equ BAUD, 123457

.section .rodata
.Lptmx_path:
  .asciz "/dev/ptmx"
.Lsuccess:
  .ascii "I386_TERMIOS2_BOTHER_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  movl $-1, .Lmaster_fd
  movl $0, .Loriginal_saved
  movl $0, .Lstatus

  # Use only this fixture's PTY master; no user terminal is touched.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %ebx
  lea .Lptmx_path, %ecx
  mov $(O_RDWR|O_NOCTTY|O_CLOEXEC), %edx
  xor %esi, %esi
  int $0x80
  test %eax, %eax
  js .Lfail_open
  mov %eax, .Lmaster_fd

  # TCGETS2 captures the 44-byte i386 kernel termios2 wire record.
  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCGETS2, %ecx
  lea .Loriginal, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_get_original
  movl $1, .Loriginal_saved

  # Preserve all existing properties and exercise the BOTHER speed fields.
  lea .Loriginal, %esi
  lea .Lrequested, %edi
  mov $44, %ecx
  cld
  rep movsb
  andl $~CBAUD, .Lrequested+8
  orl $BOTHER, .Lrequested+8
  movl $BAUD, .Lrequested+36
  movl $BAUD, .Lrequested+40

  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCSETS2, %ecx
  lea .Lrequested, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_set
  call .Lverify_bother
  test %eax, %eax
  jnz .Lfail_verify_set

  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCSETSW2, %ecx
  lea .Lrequested, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_set_wait
  call .Lverify_bother
  test %eax, %eax
  jnz .Lfail_verify_wait

  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCSETSF2, %ecx
  lea .Lrequested, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_set_flush
  call .Lverify_bother
  test %eax, %eax
  jnz .Lfail_verify_flush

  # Restore the exact initial settings before releasing the private PTY.
  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCSETS2, %ecx
  lea .Loriginal, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_restore
  movl $0, .Loriginal_saved

  mov $SYS_close, %eax
  mov .Lmaster_fd, %ebx
  int $0x80
  test %eax, %eax
  js .Lfail_close
  movl $-1, .Lmaster_fd

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $(.Lsuccess_end-.Lsuccess), %edx
  int $0x80
  cmp $(.Lsuccess_end-.Lsuccess), %eax
  jne .Lfail_write
  movl $7, .Lstatus
  jmp .Lexit

.Lverify_bother:
  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCGETS2, %ecx
  lea .Lobserved, %edx
  int $0x80
  test %eax, %eax
  js .Lverify_failed
  mov .Lobserved+8, %eax
  and $CBAUD, %eax
  cmp $BOTHER, %eax
  jne .Lverify_failed
  cmpl $BAUD, .Lobserved+36
  jne .Lverify_failed
  cmpl $BAUD, .Lobserved+40
  jne .Lverify_failed
  xor %eax, %eax
  ret
.Lverify_failed:
  mov $1, %eax
  ret

.Lfail_open:          movl $1, .Lstatus; jmp .Lcleanup
.Lfail_get_original:  movl $2, .Lstatus; jmp .Lcleanup
.Lfail_set:           movl $3, .Lstatus; jmp .Lcleanup
.Lfail_verify_set:    movl $4, .Lstatus; jmp .Lcleanup
.Lfail_set_wait:      movl $5, .Lstatus; jmp .Lcleanup
.Lfail_verify_wait:   movl $6, .Lstatus; jmp .Lcleanup
.Lfail_set_flush:     movl $7, .Lstatus; jmp .Lcleanup
.Lfail_verify_flush:  movl $8, .Lstatus; jmp .Lcleanup
.Lfail_restore:       movl $9, .Lstatus; jmp .Lcleanup
.Lfail_close:         movl $10, .Lstatus; jmp .Lcleanup
.Lfail_write:         movl $11, .Lstatus
.Lcleanup:
  cmpl $0, .Loriginal_saved
  je .Lcleanup_close
  cmpl $-1, .Lmaster_fd
  je .Lcleanup_close
  mov $SYS_ioctl, %eax
  mov .Lmaster_fd, %ebx
  mov $TCSETS2, %ecx
  lea .Loriginal, %edx
  int $0x80
.Lcleanup_close:
  cmpl $-1, .Lmaster_fd
  je .Lexit
  mov $SYS_close, %eax
  mov .Lmaster_fd, %ebx
  int $0x80
.Lexit:
  mov .Lstatus, %ebx
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .data
.balign 4
.Lmaster_fd:      .long -1
.Loriginal_saved: .long 0
.Lstatus:         .long 0

.section .bss
.balign 4
.Loriginal:       .zero 44
.Lrequested:      .zero 44
.Lobserved:       .zero 44

.section .note.GNU-stack,"",@progbits
