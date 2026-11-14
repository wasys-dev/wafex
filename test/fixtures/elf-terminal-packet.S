// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-terminal-packet.S \
//   -o /tmp/elf-terminal-packet

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_open, 2
.equ SYS_close, 3
.equ SYS_ioctl, 16
.equ SYS_exit, 60
.equ O_RDWR, 2
.equ O_NOCTTY, 0x100
.equ EFAULT, 14
.equ TIOCEXCL, 0x540C
.equ TIOCNXCL, 0x540D
.equ TIOCPKT, 0x5420
.equ TIOCGEXCL, 0x80045440
.equ TIOCGPTN, 0x80045430
.equ TIOCSPTLCK, 0x40045431

.section .rodata
.Lsuccess:
  .ascii "TERMINAL_PACKET_OK\n"
.Lsuccess_end:
.Lpacket_data:
  .ascii "pkt1"
.Lplain_data:
  .ascii "raw2"

.section .data
.balign 8
.Lslavepath:
  .ascii "/dev/pts/0000000000000000"
  .byte 0
.balign 4
.Lpty_number:
  .long 0
.Lexclusive:
  .long -1
.Lptyslave_lock:
  .long 0
.Lpacket_enable:
  .long 1
.Lpacket_disable:
  .long 0
.Lpacket_buffer:
  .space 8
.Lplain_buffer:
  .space 8

.section .text
.global _start
.type _start,@function
_start:
  // Open a private PTY master; never inspect or modify the inherited terminal.
  mov $SYS_open, %eax
  lea .Lptmx(%rip), %rdi
  mov $(O_RDWR|O_NOCTTY), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %r12d

  // Read its exclusive state, set it, observe it, clear it, then observe zero.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGEXCL, %esi
  lea .Lexclusive(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getexcl_initial
  cmpl $0, .Lexclusive(%rip)
  jne .Lfail_excl_initial_value

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCEXCL, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  test %rax, %rax
  jne .Lfail_setexcl

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGEXCL, %esi
  lea .Lexclusive(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getexcl_set
  cmpl $1, .Lexclusive(%rip)
  jne .Lfail_excl_set_value

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCNXCL, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  test %rax, %rax
  jne .Lfail_clearexcl

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGEXCL, %esi
  lea .Lexclusive(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getexcl_clear
  cmpl $0, .Lexclusive(%rip)
  jne .Lfail_excl_clear_value

  // Invalid output/input pointers are rejected after the PTY ioctl dispatch.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGEXCL, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_getexcl_fault

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCPKT, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_packet_fault

  // Unlock this PTY and build its /dev/pts/N path from the kernel-provided id.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPTN, %esi
  lea .Lpty_number(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getpty

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSPTLCK, %esi
  lea .Lptyslave_lock(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_unlockpty

  mov .Lpty_number(%rip), %eax
  lea .Lslavepath+24(%rip), %rdi
  xor %ecx, %ecx
.Lformat_digit:
  xor %edx, %edx
  mov $10, %r8d
  div %r8d
  add $'0', %dl
  mov %dl, (%rdi)
  dec %rdi
  inc %ecx
  test %eax, %eax
  jne .Lformat_digit
  lea 1(%rdi), %rsi
  lea .Lslavepath+9(%rip), %rdi
  rep movsb
  movb $0, (%rdi)

  mov $SYS_open, %eax
  lea .Lslavepath(%rip), %rdi
  mov $(O_RDWR|O_NOCTTY), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_open_slave
  mov %eax, %r13d

  // Both ends are open before setting exclusivity, so no external open is needed.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCEXCL, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_setexcl_live
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGEXCL, %esi
  lea .Lexclusive(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getexcl_live
  cmpl $1, .Lexclusive(%rip)
  jne .Lfail_excl_live_value
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCNXCL, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_clearexcl_live

  // TIOCPKT consumes a pointer to int. In packet mode normal reads on the
  // master carry a leading zero status byte; after disabling, that byte goes
  // away. This checks the actual PTY mode change, not just ioctl return codes.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCPKT, %esi
  lea .Lpacket_enable(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_packet_enable

  mov $SYS_write, %eax
  mov %r13d, %edi
  lea .Lpacket_data(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne .Lfail_packet_write

  mov $SYS_read, %eax
  mov %r12d, %edi
  lea .Lpacket_buffer(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $5, %rax
  jne .Lfail_packet_read
  cmpb $0, .Lpacket_buffer(%rip)
  jne .Lfail_packet_status
  cmpl $0x31746b70, .Lpacket_buffer+1(%rip) // "pkt1"
  jne .Lfail_packet_payload

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCPKT, %esi
  lea .Lpacket_disable(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_packet_disable

  mov $SYS_write, %eax
  mov %r13d, %edi
  lea .Lplain_data(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne .Lfail_plain_write

  mov $SYS_read, %eax
  mov %r12d, %edi
  lea .Lplain_buffer(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $4, %rax
  jne .Lfail_plain_read
  cmpl $0x32776172, .Lplain_buffer(%rip) // "raw2"
  jne .Lfail_plain_payload

  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_slave
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_master

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_success_write
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_open:                 mov $1, %edi; jmp .Lexit_fail
.Lfail_getexcl_initial:     mov $2, %edi; jmp .Lexit_fail
.Lfail_excl_initial_value:  mov $3, %edi; jmp .Lexit_fail
.Lfail_setexcl:              mov $4, %edi; jmp .Lexit_fail
.Lfail_getexcl_set:         mov $5, %edi; jmp .Lexit_fail
.Lfail_excl_set_value:      mov $6, %edi; jmp .Lexit_fail
.Lfail_clearexcl:           mov $7, %edi; jmp .Lexit_fail
.Lfail_getexcl_clear:       mov $8, %edi; jmp .Lexit_fail
.Lfail_excl_clear_value:    mov $9, %edi; jmp .Lexit_fail
.Lfail_getexcl_fault:       mov $10, %edi; jmp .Lexit_fail
.Lfail_packet_fault:        mov $11, %edi; jmp .Lexit_fail
.Lfail_getpty:              mov $12, %edi; jmp .Lexit_fail
.Lfail_unlockpty:           mov $13, %edi; jmp .Lexit_fail
.Lfail_open_slave:          mov $14, %edi; jmp .Lexit_fail
.Lfail_setexcl_live:        mov $15, %edi; jmp .Lexit_fail
.Lfail_getexcl_live:        mov $16, %edi; jmp .Lexit_fail
.Lfail_excl_live_value:     mov $17, %edi; jmp .Lexit_fail
.Lfail_clearexcl_live:      mov $18, %edi; jmp .Lexit_fail
.Lfail_packet_enable:       mov $19, %edi; jmp .Lexit_fail
.Lfail_packet_write:        mov $20, %edi; jmp .Lexit_fail
.Lfail_packet_read:         mov $21, %edi; jmp .Lexit_fail
.Lfail_packet_status:       mov $22, %edi; jmp .Lexit_fail
.Lfail_packet_payload:      mov $23, %edi; jmp .Lexit_fail
.Lfail_packet_disable:      mov $24, %edi; jmp .Lexit_fail
.Lfail_plain_write:         mov $25, %edi; jmp .Lexit_fail
.Lfail_plain_read:          mov $26, %edi; jmp .Lexit_fail
.Lfail_plain_payload:       mov $27, %edi; jmp .Lexit_fail
.Lfail_close_slave:         mov $28, %edi; jmp .Lexit_fail
.Lfail_close_master:        mov $29, %edi; jmp .Lexit_fail
.Lfail_success_write:       mov $30, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2

.section .rodata
.Lptmx:
  .asciz "/dev/ptmx"

