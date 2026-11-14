// SPDX-License-Identifier: MIT
// Exercise shared-anonymous futex keys: a waiter is woken normally, then an
// old waiter is not woken by a new mapping reusing the same guest address.
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-shared-anon-futex.S \
//   -o /tmp/elf-shared-anon-futex

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_munmap, 91
.equ SYS_clone, 120
.equ SYS_mmap2, 192
.equ SYS_sched_yield, 158
.equ SYS_nanosleep, 162
.equ SYS_gettid, 224
.equ SYS_futex, 240
.equ SYS_exit_group, 252
.equ PROT_READ_WRITE, 3
.equ MAP_SHARED_ANONYMOUS, 0x21
.equ MAP_FIXED_SHARED_ANONYMOUS, 0x31
.equ FUTEX_WAIT, 0
.equ FUTEX_WAKE, 1
.equ CLONE_VM, 0x00000100
.equ CLONE_FS, 0x00000200
.equ CLONE_FILES, 0x00000400
.equ CLONE_SIGHAND, 0x00000800
.equ CLONE_THREAD, 0x00010000
.equ CLONE_SYSVSEM, 0x00040000
.equ CLONE_CHILD_CLEARTID, 0x00200000
.equ CLONE_CHILD_SETTID, 0x01000000

.section .data
.balign 4
GuestPage:
  .long 0
ParentTID:
  .long 0
ChildTID:
  .long 0
ChildReady:
  .long 0
ParentWaiting:
  .long 0
ChildStatus:
  .long 0
ChildMode:
  .long 0
LongTimeout:
  .long 5
  .long 0
ShortTimeout:
  .long 1
  .long 0
ChildPause:
  .long 0
  .long 100000000

.section .rodata
Success:
  .ascii "I386_SHARED_ANON_FUTEX_OK\n"
.set SuccessSize, .-Success

.section .text
.global _start
.type _start,@function
_start:
  // Start with one MAP_SHARED|MAP_ANONYMOUS VMA.
  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $4096, %ecx
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED_ANONYMOUS, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_mmap
  mov %eax, GuestPage
  movl $0, (%eax)

  mov $SYS_gettid, %eax
  int $0x80
  test %eax, %eax
  js .Lfail_tid
  mov %eax, ParentTID

  // First phase: the child wakes a genuinely blocked non-PRIVATE waiter.
  movl $0, ChildMode
  movl $0, ChildReady
  movl $0, ParentWaiting
  movl $0, ChildStatus
  call .Lspawn_child
  test %eax, %eax
  js .Lfail_clone
  jz .Lchild

  mov $200000, %ebp
.Lwait_ready_first:
  cmpl $0, ChildReady
  jne .Lready_first
  mov $SYS_sched_yield, %eax
  int $0x80
  dec %ebp
  jnz .Lwait_ready_first
  jmp .Lfail_timeout
.Lready_first:
  movl $1, ParentWaiting
  mov GuestPage, %ebx
  mov $FUTEX_WAIT, %ecx
  xor %edx, %edx
  mov $LongTimeout, %esi
  xor %edi, %edi
  xor %ebp, %ebp
  mov $SYS_futex, %eax
  int $0x80
  test %eax, %eax
  jne .Lfail_wait
  mov GuestPage, %eax
  cmpl $1, (%eax)
  jne .Lfail_value
  call .Lwait_child_exit
  test %eax, %eax
  jne .Lfail_child
  cmpl $0, ChildStatus
  jne .Lfail_child

  // Second phase: while a waiter retains the old backing, replace the VMA at
  // the same guest address. A wake on the new backing must not match it.
  mov GuestPage, %eax
  movl $0, (%eax)
  movl $1, ChildMode
  movl $0, ChildReady
  movl $0, ParentWaiting
  movl $0, ChildStatus
  call .Lspawn_child
  test %eax, %eax
  js .Lfail_clone
  jz .Lchild

  mov $200000, %ebp
.Lwait_ready_reuse:
  cmpl $0, ChildReady
  jne .Lready_reuse
  mov $SYS_sched_yield, %eax
  int $0x80
  dec %ebp
  jnz .Lwait_ready_reuse
  jmp .Lfail_timeout
.Lready_reuse:
  movl $1, ParentWaiting
  mov GuestPage, %ebx
  mov $FUTEX_WAIT, %ecx
  xor %edx, %edx
  mov $ShortTimeout, %esi
  xor %edi, %edi
  xor %ebp, %ebp
  mov $SYS_futex, %eax
  int $0x80
  cmp $-110, %eax                 // ETIMEDOUT: replacement wake missed old key
  jne .Lfail_reuse_wait
  call .Lwait_child_exit
  test %eax, %eax
  jne .Lfail_child
  cmpl $0, ChildStatus
  jne .Lfail_child
  mov GuestPage, %eax
  cmpl $1, (%eax)
  jne .Lfail_value

  mov $SYS_munmap, %eax
  mov GuestPage, %ebx
  mov $4096, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_unmap

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $Success, %ecx
  mov $SuccessSize, %edx
  int $0x80
  cmp $SuccessSize, %eax
  jne .Lfail_write
  mov $SYS_exit_group, %eax
  mov $7, %ebx
  int $0x80

