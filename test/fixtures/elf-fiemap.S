// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-fiemap.S -o /tmp/elf-fiemap
// This fixture needs the private Linux launcher option --data-ext4 so FIEMAP
// runs on a real ext4 filesystem rather than the launcher's /tmp filesystem.
.global _start
.type _start,@function

.section .rodata
file_path:
  .asciz "/mnt/data/fex-fiemap-probe"
success_token:
  .ascii "FIEMAP_OK\n"
.set success_token_len, .-success_token

.section .data
.balign 8
fiemap_count_only:
  .quad 0                         // fm_start
  .quad -1                        // fm_length
  .long 0                         // fm_flags
  .long 0xA1B2C3D4                // fm_mapped_extents is output-only
  .long 0                         // fm_extent_count
  .long 0x12345678                // fm_reserved is preserved by the kernel
  .quad 0x1122334455667788        // must not be touched by count-only query

.balign 8
fiemap_extents:
  .quad 0                         // fm_start
  .quad -1                        // fm_length
  .long 0                         // fm_flags
  .long 0xA1B2C3D4
  .long 1                         // fm_extent_count: exercise a partial result
  .long 0x12345678
  .rept 4
  .quad 0xAAAAAAAAAAAAAAAA        // fe_logical
  .quad 0xBBBBBBBBBBBBBBBB        // fe_physical
  .quad 0xCCCCCCCCCCCCCCCC        // fe_length
  .quad 0xDDDDDDDDDDDDDDDD        // fe_reserved64[0]
  .quad 0xEEEEEEEEEEEEEEEE        // fe_reserved64[1]
  .long 0xFFFFFFFF                // fe_flags
  .long 0xFFFFFFFF                // fe_reserved[0]
  .long 0xFFFFFFFF                // fe_reserved[1]
  .long 0xFFFFFFFF                // fe_reserved[2]
  .endr

