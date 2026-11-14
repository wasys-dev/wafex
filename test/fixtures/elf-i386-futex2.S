// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-futex2.S -o /tmp/elf-i386-futex2
// Exercise i386 futex2 wait/wake/requeue with the fixed 24-byte waitv wire entry.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_clone, 120
.equ SYS_sched_yield, 158
.equ SYS_futex, 240
.equ SYS_futex_wake, 454
.equ SYS_futex_wait, 455
.equ SYS_futex_requeue, 456
.equ FUTEX_WAKE_PRIVATE, 129
.equ FUTEX2_PRIVATE_32, 0x82
.equ CLONE_VM, 0x00000100
.equ CLONE_FS, 0x00000200
.equ CLONE_FILES, 0x00000400
.equ CLONE_SIGHAND, 0x00000800
.equ CLONE_THREAD, 0x00010000
.equ CLONE_SYSVSEM, 0x00040000
.equ MAX_SPINS, 1000000
.equ CLOCK_MONOTONIC, 1
.equ SUCCESS_LEN, 33

.section .text
.global _start
.type _start,@function
_start:
  mov DWORD PTR [futex_word], 0x80000000

  // i386 unsigned-long value and mask are zero-extended 32-bit words.
  // An absolute time64 zero deadline must expire rather than reject the high bit.
  mov eax, SYS_futex_wait
  mov ebx, OFFSET futex_word
  mov ecx, 0x80000000
  mov edx, 0x80000000
  mov esi, FUTEX2_PRIVATE_32
  mov edi, OFFSET timeout_zero
  mov ebp, CLOCK_MONOTONIC
  int 0x80
  cmp eax, -110
  jne .Lfail_timeout64

  // Kernel checks an invalid clock before copying the bad timeout pointer.
  mov eax, SYS_futex_wait
  mov ebx, OFFSET futex_word
  xor ecx, ecx
  mov edx, 1
  mov esi, FUTEX2_PRIVATE_32
  mov edi, 1
  mov ebp, -1
  int 0x80
  cmp eax, -22
  jne .Lfail_clock_order

  // With no timeout the clock id is ignored; a mismatch returns EAGAIN.
  mov eax, SYS_futex_wait
  mov ebx, OFFSET futex_word
  xor ecx, ecx
  mov edx, 1
  mov esi, FUTEX2_PRIVATE_32
  xor edi, edi
  mov ebp, -1
  int 0x80
  cmp eax, -11
  jne .Lfail_clock_ignored

  mov DWORD PTR [futex_word], 0
  mov DWORD PTR [child_mode], 0
  call .Lstart_child

  // First thread creation precedes any loader interaction in the runtime.
  // The wait mask has bit 31 set, exercising the compat unsigned-long path.
  mov eax, SYS_futex_wait
  mov ebx, OFFSET futex_word
  xor ecx, ecx
  mov edx, 0x80000000
  mov esi, FUTEX2_PRIVATE_32
  xor edi, edi
  mov ebp, -1
  int 0x80
  test eax, eax
  js .Lfail_wait_wake
  cmp eax, 0
  jne .Lfail_wait_result
  call .Lwait_child_done
  cmp DWORD PTR [child_error], 0
  jne .Lfail_child_wake
  cmp DWORD PTR [child_wake_result], 1
  jne .Lfail_wake_count
  mov DWORD PTR [child_active], 0

  mov DWORD PTR [futex_word], 0
  mov DWORD PTR [futex_destination], 0
  mov DWORD PTR [child_mode], 1
  call .Lstart_child

  // Retry requeue until the live waiter moves to futex_destination, then wake it.
  xor ecx, ecx
.Lrequeue_wait_started:
  cmp DWORD PTR [child_started], 1
  je .Lrequeue_waiter
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lfail_requeue_start
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lrequeue_wait_started

.Lrequeue_waiter:
  xor ebp, ebp
.Lrequeue_retry:
  cmp DWORD PTR [child_done], 1
  je .Lfail_requeue_child
  mov eax, SYS_futex_requeue
  mov ebx, OFFSET requeue_waiters
  xor ecx, ecx
  xor edx, edx
  mov esi, 1
  int 0x80
  cmp eax, 1
  je .Lrequeue_done
  test eax, eax
  js .Lfail_requeue
  inc ebp
  cmp ebp, MAX_SPINS
  jae .Lfail_requeue_timeout
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lrequeue_retry

.Lrequeue_done:
  mov eax, SYS_futex_wake
  mov ebx, OFFSET futex_destination
  mov ecx, 1
  mov edx, 1
  mov esi, FUTEX2_PRIVATE_32
  int 0x80
  cmp eax, 1
  jne .Lfail_destination_wake
  call .Lwait_child_done
  cmp DWORD PTR [child_error], 0
  jne .Lfail_requeue_child
  cmp DWORD PTR [child_wait_result], 0
  jne .Lfail_requeue_wait_result
  mov DWORD PTR [child_active], 0

  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Lfail_output
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80
  ud2

.Lstart_child:
  mov DWORD PTR [child_started], 0
  mov DWORD PTR [child_done], 0
  mov DWORD PTR [child_error], 0
  mov DWORD PTR [child_wake_result], 0
  mov DWORD PTR [child_wait_result], 0
  mov DWORD PTR [abort_child], 0
  mov eax, SYS_clone
  mov ebx, CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM
  mov ecx, OFFSET child_stack_top
  xor edx, edx
  xor esi, esi
  xor edi, edi
  int 0x80
  test eax, eax
  js .Lfail_clone
  jz .Lchild_entry
  mov DWORD PTR [child_active], 1
  xor ecx, ecx
