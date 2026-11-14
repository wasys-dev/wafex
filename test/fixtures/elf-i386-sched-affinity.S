// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-sched-affinity.S -o /tmp/elf-i386-sched-affinity
// Exercise self sched_getaffinity/sched_setaffinity and restore the original mask.

.section .text
.global _start
.type _start,@function
_start:
  movl $20, %eax                   # getpid
  int $0x80
  movl %eax, pid

  # A large aligned request lets the kernel report the actual mask byte count.
  movl $242, %eax                  # sched_getaffinity(pid, len, mask)
  movl pid, %ebx
  movl $65536, %ecx
  movl $mask_before, %edx
  int $0x80
  testl %eax, %eax
  js fail_get
  testl $3, %eax
  jnz fail_size
  cmpl $65536, %eax
  ja fail_size
  testl %eax, %eax
  jz fail_size
  movl %eax, mask_bytes

  # A 3-byte get request is misaligned for compat_ulong_t and must be EINVAL.
  movl $242, %eax
  movl pid, %ebx
  movl $3, %ecx
  movl $mask_after, %edx
  int $0x80
  cmpl $-22, %eax                  # -EINVAL
  jne fail_alignment

  # The 4-byte boundary is exact only when the kernel's possible CPU range is
  # available; accept either the kernel's valid 4-byte mask or its real EINVAL.
  movl $242, %eax
  movl pid, %ebx
  movl $4, %ecx
  movl $mask_after, %edx
  int $0x80
  cmpl $4, %eax
  je .Lsmall_mask_checked
  cmpl $-22, %eax                  # -EINVAL when nr_cpu_ids exceeds 32
  je .Lsmall_mask_checked
  cmpl $-95, %eax                  # -EOPNOTSUPP if the 4-byte boundary is ambiguous without sysfs
  je fail_possible_unavailable
  jmp fail_small_mask
.Lsmall_mask_checked:

  # Select one CPU already allowed for this process.
  xorl %edi, %edi
  movl $mask_before, %esi
  movl mask_bytes, %ecx
  shrl $2, %ecx
.Lfind_allowed_cpu:
  lodsl
  testl %eax, %eax
  jnz .Lfound_allowed_word
  incl %edi
  loop .Lfind_allowed_cpu
  jmp fail_empty_mask
.Lfound_allowed_word:
  bsfl %eax, %edx
  leal mask_one(,%edi,4), %ebx
  btsl %edx, (%ebx)

  # Set a subset of the current mask, then read it back.
  movl $241, %eax                  # sched_setaffinity
  movl pid, %ebx
  movl mask_bytes, %ecx
  movl $mask_one, %edx
  int $0x80
  testl %eax, %eax
  jne fail_set

  movl $242, %eax
  movl pid, %ebx
  movl mask_bytes, %ecx
  movl $mask_after, %edx
  int $0x80
  testl %eax, %eax
  js fail_restore_after_get
  cmpl mask_bytes, %eax
  jne fail_restore_after_get

  movl $mask_one, %esi
  movl $mask_after, %edi
  movl mask_bytes, %ecx
  rep cmpsb
  jne fail_restore_after_compare

  # Restore the process's original affinity before reporting success.
  movl $241, %eax
  movl pid, %ebx
  movl mask_bytes, %ecx
  movl $mask_before, %edx
  int $0x80
  testl %eax, %eax
  jne fail_restore

  movl $4, %eax                    # write success token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax                    # exit(7)
  movl $7, %ebx
  int $0x80

# Restore if the one-CPU mask was already installed and a later check failed.
fail_restore_after_get:
  movl $16, %ebx
  jmp restore_then_exit
fail_restore_after_compare:
  movl $17, %ebx
restore_then_exit:
  movl %ebx, failure_code
  movl $241, %eax
  movl pid, %ebx
  movl mask_bytes, %ecx
  movl $mask_before, %edx
  int $0x80
  cmpl $0, %eax
  jne fail_restore
  movl failure_code, %ebx
  jmp fail_exit

fail_get:       movl $1, %ebx; jmp fail_exit
fail_size:      movl $2, %ebx; jmp fail_exit
fail_alignment: movl $3, %ebx; jmp fail_exit
fail_empty_mask:movl $4, %ebx; jmp fail_exit
fail_set:       movl $5, %ebx; jmp fail_exit
fail_restore:   movl $6, %ebx; jmp fail_exit
fail:           movl $7, %ebx
fail_small_mask: movl $8, %ebx; jmp fail_exit
fail_possible_unavailable: movl $9, %ebx; jmp fail_exit
fail_exit:
  movl $1, %eax
  int $0x80

.section .rodata
success: .ascii "I386_AFFINITY_OK\n"
.set success_len, . - success

.section .bss
.align 4
pid: .long 0
mask_bytes: .long 0
failure_code: .long 0
mask_before: .space 65536
mask_one: .space 65536
mask_after: .space 65536
