// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-fs-context-mount.S \
//     -o /tmp/elf-i386-fs-context-mount
// Exercise i386 pointer widening through fsopen/fsconfig/move_mount and the
// fixed 32-byte mount_attr wire layout through mount_setattr. Run only in the
// isolated test VM; this fixture creates and tears down its own tmpfs mount.
.intel_syntax noprefix

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_umount2, 52
.equ SYS_mkdirat, 296
.equ SYS_openat, 295
.equ SYS_unlinkat, 301
.equ SYS_open_tree, 428
.equ SYS_move_mount, 429
.equ SYS_fsopen, 430
.equ SYS_fsconfig, 431
.equ SYS_fsmount, 432
.equ SYS_fspick, 433
.equ SYS_mount_setattr, 442

.equ AT_FDCWD, -100
.equ AT_REMOVEDIR, 0x200
.equ FSOPEN_CLOEXEC, 1
.equ FSCONFIG_SET_STRING, 1
.equ FSCONFIG_CMD_CREATE, 6
.equ FSMOUNT_CLOEXEC, 1
.equ MS_NOSUID, 2
.equ MS_NODEV, 4
.equ MOVE_MOUNT_F_EMPTY_PATH, 4
.equ OPEN_TREE_CLOEXEC, 0x80000
.equ MNT_DETACH, 2
.equ O_RDWR, 2
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000
.equ MOUNT_ATTR_NOEXEC, 8
.equ MOUNT_ATTR_SIZE_VER0, 32

.equ SUCCESS_LEN, success_end - success
.equ DATA_LEN, test_data_end - test_data
.equ OFF_DIRECTORY_CREATED, directory_created
.equ OFF_EMPTY_PATH, empty_path
.equ OFF_FAILURE_STAGE, failure_stage
.equ OFF_FILE_FD, file_fd
.equ OFF_FS_FD, fs_fd
.equ OFF_MOUNT_ATTACHED, mount_attached
.equ OFF_MOUNT_ATTRIBUTE, mount_attribute
.equ OFF_MOUNT_DIRECTORY, mount_directory
.equ OFF_MOUNT_FD, mount_fd
.equ OFF_READ_BUFFER, read_buffer
.equ OFF_SIZE_KEY, size_key
.equ OFF_SIZE_VALUE, size_value
.equ OFF_SUCCESS, success
.equ OFF_TEST_DATA, test_data
.equ OFF_TEST_FILE, test_file
.equ OFF_TMPFS_NAME, tmpfs_name