.Lstart_child_wait:
  cmp DWORD PTR [child_started], 1
  je .Lstart_child_done
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lfail_child_start_timeout
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lstart_child_wait
.Lstart_child_done:
  ret

.Lwait_child_done:
  xor ecx, ecx
.Lchild_done_loop:
  cmp DWORD PTR [child_done], 1
  je .Lchild_done_return
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lfail_child_done_timeout
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lchild_done_loop
.Lchild_done_return:
  ret

.Lchild_entry:
  mov DWORD PTR [child_started], 1
  cmp DWORD PTR [child_mode], 0
  jne .Lchild_wait_requeue
.Lchild_wake_loop:
  cmp DWORD PTR [abort_child], 1
  je .Lchild_exit
  mov eax, SYS_futex_wake
  mov ebx, OFFSET futex_word
  mov ecx, 0x80000000
  mov edx, 1
  mov esi, FUTEX2_PRIVATE_32
  int 0x80
  cmp eax, 1
  je .Lchild_wake_success
  test eax, eax
  js .Lchild_error
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lchild_wake_loop
.Lchild_wake_success:
  mov DWORD PTR [child_wake_result], eax
  jmp .Lchild_exit

.Lchild_wait_requeue:
  cmp DWORD PTR [abort_child], 1
  je .Lchild_exit
  mov eax, SYS_futex_wait
  mov ebx, OFFSET futex_word
  xor ecx, ecx
  mov edx, 1
  mov esi, FUTEX2_PRIVATE_32
  xor edi, edi
  mov ebp, -1
  int 0x80
  test eax, eax
  js .Lchild_error
  mov DWORD PTR [child_wait_result], eax
  jmp .Lchild_exit

.Lchild_error:
  mov DWORD PTR [child_error], eax
  // Release a parent blocked in futex2 wait even if the futex2 call failed.
  mov eax, SYS_futex
  mov ebx, OFFSET futex_word
  mov ecx, FUTEX_WAKE_PRIVATE
  mov edx, 1
  int 0x80
  mov eax, SYS_futex
  mov ebx, OFFSET futex_destination
  mov ecx, FUTEX_WAKE_PRIVATE
  mov edx, 1
  int 0x80
.Lchild_exit:
  mov DWORD PTR [child_done], 1
  mov eax, SYS_exit
  xor ebx, ebx
  int 0x80
  ud2

.Lfail_timeout64:             mov DWORD PTR [failure_code], 31; jmp .Lfail
.Lfail_clock_order:           mov DWORD PTR [failure_code], 32; jmp .Lfail
.Lfail_clock_ignored:         mov DWORD PTR [failure_code], 33; jmp .Lfail
.Lfail_clone:                 mov DWORD PTR [failure_code], 34; jmp .Lfail
.Lfail_child_start_timeout:   mov DWORD PTR [failure_code], 35; jmp .Lfail
.Lfail_child_done_timeout:    mov DWORD PTR [failure_code], 36; jmp .Lfail
.Lfail_wait_wake:             mov DWORD PTR [failure_code], 37; jmp .Lfail
.Lfail_wait_result:           mov DWORD PTR [failure_code], 38; jmp .Lfail
.Lfail_child_wake:            mov DWORD PTR [failure_code], 39; jmp .Lfail
.Lfail_wake_count:            mov DWORD PTR [failure_code], 40; jmp .Lfail
.Lfail_requeue_start:         mov DWORD PTR [failure_code], 41; jmp .Lfail
.Lfail_requeue:               mov DWORD PTR [failure_code], 42; jmp .Lfail
.Lfail_requeue_timeout:        mov DWORD PTR [failure_code], 43; jmp .Lfail
.Lfail_destination_wake:      mov DWORD PTR [failure_code], 44; jmp .Lfail
.Lfail_requeue_child:         mov DWORD PTR [failure_code], 45; jmp .Lfail
.Lfail_requeue_wait_result:   mov DWORD PTR [failure_code], 46; jmp .Lfail
.Lfail_output:                mov DWORD PTR [failure_code], 47; jmp .Lfail

.Lfail:
  mov DWORD PTR [abort_child], 1
  cmp DWORD PTR [child_active], 1
  jne .Lfailure_exit
  mov eax, SYS_futex
  mov ebx, OFFSET futex_word
  mov ecx, FUTEX_WAKE_PRIVATE
  mov edx, 1
  int 0x80
  mov eax, SYS_futex
  mov ebx, OFFSET futex_destination
  mov ecx, FUTEX_WAKE_PRIVATE
  mov edx, 1
  int 0x80
  xor ecx, ecx
.Lfailure_child_wait:
  cmp DWORD PTR [child_done], 1
  je .Lfailure_exit
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lfailure_exit
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lfailure_child_wait
.Lfailure_exit:
  mov eax, SYS_exit
  mov ebx, DWORD PTR [failure_code]
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
success: .ascii "I386_FUTEX2_WAIT_WAKE_REQUEUE_OK\n"
success_end:

.section .data
.balign 8
timeout_zero:
  .quad 0, 0
.balign 8
requeue_waiters:
  .quad 0
  .long futex_word, 0
  .long FUTEX2_PRIVATE_32
  .long 0
  .quad 0
  .long futex_destination, 0
  .long FUTEX2_PRIVATE_32
  .long 0
.balign 4
futex_word: .long 0
futex_destination: .long 0
child_mode: .long 0
child_started: .long 0
child_done: .long 0
child_error: .long 0
child_wake_result: .long 0
child_wait_result: .long 0
abort_child: .long 0
child_active: .long 0
failure_code: .long 0

.section .bss
.balign 16
child_stack:
  .skip 32768
child_stack_top:
