// SPDX-License-Identifier: MIT
// Verify Linux-compatible default selectors, reload the flat user descriptors,
// and check that a cloned thread can load an inherited LDT descriptor.
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static -no-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-default-thread-segments.S \
//   -o /tmp/elf-default-thread-segments
.equ SYS_write, 1
.equ SYS_exit, 60
.equ SYS_clone, 56
.equ SYS_modify_ldt, 154
.equ SYS_sched_yield, 24
.equ CLONE_VM, 0x00000100
.equ CLONE_FS, 0x00000200
.equ CLONE_FILES, 0x00000400
.equ CLONE_SIGHAND, 0x00000800
.equ CLONE_THREAD, 0x00010000
.equ CLONE_SYSVSEM, 0x00040000

.section .data
.balign 8
user_desc:
  .long 0
  .long ldt_value
  .long 0xffff
  .long 0x41 // 32-bit data segment, useable
child_result:
  .long 0

.section .bss
.balign 16
child_stack:
  .space 16384
child_stack_top:

.section .rodata
success_token:
  .ascii "DEFAULT_THREAD_SEGMENTS_OK\n"
.set success_token_len, .-success_token

.section .data
.balign 4
ldt_value:
  .long 0x13579bdf

.section .text
.global _start
.type _start,@function
_start:
  // Native Linux x86-64 starts with CS=0x33, SS=0x2b, and null DS/ES/FS/GS.
  mov %cs, %ax
  cmpw $0x33, %ax
  jne .Lfail
  mov %ss, %ax
  cmpw $0x2b, %ax
  jne .Lfail
  mov %ds, %ax
  testw %ax, %ax
  jne .Lfail
  mov %es, %ax
  testw %ax, %ax
  jne .Lfail
  mov %fs, %ax
  testw %ax, %ax
  jne .Lfail
  mov %gs, %ax
  testw %ax, %ax
  jne .Lfail

  // Reload data/stack selectors and perform a same-privilege long return to
  // reload CS from the standard user64 descriptor.
  mov $0x2b, %ax
  mov %ax, %ds
  mov %ax, %es
  mov %ax, %ss
  pushq $0x33
  lea .Lafter_cs_reload(%rip), %rax
  push %rax
  lretq
.Lafter_cs_reload:
  mov %cs, %ax
  cmpw $0x33, %ax
  jne .Lfail

  // Install an LDT data descriptor and prove the current thread can load it.
  mov $SYS_modify_ldt, %eax
  mov $1, %edi
  lea user_desc(%rip), %rsi
  mov $16, %edx
  syscall
  test %rax, %rax
  jne .Lfail
  mov $7, %ax // LDT entry 0, RPL 3
  mov %ax, %gs
  movl %gs:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail
  movw $0, %ax
  mov %ax, %gs

  // The clone inherits the LDT bytes. Its new Frame must point at the child's
  // copied LDT allocation before a segment load checks table ownership.
  mov $(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM), %edi
  lea child_stack_top(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  mov $SYS_clone, %eax
  syscall
  test %rax, %rax
  jz .Lchild
  test %rax, %rax
  js .Lfail

  mov $100000, %r12d
.Lwait_child:
  cmpl $0, child_result(%rip)
  jne .Lcheck_child
  mov $SYS_sched_yield, %eax
  syscall
  dec %r12d
  jnz .Lwait_child
  jmp .Lfail
.Lcheck_child:
  cmpl $1, child_result(%rip)
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  cmp $success_token_len, %rax
  jne .Lfail
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall

.Lchild:
  // Re-loading the inherited selector catches a stale bootstrap-GDT pointer.
  mov $7, %ax
  mov %ax, %gs
  movl %gs:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lchild_fail
  movl $1, child_result(%rip)
  mov $SYS_exit, %eax
  xor %edi, %edi
  syscall
.Lchild_fail:
  movl $-1, child_result(%rip)
  mov $SYS_exit, %eax
  mov $1, %edi
  syscall

.Lfail:
  mov $SYS_exit, %eax
  mov $1, %edi
  syscall
.size _start, .-_start