// Returns clone's eax in parent; child branches directly to .Lchild.
.Lspawn_child:
  mov $(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID), %ebx
  mov $ChildStackTop, %ecx
  xor %edx, %edx
  xor %esi, %esi
  mov $ChildTID, %edi
  mov $SYS_clone, %eax
  int $0x80
  test %eax, %eax
  jz .Lchild
  ret

.Lchild:
  movl $1, ChildReady
.Lwait_parent_waiting:
  cmpl $0, ParentWaiting
  jne .Lparent_is_waiting
  mov $SYS_sched_yield, %eax
  int $0x80
  jmp .Lwait_parent_waiting

.Lparent_is_waiting:
  mov $SYS_nanosleep, %eax
  mov $ChildPause, %ebx
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  js .Lchild_fail_sleep

  cmpl $0, ChildMode
  jne .Lchild_replace

  mov GuestPage, %eax
  movl $1, (%eax)
  mov GuestPage, %ebx
  mov $FUTEX_WAKE, %ecx
  mov $1, %edx
  xor %esi, %esi
  xor %edi, %edi
  xor %ebp, %ebp
  mov $SYS_futex, %eax
  int $0x80
  cmp $1, %eax
  jne .Lchild_fail_wake
  jmp .Lchild_exit

.Lchild_replace:
  // Unmapping the old VMA must not free its backing while the queued waiter
  // still owns the key. Reusing the guest VA then allocates a distinct backing.
  mov $SYS_munmap, %eax
  mov GuestPage, %ebx
  mov $4096, %ecx
  int $0x80
  test %eax, %eax
  jne .Lchild_fail_unmap

  mov $SYS_mmap2, %eax
  mov GuestPage, %ebx
  mov $4096, %ecx
  mov $PROT_READ_WRITE, %edx
  mov $MAP_FIXED_SHARED_ANONYMOUS, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lchild_fail_mmap
  cmp GuestPage, %eax
  jne .Lchild_fail_mmap
  movl $1, (%eax)

  mov GuestPage, %ebx
  mov $FUTEX_WAKE, %ecx
  mov $1, %edx
  xor %esi, %esi
  xor %edi, %edi
  xor %ebp, %ebp
  mov $SYS_futex, %eax
  int $0x80
  test %eax, %eax
  jne .Lchild_fail_wake
  jmp .Lchild_exit

.Lchild_fail_sleep:
  movl $1, ChildStatus
  jmp .Lchild_exit
.Lchild_fail_wake:
  movl $2, ChildStatus
  jmp .Lchild_exit
.Lchild_fail_unmap:
  movl $3, ChildStatus
  jmp .Lchild_exit
.Lchild_fail_mmap:
  movl $4, ChildStatus
.Lchild_exit:
  mov $SYS_exit, %eax
  xor %ebx, %ebx
  int $0x80
  ud2

// Wait for CLONE_CHILD_CLEARTID without assuming a scheduler wake implementation.
.Lwait_child_exit:
  mov $200000, %ecx
.Lwait_child_exit_loop:
  cmpl $0, ChildTID
  je .Lchild_is_exited
  mov $SYS_sched_yield, %eax
  int $0x80
  dec %ecx
  jnz .Lwait_child_exit_loop
  mov $1, %eax
  ret
.Lchild_is_exited:
  xor %eax, %eax
  ret

.Lfail_mmap:
  mov $10, %ebx
  jmp .Lexit
.Lfail_tid:
  mov $11, %ebx
  jmp .Lexit
.Lfail_clone:
  mov $12, %ebx
  jmp .Lexit
.Lfail_timeout:
  mov $13, %ebx
  jmp .Lexit
.Lfail_child:
  mov $14, %ebx
  jmp .Lexit
.Lfail_wait:
  mov $15, %ebx
  jmp .Lexit
.Lfail_reuse_wait:
  mov $16, %ebx
  jmp .Lexit
.Lfail_value:
  mov $17, %ebx
  jmp .Lexit
.Lfail_unmap:
  mov $18, %ebx
  jmp .Lexit
.Lfail_write:
  mov $19, %ebx
.Lexit:
  mov $SYS_exit_group, %eax
  int $0x80
  ud2

.size _start, .-_start

.section .bss
.balign 16
ChildStack:
  .space 16384
ChildStackTop:

.section .note.GNU-stack,"",@progbits