.section .text
.global _start
.type _start,@function
_start:
  cld
  xor ebp, ebp

  mov DWORD PTR [ebp + OFF_FS_FD], -1
  mov DWORD PTR [ebp + OFF_MOUNT_FD], -1
  mov DWORD PTR [ebp + OFF_FILE_FD], -1
  mov DWORD PTR [ebp + OFF_DIRECTORY_CREATED], 0
  mov DWORD PTR [ebp + OFF_MOUNT_ATTACHED], 0
  mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 0

  // The path is unique to this fixture and is created inside the guest rootfs.
  mov eax, SYS_mkdirat
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_MOUNT_DIRECTORY]
  mov edx, 0700
  int 0x80
  test eax, eax
  js .Lfail_mkdir
  mov DWORD PTR [ebp + OFF_DIRECTORY_CREATED], 1

  mov eax, SYS_fsopen
  lea ebx, [ebp + OFF_TMPFS_NAME]
  mov ecx, FSOPEN_CLOEXEC
  int 0x80
  test eax, eax
  js .Lfail_fsopen
  mov DWORD PTR [ebp + OFF_FS_FD], eax

  // Configure tmpfs through the owned i386 key/value strings.
  mov eax, SYS_fsconfig
  mov ebx, DWORD PTR [ebp + OFF_FS_FD]
  mov ecx, FSCONFIG_SET_STRING
  lea edx, [ebp + OFF_SIZE_KEY]
  lea esi, [ebp + OFF_SIZE_VALUE]
  xor edi, edi
  int 0x80
  test eax, eax
  js .Lfail_fsconfig_option

  mov eax, SYS_fsconfig
  mov ebx, DWORD PTR [ebp + OFF_FS_FD]
  mov ecx, FSCONFIG_CMD_CREATE
  xor edx, edx
  xor esi, esi
  xor edi, edi
  int 0x80
  test eax, eax
  js .Lfail_fsconfig_create

  mov eax, SYS_fsmount
  mov ebx, DWORD PTR [ebp + OFF_FS_FD]
  mov ecx, FSMOUNT_CLOEXEC
  mov edx, (MS_NOSUID | MS_NODEV)
  int 0x80
  test eax, eax
  js .Lfail_fsmount
  mov DWORD PTR [ebp + OFF_MOUNT_FD], eax

  // The source path is empty because mount_fd names the tree; target is the
  // dedicated guest mountpoint.
  mov eax, SYS_move_mount
  mov ebx, DWORD PTR [ebp + OFF_MOUNT_FD]
  lea ecx, [ebp + OFF_EMPTY_PATH]
  mov edx, AT_FDCWD
  lea esi, [ebp + OFF_MOUNT_DIRECTORY]
  mov edi, MOVE_MOUNT_F_EMPTY_PATH
  int 0x80
  test eax, eax
  js .Lfail_move_mount
  mov DWORD PTR [ebp + OFF_MOUNT_ATTACHED], 1

  // These calls exercise the remaining path translations over the mounted
  // filesystem. Setting NOEXEC does not interfere with the file I/O test.
  mov eax, SYS_open_tree
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_MOUNT_DIRECTORY]
  mov edx, OPEN_TREE_CLOEXEC
  int 0x80
  test eax, eax
  js .Lfail_open_tree
  mov ebx, eax
  mov eax, SYS_close
  int 0x80

  mov eax, SYS_fspick
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_MOUNT_DIRECTORY]
  mov edx, FSOPEN_CLOEXEC
  int 0x80
  test eax, eax
  js .Lfail_fspick
  mov ebx, eax
  mov eax, SYS_close
  int 0x80

  mov eax, SYS_mount_setattr
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_MOUNT_DIRECTORY]
  xor edx, edx
  lea esi, [ebp + OFF_MOUNT_ATTRIBUTE]
  mov edi, MOUNT_ATTR_SIZE_VER0
  int 0x80
  test eax, eax
  js .Lfail_mount_setattr

  // Create, write, rewind, and read a file on the newly attached tmpfs.
  mov eax, SYS_openat
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_TEST_FILE]
  mov edx, (O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC)
  mov esi, 0600
  int 0x80
  test eax, eax
  js .Lfail_open_file
  mov DWORD PTR [ebp + OFF_FILE_FD], eax

  mov eax, SYS_write
  mov ebx, DWORD PTR [ebp + OFF_FILE_FD]
  lea ecx, [ebp + OFF_TEST_DATA]
  mov edx, DATA_LEN
  int 0x80
  cmp eax, DATA_LEN
  jne .Lfail_write_file

  mov eax, 19                    // i386 lseek(fd, 0, SEEK_SET)
  mov ebx, DWORD PTR [ebp + OFF_FILE_FD]
  xor ecx, ecx
  xor edx, edx
  int 0x80
  test eax, eax
  js .Lfail_seek_file

  mov eax, SYS_read
  mov ebx, DWORD PTR [ebp + OFF_FILE_FD]
  lea ecx, [ebp + OFF_READ_BUFFER]
  mov edx, DATA_LEN
  int 0x80
  cmp eax, DATA_LEN
  jne .Lfail_read_file

  lea esi, [ebp + OFF_READ_BUFFER]
  lea edi, [ebp + OFF_TEST_DATA]
  mov ecx, DATA_LEN
  repe cmpsb
  jne .Lfail_compare_file

  mov eax, SYS_close
  mov ebx, DWORD PTR [ebp + OFF_FILE_FD]
  int 0x80
  test eax, eax
  js .Lfail_close_file
  mov DWORD PTR [ebp + OFF_FILE_FD], -1

  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_TEST_FILE]
  xor edx, edx
  int 0x80
  test eax, eax
  js .Lfail_unlink_file

  mov eax, SYS_close
  mov ebx, DWORD PTR [ebp + OFF_MOUNT_FD]
  int 0x80
  test eax, eax
  js .Lfail_close_mount
  mov DWORD PTR [ebp + OFF_MOUNT_FD], -1

  mov eax, SYS_close
  mov ebx, DWORD PTR [ebp + OFF_FS_FD]
  int 0x80
  test eax, eax
  js .Lfail_close_fs
  mov DWORD PTR [ebp + OFF_FS_FD], -1

  mov eax, SYS_umount2
  lea ebx, [ebp + OFF_MOUNT_DIRECTORY]
  mov ecx, MNT_DETACH
  int 0x80
  test eax, eax
  js .Lfail_umount
  mov DWORD PTR [ebp + OFF_MOUNT_ATTACHED], 0

  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_MOUNT_DIRECTORY]
  mov edx, AT_REMOVEDIR
  int 0x80
  test eax, eax
  js .Lfail_rmdir
  mov DWORD PTR [ebp + OFF_DIRECTORY_CREATED], 0

  mov eax, SYS_write
  mov ebx, 1
  lea ecx, [ebp + OFF_SUCCESS]
  mov edx, SUCCESS_LEN
  int 0x80
  cmp eax, SUCCESS_LEN
  jne .Lfail_success_write

  mov eax, SYS_exit
  mov ebx, 7
  int 0x80

.Lfail_mkdir:             mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 1; jmp .Lcleanup
.Lfail_fsopen:            mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 2; jmp .Lcleanup
.Lfail_fsconfig_option:   mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 3; jmp .Lcleanup
.Lfail_fsconfig_create:   mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 4; jmp .Lcleanup
.Lfail_fsmount:           mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 5; jmp .Lcleanup
.Lfail_move_mount:        mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 6; jmp .Lcleanup
.Lfail_open_tree:         mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 7; jmp .Lcleanup
.Lfail_fspick:            mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 8; jmp .Lcleanup
.Lfail_mount_setattr:     mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 9; jmp .Lcleanup
.Lfail_open_file:         mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 10; jmp .Lcleanup
.Lfail_write_file:        mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 11; jmp .Lcleanup
.Lfail_seek_file:         mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 12; jmp .Lcleanup
.Lfail_read_file:         mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 13; jmp .Lcleanup
.Lfail_compare_file:      mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 14; jmp .Lcleanup
.Lfail_close_file:        mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 15; jmp .Lcleanup
.Lfail_unlink_file:       mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 16; jmp .Lcleanup
.Lfail_close_mount:       mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 17; jmp .Lcleanup
.Lfail_close_fs:          mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 18; jmp .Lcleanup
.Lfail_umount:            mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 19; jmp .Lcleanup
.Lfail_rmdir:             mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 20; jmp .Lcleanup
.Lfail_success_write:     mov DWORD PTR [ebp + OFF_FAILURE_STAGE], 21

.Lcleanup:
  mov ebx, DWORD PTR [ebp + OFF_FILE_FD]
  cmp ebx, -1
  je .Lcleanup_mount_fd
  mov eax, SYS_close
  int 0x80
.Lcleanup_mount_fd:
  mov ebx, DWORD PTR [ebp + OFF_MOUNT_FD]
  cmp ebx, -1
  je .Lcleanup_fs_fd
  mov eax, SYS_close
  int 0x80
.Lcleanup_fs_fd:
  mov ebx, DWORD PTR [ebp + OFF_FS_FD]
  cmp ebx, -1
  je .Lcleanup_mount
  mov eax, SYS_close
  int 0x80
.Lcleanup_mount:
  cmp DWORD PTR [ebp + OFF_MOUNT_ATTACHED], 0
  je .Lcleanup_directory
  mov eax, SYS_umount2
  lea ebx, [ebp + OFF_MOUNT_DIRECTORY]
  mov ecx, MNT_DETACH
  int 0x80
.Lcleanup_directory:
  cmp DWORD PTR [ebp + OFF_DIRECTORY_CREATED], 0
  je .Lexit_failure
  mov eax, SYS_unlinkat
  mov ebx, AT_FDCWD
  lea ecx, [ebp + OFF_MOUNT_DIRECTORY]
  mov edx, AT_REMOVEDIR
  int 0x80
.Lexit_failure:
  mov eax, SYS_exit
  mov ebx, DWORD PTR [ebp + OFF_FAILURE_STAGE]
  int 0x80
  ud2
.size _start, .-_start

.section .rodata
mount_directory:
  .asciz "/tmp/fex-i386-mount-context-20261113"
tmpfs_name:
  .asciz "tmpfs"
size_key:
  .asciz "size"
size_value:
  .asciz "65536"
empty_path:
  .asciz ""
test_file:
  .asciz "/tmp/fex-i386-mount-context-20261113/marker"
test_data:
  .ascii "fscontext-data\n"
test_data_end:
success:
  .ascii "I386_MOUNT_CONTEXT_OK\n"
success_end:

.section .data
.balign 8
mount_attribute:
  .quad MOUNT_ATTR_NOEXEC
  .quad 0
  .quad 0
  .quad 0

.section .bss
.balign 4
fs_fd:
  .long 0
mount_fd:
  .long 0
file_fd:
  .long 0
directory_created:
  .long 0
mount_attached:
  .long 0
failure_stage:
  .long 0
read_buffer:
  .zero DATA_LEN

.section .note.GNU-stack,"",@progbits
