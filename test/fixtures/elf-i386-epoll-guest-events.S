# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-epoll-guest-events.S \
#   -o /tmp/elf-i386-epoll-guest-events
# Exercises the 12-byte i386 epoll_event layout through wait, pwait, and
# pwait2. In particular, data is a full 64-bit value and pwait2 uses the
# kernel's 64-bit __kernel_timespec despite the 32-bit guest ABI.

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_pipe, 42
.equ SYS_epoll_create1, 329
.equ SYS_epoll_ctl, 255
.equ SYS_epoll_wait, 256
.equ SYS_epoll_pwait, 319
.equ SYS_epoll_pwait2, 441

.section .rodata
.Lsuccess:
  .ascii "I386_EPOLL_OK\n"
.Lbyte:
  .byte 0x5a

.section .bss
.align 4
.Lpipe_fds:
  .skip 8
.Lepfd:
  .skip 4
.Linput_event:
  .skip 12
.Loutput_event:
  .skip 12
.Lmask:
  .quad 0
.Ltimeout64:
  .quad 0
  .quad 0
.Ldrain:
  .skip 1

.section .text
.globl _start
.type _start,@function
_start:
  # Create the epoll instance and pipe.
  mov $SYS_epoll_create1, %eax
  xor %ebx, %ebx
  int $0x80
  test %eax, %eax
  js .Lfail_create
  mov %eax, .Lepfd

  mov $SYS_pipe, %eax
  mov $.Lpipe_fds, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_pipe

  # epoll_event32 is packed: u32 events followed by u64 data at byte 4.
  movl $1, .Linput_event
  movl $0x55667788, .Linput_event+4
  movl $0x11223344, .Linput_event+8
  mov $SYS_epoll_ctl, %eax
  mov .Lepfd, %ebx
  mov $1, %ecx
  mov .Lpipe_fds, %edx
  mov $.Linput_event, %esi
  int $0x80
  test %eax, %eax
  jne .Lfail_ctl

  # epoll_wait returns a ready event with all eight data bytes preserved.
  call .Lwrite_pipe
  mov $SYS_epoll_wait, %eax
  mov .Lepfd, %ebx
  mov $.Loutput_event, %ecx
  mov $1, %edx
  xor %esi, %esi
  int $0x80
  cmp $1, %eax
  jne .Lfail_wait_ready
  call .Lcheck_event
  call .Ldrain_pipe

  # The same entrypoint returns zero on a finite timeout after draining.
  mov $SYS_epoll_wait, %eax
  mov .Lepfd, %ebx
  mov $.Loutput_event, %ecx
  mov $1, %edx
  mov $1, %esi
  int $0x80
  test %eax, %eax
  jne .Lfail_wait_timeout

  # epoll_pwait copies the 8-byte 32-bit Linux kernel signal mask.
  call .Lwrite_pipe
  mov $SYS_epoll_pwait, %eax
  mov .Lepfd, %ebx
  mov $.Loutput_event, %ecx
  mov $1, %edx
  xor %esi, %esi
  mov $.Lmask, %edi
  mov $8, %ebp
  int $0x80
  cmp $1, %eax
  jne .Lfail_pwait_ready
  call .Lcheck_event
  call .Ldrain_pipe

  mov $SYS_epoll_pwait, %eax
  mov .Lepfd, %ebx
  mov $.Loutput_event, %ecx
  mov $1, %edx
  mov $1, %esi
  xor %edi, %edi
  mov $8, %ebp
  int $0x80
  test %eax, %eax
  jne .Lfail_pwait_timeout

  # epoll_pwait2 reads the 64-bit kernel timespec (16 bytes) for i386 too.
  call .Lwrite_pipe
  mov $SYS_epoll_pwait2, %eax
  mov .Lepfd, %ebx
  mov $.Loutput_event, %ecx
  mov $1, %edx
  mov $.Ltimeout64, %esi
  mov $.Lmask, %edi
  mov $8, %ebp
  int $0x80
  cmp $1, %eax
  jne .Lfail_pwait2_ready
  call .Lcheck_event
  call .Ldrain_pipe

  movl $1000000, .Ltimeout64+8
  mov $SYS_epoll_pwait2, %eax
  mov .Lepfd, %ebx
  mov $.Loutput_event, %ecx
  mov $1, %edx
  mov $.Ltimeout64, %esi
  xor %edi, %edi
  mov $8, %ebp
  int $0x80
  test %eax, %eax
  jne .Lfail_pwait2_timeout

  # Close all resources and emit the single success token.
  mov $SYS_close, %eax
  mov .Lpipe_fds, %ebx
  int $0x80
  mov $SYS_close, %eax
  mov .Lpipe_fds+4, %ebx
  int $0x80
  mov $SYS_close, %eax
  mov .Lepfd, %ebx
  int $0x80

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $14, %edx
  int $0x80
  cmp $14, %eax
  jne .Lfail_success_write
  mov $7, %ebx
  jmp .Lexit

.Lwrite_pipe:
  mov $SYS_write, %eax
  mov .Lpipe_fds+4, %ebx
  mov $.Lbyte, %ecx
  mov $1, %edx
  int $0x80
  cmp $1, %eax
  jne .Lfail_pipe_write
  ret

.Ldrain_pipe:
  mov $SYS_read, %eax
  mov .Lpipe_fds, %ebx
  mov $.Ldrain, %ecx
  mov $1, %edx
  int $0x80
  cmp $1, %eax
  jne .Lfail_pipe_read
  ret

.Lcheck_event:
  testl $1, .Loutput_event
  jz .Lfail_event_mask
  cmpl $0x55667788, .Loutput_event+4
  jne .Lfail_event_data_low
  cmpl $0x11223344, .Loutput_event+8
  jne .Lfail_event_data_high
  ret

.Lfail_create:          mov $11, %ebx; jmp .Lexit
.Lfail_pipe:            mov $12, %ebx; jmp .Lexit
.Lfail_ctl:             mov $13, %ebx; jmp .Lexit
.Lfail_pipe_write:      mov $14, %ebx; jmp .Lexit
.Lfail_wait_ready:      mov $15, %ebx; jmp .Lexit
.Lfail_event_mask:      mov $16, %ebx; jmp .Lexit
.Lfail_event_data_low:  mov $17, %ebx; jmp .Lexit
.Lfail_event_data_high: mov $18, %ebx; jmp .Lexit
.Lfail_pipe_read:       mov $19, %ebx; jmp .Lexit
.Lfail_wait_timeout:    mov $20, %ebx; jmp .Lexit
.Lfail_pwait_ready:     mov $21, %ebx; jmp .Lexit
.Lfail_pwait_timeout:   mov $22, %ebx; jmp .Lexit
.Lfail_pwait2_ready:    mov $23, %ebx; jmp .Lexit
.Lfail_pwait2_timeout:  mov $24, %ebx; jmp .Lexit
.Lfail_success_write:   mov $25, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