.section .text
_start:
  cld
  mov $-1, %r15

  // Create a sparse file with data on both sides of a hole.
  mov $257, %eax                  // __NR_openat
  mov $-100, %edi                 // AT_FDCWD
  lea file_path(%rip), %rsi
  mov $578, %edx                  // O_RDWR | O_CREAT | O_TRUNC
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %eax, %ebx

  mov $77, %eax                   // __NR_ftruncate
  mov %ebx, %edi
  mov $1048576, %esi
  syscall
  test %rax, %rax
  jne .Lfail_truncate

  mov $1, %eax                    // __NR_write
  mov %ebx, %edi
  lea file_path(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_write_first

  mov $8, %eax                    // __NR_lseek
  mov %ebx, %edi
  mov $524288, %esi
  xor %edx, %edx                  // SEEK_SET
  syscall
  cmp $524288, %rax
  jne .Lfail_seek

  mov $1, %eax
  mov %ebx, %edi
  lea file_path(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_write_second

  // A zero-capacity FIEMAP query still runs the filesystem operation and
  // returns its actual mapped-extent count without writing extent records.
  mov $16, %eax                   // __NR_ioctl
  mov %ebx, %edi
  mov $0xC020660B, %esi           // FS_IOC_FIEMAP
  lea fiemap_count_only(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_count_only
  cmpl $1, fiemap_count_only+20(%rip)
  jb .Lfail_count_missing
  movabs $0x1122334455667788, %rax
  cmp %rax, fiemap_count_only+32(%rip)
  jne .Lfail_count_wrote_extent
  cmpl $0x12345678, fiemap_count_only+28(%rip)
  jne .Lfail_count_reserved
  cmpl $2, fiemap_count_only+20(%rip)
  jb .Lfail_count_second_extent

  // A one-extent buffer returns a legal partial result for the sparse file.
  mov $16, %eax
  mov %ebx, %edi
  mov $0xC020660B, %esi
  lea fiemap_extents(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_extents
  mov fiemap_extents+20(%rip), %eax
  test %eax, %eax
  jz .Lfail_extents_missing
  cmp $1, %eax
  jne .Lfail_extents_count
  cmpq $0, fiemap_extents+32(%rip)    // first fe_logical is in the file
  jne .Lfail_first_logical
  cmpq $0, fiemap_extents+48(%rip)    // first fe_length is nonzero
  je .Lfail_first_length
  movabs $0xAAAAAAAAAAAAAAAA, %rax
  cmp %rax, fiemap_extents+88(%rip)
  jne .Lfail_second_record_written
  cmpq $0, fiemap_extents+56(%rip)   // first extent's reserved fields are zero
  jne .Lfail_extent_reserved64
  cmpq $0, fiemap_extents+64(%rip)
  jne .Lfail_extent_reserved64
  cmpl $0, fiemap_extents+76(%rip)
  jne .Lfail_extent_reserved32
  cmpl $0, fiemap_extents+80(%rip)
  jne .Lfail_extent_reserved32
  cmpl $0, fiemap_extents+84(%rip)
  jne .Lfail_extent_reserved32
  cmpl $0x12345678, fiemap_extents+28(%rip)
  jne .Lfail_extents_reserved

  // Put the header and the first 86 bytes of the extent array in a writable
  // page. The first 56-byte extent fits; the next extent has only its first
  // 30 bytes writable before the following page becomes read-only.
  mov $9, %eax                    // __NR_mmap
  xor %edi, %edi
  mov $8192, %esi
  mov $3, %edx                    // PROT_READ | PROT_WRITE
  mov $0x22, %r10d                // MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_cross_page_mmap
  mov %rax, %r15
  lea 4096-118(%r15), %r14        // header; extents begin 86 bytes before page end

  // Seed the output array so the copied prefix can be distinguished from the
  // untouched read-only tail.
  lea 4096-86(%r15), %rdi
  mov $0xAA, %al
  mov $224, %ecx                  // four 56-byte extents
  rep stosb
  movq $0, 0(%r14)               // fm_start
  movq $-1, 8(%r14)              // fm_length
  movl $0, 16(%r14)              // fm_flags
  movl $0xA1B2C3D4, 20(%r14)     // fm_mapped_extents marker
  movl $4, 24(%r14)              // fm_extent_count
  movl $0x12345678, 28(%r14)     // fm_reserved

  lea 4096(%r15), %rdi
  mov $4096, %esi
  mov $1, %edx                    // PROT_READ
  mov $10, %eax                   // __NR_mprotect
  syscall
  test %rax, %rax
  js .Lfail_cross_page_protect

  mov $16, %eax                   // __NR_ioctl
  mov %ebx, %edi
  mov $0xC020660B, %esi           // FS_IOC_FIEMAP
  mov %r14, %rdx
  syscall
  cmp $-14, %rax                  // extent prefix copied, next record faults
  jne .Lfail_cross_page_result
  cmpl $1, 20(%r14)               // only the complete first extent is counted
  jne .Lfail_cross_page_mapped
  cmpl $0x12345678, 28(%r14)      // the header copyback completed
  jne .Lfail_cross_page_reserved
  cmpq $0, 32(%r14)               // first logical extent copied
  jne .Lfail_cross_page_first
  cmpq $524288, 32+56(%r14)       // second extent's leading bytes are visible
  jne .Lfail_cross_page_prefix
  movabs $0xAAAA000000000000, %rax
  cmpq %rax, 32+56+24(%r14)        // last two reserved bytes remain on RO page
  jne .Lfail_cross_page_tail

  mov $11, %eax                   // __NR_munmap
  mov %r15, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  js .Lfail_cross_page_unmap
  mov $-1, %r15

  // An invalid guest header still preserves the ioctl's descriptor check.
  mov $16, %eax
  mov $-1, %edi
  mov $0xC020660B, %esi
  mov $-1, %rdx
  syscall
  cmp $-9, %rax
  jne .Lfail_bad_header_order

  // An oversized extent count is rejected by the kernel after file-operation
  // validation and does not copy the header back.
  mov $16, %eax
  mov %ebx, %edi
  mov $0xC020660B, %esi
  movl $0xFFFFFFFF, fiemap_extents+24(%rip)
  movl $0xDEADBEEF, fiemap_extents+20(%rip)
  lea fiemap_extents(%rip), %rdx
  syscall
  cmp $-22, %rax
  jne .Lfail_large_count
  cmpl $0xDEADBEEF, fiemap_extents+20(%rip)
  jne .Lfail_large_count_copyback

  cmp $-1, %r15
  je .Lsuccess_close_file
  mov $11, %eax                   // __NR_munmap
  mov %r15, %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  js .Lfail_cross_page_unmap
  mov $-1, %r15
.Lsuccess_close_file:
  mov %ebx, %edi
  mov $3, %eax                    // __NR_close
  syscall
  mov $87, %eax                   // __NR_unlink
  lea file_path(%rip), %rdi
  syscall

  mov $1, %eax                    // __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  cmp $success_token_len, %rax
  jne .Lfail_write_token
  mov $60, %eax                   // __NR_exit
  mov $7, %edi
  syscall

.Lfail_open:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_truncate:
  mov $2, %r12d
  jmp .Lcleanup
.Lfail_write_first:
  mov $3, %r12d
  jmp .Lcleanup
.Lfail_seek:
  mov $4, %r12d
  jmp .Lcleanup
.Lfail_write_second:
  mov $5, %r12d
  jmp .Lcleanup
.Lfail_count_only:
  mov $6, %r12d
  jmp .Lcleanup
.Lfail_count_missing:
  mov $7, %r12d
  jmp .Lcleanup
.Lfail_count_wrote_extent:
  mov $8, %r12d
  jmp .Lcleanup
.Lfail_count_reserved:
  mov $9, %r12d
  jmp .Lcleanup
.Lfail_extents:
  mov $10, %r12d
  jmp .Lcleanup
.Lfail_extents_missing:
  mov $11, %r12d
  jmp .Lcleanup
.Lfail_extents_count:
  mov $12, %r12d
  jmp .Lcleanup
.Lfail_first_logical:
  mov $13, %r12d
  jmp .Lcleanup
.Lfail_first_length:
  mov $14, %r12d
  jmp .Lcleanup
.Lfail_extents_reserved:
  mov $15, %r12d
  jmp .Lcleanup
.Lfail_bad_header_order:
  mov $16, %r12d
  jmp .Lcleanup
.Lfail_large_count:
  mov $17, %r12d
  jmp .Lcleanup
.Lfail_large_count_copyback:
  mov $18, %r12d
  jmp .Lcleanup
.Lfail_write_token:
  mov $19, %r12d
  jmp .Lcleanup
.Lfail_second_record_written:
  mov $20, %r12d
  jmp .Lcleanup
.Lfail_extent_reserved64:
  mov $21, %r12d
  jmp .Lcleanup
.Lfail_extent_reserved32:
  mov $22, %r12d
  jmp .Lcleanup
.Lfail_count_second_extent:
  mov $23, %r12d
  jmp .Lcleanup
.Lfail_cross_page_mmap:
  mov $24, %r12d
  jmp .Lcleanup
.Lfail_cross_page_protect:
  mov $25, %r12d
  jmp .Lcleanup
.Lfail_cross_page_result:
  mov $26, %r12d
  jmp .Lcleanup
.Lfail_cross_page_mapped:
  mov $27, %r12d
  jmp .Lcleanup
.Lfail_cross_page_first:
  mov $28, %r12d
  jmp .Lcleanup
.Lfail_cross_page_prefix:
  mov $29, %r12d
  jmp .Lcleanup
.Lfail_cross_page_reserved:
  mov $30, %r12d
  jmp .Lcleanup
.Lfail_cross_page_tail:
  mov $31, %r12d
  jmp .Lcleanup
.Lfail_cross_page_unmap:
  mov $32, %r12d
.Lcleanup:
  cmp $-1, %r15
  je .Lcleanup_close
  mov $11, %eax                   // __NR_munmap
  mov %r15, %rdi
  mov $8192, %esi
  syscall
.Lcleanup_close:
  mov %ebx, %edi
  mov $3, %eax
  syscall
  mov $87, %eax
  lea file_path(%rip), %rdi
  syscall
  mov %r12d, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
