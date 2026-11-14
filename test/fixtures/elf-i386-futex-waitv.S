// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-futex-waitv.S \
//     -o /tmp/elf-i386-futex-waitv
// Exercise the i386 futex_waitv entry with a same-process thread waking it.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_clone, 120
.equ SYS_sched_yield, 158
.equ SYS_futex, 240
.equ SYS_futex_waitv, 449
.equ FUTEX_WAKE_PRIVATE, 129
.equ FUTEX_32_PRIVATE, 130
.equ CLONE_VM, 0x00000100
.equ CLONE_FS, 0x00000200
.equ CLONE_FILES, 0x00000400
.equ CLONE_SIGHAND, 0x00000800
.equ CLONE_THREAD, 0x00010000
.equ CLONE_SYSVSEM, 0x00040000
.equ MAX_SPINS, 1000000
.equ CLOCK_MONOTONIC, 1
.equ SUCCESS_LEN, 25

.section .text
.global _start
.type _start,@function
_start:
  mov DWORD PTR [child_started], 0
  mov DWORD PTR [child_done], 0
  mov DWORD PTR [child_wake_result], 0
  mov DWORD PTR [abort_child], 0
  mov DWORD PTR [futex_word], 0

  // A valid time64 timeout plus a mismatching expected value must return EAGAIN.
  mov DWORD PTR [waitv_entry], 1
  mov DWORD PTR [waitv_entry + 4], 0
  mov eax, SYS_futex_waitv
  mov ebx, OFFSET waitv_entry
  mov ecx, 1
  xor edx, edx
  mov esi, OFFSET timeout64
  mov edi, CLOCK_MONOTONIC
  int 0x80
  cmp eax, -11
  jne .Leagain_failed

  // With the expected value present and no waker, the same time64 deadline expires.
  mov DWORD PTR [waitv_entry], 0
  mov DWORD PTR [waitv_entry + 4], 0
  mov eax, SYS_futex_waitv
  mov ebx, OFFSET waitv_entry
  mov ecx, 1
  xor edx, edx
  mov esi, OFFSET timeout64
  mov edi, CLOCK_MONOTONIC
  int 0x80
  cmp eax, -110
  jne .Ltimeout_failed

  mov eax, SYS_clone
  mov ebx, CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM
  mov ecx, OFFSET child_stack_top
  xor edx, edx
  xor esi, esi
  xor edi, edi
  int 0x80
  test eax, eax
  js .Lclone_failed
  jz .Lchild_start

.Lparent:
  mov DWORD PTR [child_tid], eax
  xor ecx, ecx
.Lwait_child_started:
  cmp DWORD PTR [child_started], 1
  je .Lcall_waitv
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lstart_timeout
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lwait_child_started

.Lcall_waitv:
  mov eax, SYS_futex_waitv
  mov ebx, OFFSET waitv_entry
  mov ecx, 1
  xor edx, edx
  xor esi, esi
  mov edi, 1 // CLOCK_MONOTONIC; ignored when timeout is NULL.
  int 0x80
  test eax, eax
  js .Lwaitv_failed
  test eax, eax
  jne .Lwaitv_wrong_index

  xor ecx, ecx
.Lwait_child_done:
  cmp DWORD PTR [child_done], 1
  je .Lcheck_wake
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lchild_done_timeout
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lwait_child_done

.Lcheck_wake:
  cmp DWORD PTR [child_wake_result], 1
  jne .Lchild_wake_failed
  mov eax, SYS_write
  mov ebx, 1
  mov ecx, OFFSET success
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Loutput_failed
  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lchild_start:
  mov DWORD PTR [child_started], 1
.Lchild_wake_loop:
  cmp DWORD PTR [abort_child], 1
  je .Lchild_abort
  mov eax, SYS_sched_yield
  int 0x80
  mov eax, SYS_futex
  mov ebx, OFFSET futex_word
  mov ecx, FUTEX_WAKE_PRIVATE
  mov edx, 1
  xor esi, esi
  xor edi, edi
  xor ebp, ebp
  int 0x80
  cmp eax, 1
  je .Lchild_woke
  test eax, eax
  js .Lchild_abort
  jmp .Lchild_wake_loop

.Lchild_woke:
  mov DWORD PTR [child_wake_result], eax
  mov DWORD PTR [child_done], 1
.Lchild_abort:
  mov DWORD PTR [child_done], 1
  mov eax, SYS_exit
  xor ebx, ebx
  int 0x80
  ud2

.Lstart_timeout:
  mov DWORD PTR [abort_child], 1
  mov ebx, 21
  jmp .Lfail_parent
.Lclone_failed:          mov ebx, 22; jmp .Lfail
.Lwaitv_failed:          mov DWORD PTR [abort_child], 1; mov ebx, 23; jmp .Lfail_parent
.Lwaitv_wrong_index:     mov DWORD PTR [abort_child], 1; mov ebx, 24; jmp .Lfail_parent
.Lchild_done_timeout:    mov DWORD PTR [abort_child], 1; mov ebx, 25; jmp .Lfail_parent
.Lchild_wake_failed:     mov DWORD PTR [abort_child], 1; mov ebx, 26
.Leagain_failed:         mov ebx, 28; jmp .Lfail
.Ltimeout_failed:        mov ebx, 29; jmp .Lfail
.Lfail_parent:
  xor ecx, ecx
.Lwait_abort_child:
  cmp DWORD PTR [child_done], 1
  je .Lfail
  inc ecx
  cmp ecx, MAX_SPINS
  jae .Lfail
  mov eax, SYS_sched_yield
  int 0x80
  jmp .Lwait_abort_child
.Loutput_failed:         mov ebx, 27
.Lfail:
  mov eax, SYS_exit
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
success: .ascii "I386_FUTEX_WAITV_WAKE_OK\n"

.section .data
.balign 8
waitv_entry:
  .long 0, 0 // expected u64 value
  .long futex_word, 0 // u64 guest address
  .long FUTEX_32_PRIVATE
  .long 0
timeout64:
  .long 0, 0 // time64 tv_sec
  .long 1000000, 0 // time64 tv_nsec (one millisecond)
.balign 4
futex_word: .long 0
child_started: .long 0
child_done: .long 0
child_wake_result: .long 0
abort_child: .long 0
child_tid: .long 0

.section .bss
.balign 16
child_stack:
  .skip 32768
child_stack_top:
