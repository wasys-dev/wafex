// SPDX-License-Identifier: MIT
// Verify compat robust-list cleanup marks owner death and wakes a blocked
// non-PRIVATE futex waiter in a shared file mapping, then persists the word.
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-robust-shared-file-owner-death.S \
//   -o /tmp/elf-i386-robust-shared-file-owner-death

.equ SYS_exit, 1
.equ SYS_close, 6
.equ SYS_write, 4
.equ SYS_ftruncate, 93
.equ SYS_munmap, 91
.equ SYS_clone, 120
.equ SYS_msync, 144
.equ SYS_pread64, 180
.equ SYS_mmap2, 192
.equ SYS_sched_yield, 158
.equ SYS_nanosleep, 162
.equ SYS_gettid, 224
.equ SYS_futex, 240
.equ SYS_exit_group, 252
.equ SYS_memfd_create, 356
.equ SYS_set_robust_list, 311
.equ PROT_READ_WRITE, 3
.equ MAP_SHARED, 1
.equ MFD_CLOEXEC, 1
.equ MS_SYNC, 4
.equ FUTEX_WAIT, 0
.equ FUTEX_WAITERS, 0x80000000
.equ FUTEX_OWNER_DIED, 0x40000000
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
SharedFD:
  .long -1
PersistedWord:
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
WaitTimeout:
  .long 5
  .long 0
ChildPause:
  .long 0
  .long 100000000

.section .rodata
Success:
  .ascii "I386_ROBUST_SHARED_FILE_DIRTY_OK\n"
.set SuccessSize, .-Success

.section .text
.global _start
.type _start,@function
_start:
  // Use a private file descriptor with a shared mapping. Robust owner death
  // must dirty the mapped file page so msync and pread observe the kernel word.
  mov $SYS_memfd_create, %eax
  mov $MemfdName, %ebx
  mov $MFD_CLOEXEC, %ecx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_memfd
  mov %eax, SharedFD

  mov $SYS_ftruncate, %eax
  mov SharedFD, %ebx
  mov $4096, %ecx
  int $0x80
  test %eax, %eax
  js .Lfail_truncate

  mov $SYS_mmap2, %eax
  xor %ebx, %ebx
  mov $4096, %ecx
  mov $PROT_READ_WRITE, %edx
  mov $MAP_SHARED, %esi
  mov SharedFD, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_mmap
  mov %eax, GuestPage

  mov $SYS_gettid, %eax
  int $0x80
  test %eax, %eax
  js .Lfail_tid
  mov %eax, ParentTID

  // CLONE_CHILD_SETTID/CLEARTID provide a completion word for the parent.
  mov $(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID), %ebx
  mov $ChildStackTop, %ecx
  xor %edx, %edx
  xor %esi, %esi
  mov $ChildTID, %edi
  mov $SYS_clone, %eax
  int $0x80
  test %eax, %eax
  jz .Lchild
  test %eax, %eax
  js .Lfail_clone

  mov $200000, %ebp
.Lwait_child_ready:
  cmpl $0, ChildReady
  jne .Lchild_ready
  mov $SYS_sched_yield, %eax
  int $0x80
  dec %ebp
  jnz .Lwait_child_ready
  jmp .Lfail_child_timeout

.Lchild_ready:
  cmpl $0, ChildStatus
  jne .Lfail_child_setup
  movl $1, ParentWaiting

  // No PRIVATE flag: this must queue on the private VMA's non-private key.
  mov GuestPage, %ebx
  add $16, %ebx
  mov $FUTEX_WAIT, %ecx
  mov ChildTID, %edx
  or $FUTEX_WAITERS, %edx
  mov $WaitTimeout, %esi
  xor %edi, %edi
  xor %ebp, %ebp
  mov $SYS_futex, %eax
  int $0x80
  test %eax, %eax
  jne .Lfail_wait

  mov $200000, %ebp
.Lwait_child_tid:
  cmpl $0, ChildTID
  je .Lchild_exited
  mov $SYS_sched_yield, %eax
  int $0x80
  dec %ebp
  jnz .Lwait_child_tid
  jmp .Lfail_child_timeout

.Lchild_exited:
  cmpl $0, ChildStatus
  jne .Lfail_child_setup

  mov GuestPage, %edi
  add $16, %edi
  mov (%edi), %eax
  mov $(FUTEX_WAITERS | FUTEX_OWNER_DIED), %ecx
  cmp %ecx, %eax
  jne .Lfail_owner_died

  // Persist the owner-death write before recovering the inconsistent mutex.
  mov $SYS_msync, %eax
  mov GuestPage, %ebx
  mov $4096, %ecx
  mov $MS_SYNC, %edx
  int $0x80
  test %eax, %eax
  js .Lfail_msync

  mov $SYS_pread64, %eax
  mov SharedFD, %ebx
  mov $PersistedWord, %ecx
  mov $4, %edx
  mov $16, %esi
  xor %edi, %edi
  int $0x80
  cmp $4, %eax
  jne .Lfail_pread
  mov $(FUTEX_WAITERS | FUTEX_OWNER_DIED), %ecx
  cmp %ecx, PersistedWord
  jne .Lfail_persisted_word

  // Recover the inconsistent mutex and verify the owner word is writable.
  mov GuestPage, %edi
  add $16, %edi
  mov (%edi), %eax
  mov ParentTID, %ebx
  lock cmpxchg %ebx, (%edi)
  jne .Lfail_recovery
  movl $0, (%edi)

  mov $SYS_munmap, %eax
  mov GuestPage, %ebx
  mov $4096, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_unmap

  mov $SYS_close, %eax
  mov SharedFD, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_close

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

.Lchild:
  mov GuestPage, %eax

  // i386 robust_list_head: next:u32, futex_offset:i32, pending:u32.
  mov 0(%eax), %edx
  mov %edx, 0(%eax)
  movl $-4, 4(%eax)
  movl $0, 8(%eax)
  movl $0, 12(%eax)
  movl $0, 16(%eax)
  mov %eax, %edx
  add $20, %edx
  mov %edx, 0(%eax)
  mov %eax, 20(%eax)

  // Register the 12-byte compat layout before publishing lock ownership.
  mov $SYS_set_robust_list, %eax
  mov GuestPage, %ebx
  mov $12, %ecx
  int $0x80
  test %eax, %eax
  jne .Lchild_fail_robust

  mov ChildTID, %eax
  test %eax, %eax
  jz .Lchild_fail_tid
  or $FUTEX_WAITERS, %eax
  mov GuestPage, %edx
  mov %eax, 16(%edx)
  movl $1, ChildReady

.Lwait_parent_waiting:
  cmpl $0, ParentWaiting
  jne .Lparent_waiting
  mov $SYS_sched_yield, %eax
  int $0x80
  jmp .Lwait_parent_waiting

.Lparent_waiting:
  // Give the parent time to enter the futex adapter and enqueue. The finite
  // pause is bounded by its five-second wait timeout.
  mov $SYS_nanosleep, %eax
  mov $ChildPause, %ebx
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  js .Lchild_fail_sleep

  // Exit while the registered list owns the waited-on futex. Cleanup must
  // set OWNER_DIED and wake the already-blocked parent waiter before CLEARTID.
  mov $SYS_exit, %eax
  xor %ebx, %ebx
  int $0x80
  ud2

.Lchild_fail_robust:
  movl $1, ChildStatus
  jmp .Lchild_exit
.Lchild_fail_tid:
  movl $2, ChildStatus
  jmp .Lchild_exit
.Lchild_fail_sleep:
  movl $3, ChildStatus
.Lchild_exit:
  mov $SYS_exit, %eax
  mov $1, %ebx
  int $0x80
  ud2

.Lfail_mmap:
  mov $10, %ebx
  jmp .Lexit
.Lfail_memfd:
  mov $20, %ebx
  jmp .Lexit
.Lfail_truncate:
  mov $21, %ebx
  jmp .Lexit
.Lfail_tid:
  mov $11, %ebx
  jmp .Lexit
.Lfail_clone:
  mov $12, %ebx
  jmp .Lexit
.Lfail_child_timeout:
  mov $13, %ebx
  jmp .Lexit
.Lfail_child_setup:
  mov $14, %ebx
  jmp .Lexit
.Lfail_owner_died:
  mov $15, %ebx
  jmp .Lexit
.Lfail_msync:
  mov $22, %ebx
  jmp .Lexit
.Lfail_pread:
  mov $23, %ebx
  jmp .Lexit
.Lfail_persisted_word:
  mov $24, %ebx
  jmp .Lexit
.Lfail_recovery:
  mov $16, %ebx
  jmp .Lexit
.Lfail_write:
  mov $17, %ebx
  jmp .Lexit
.Lfail_wait:
  mov $18, %ebx
  jmp .Lexit
.Lfail_unmap:
  mov $19, %ebx
  jmp .Lexit
.Lfail_close:
  mov $25, %ebx
.Lexit:
  mov $SYS_exit_group, %eax
  int $0x80
  ud2

.size _start, .-_start

.section .bss
.section .rodata
MemfdName:
  .asciz "robust-shared-file"

.section .bss
.balign 16
ChildStack:
  .space 16384
ChildStackTop:

.section .note.GNU-stack,"",@progbits
