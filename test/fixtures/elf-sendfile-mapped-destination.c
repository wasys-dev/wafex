// SPDX-License-Identifier: MIT
/* Build on x86-64 with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *   test/fixtures/elf-sendfile-mapped-destination.c -o /tmp/elf-sendfile-mapped-destination
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <unistd.h>

enum { PageSize = 4096, InputStart = 23, OutputStart = 37, DirtyOffset = 65 };

int main(void) {
  char source_path[] = "/tmp/fex-sendfile-map-source-XXXXXX";
  char output_path[] = "/tmp/fex-sendfile-map-output-XXXXXX";
  int source = -1, output_owner = -1, output = -1, output_alias = -1;
  char* source_mapping = MAP_FAILED;
  char* shared = MAP_FAILED;
  char* clean_private = MAP_FAILED;
  char* cow_private = MAP_FAILED;
  void* executable = MAP_FAILED;
  off_t* read_only_offset = MAP_FAILED;
  // x86 mov eax, imm32; ret
  static const unsigned char OldCode[] = {0xb8, 19, 0, 0, 0, 0xc3};
  static const unsigned char NewCode[] = {0xb8, 73, 0, 0, 0, 0xc3};
  const char* stage = "create files";

  source = mkstemp(source_path);
  output_owner = mkstemp(output_path);
  if (source < 0 || output_owner < 0 || ftruncate(source, PageSize) != 0 || ftruncate(output_owner, PageSize) != 0 ||
      pwrite(output_owner, OldCode, sizeof(OldCode), OutputStart) != sizeof(OldCode)) {
    goto cleanup;
  }

  stage = "populate destination aliases";
  source_mapping = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_SHARED, source, 0);
  shared = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_SHARED, output_owner, 0);
  clean_private = mmap(NULL, PageSize, PROT_READ, MAP_PRIVATE, output_owner, 0);
  cow_private = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, output_owner, 0);
  executable = mmap(NULL, PageSize, PROT_READ | PROT_EXEC, MAP_SHARED, output_owner, 0);
  if (source_mapping == MAP_FAILED || shared == MAP_FAILED || clean_private == MAP_FAILED ||
      cow_private == MAP_FAILED || executable == MAP_FAILED) {
    goto cleanup;
  }
  int (*execute)(void) = (int (*)(void))((char*)executable + OutputStart);
  if (execute() != 19 || memcmp(clean_private + OutputStart, OldCode, sizeof(OldCode)) != 0) {
    errno = EIO;
    goto cleanup;
  }
  shared[DirtyOffset] = 'S';
  cow_private[DirtyOffset] = 'P';
  memcpy(source_mapping + InputStart, NewCode, sizeof(NewCode));
  memcpy(source_mapping + InputStart + sizeof(NewCode), "end", 3);

  stage = "prepare independent writer and duplicated OFD";
  output = open(output_path, O_WRONLY);
  if (output < 0 || (output_alias = dup(output)) < 0 || lseek(output_alias, OutputStart, SEEK_SET) != OutputStart ||
      lseek(source, InputStart + sizeof(NewCode), SEEK_SET) != InputStart + sizeof(NewCode)) {
    goto cleanup;
  }

  stage = "explicit source offset preserves source OFD";
  off_t input_offset = InputStart;
  if (sendfile(output, source, &input_offset, sizeof(NewCode)) != sizeof(NewCode) ||
      input_offset != InputStart + sizeof(NewCode) || lseek(source, 0, SEEK_CUR) != InputStart + sizeof(NewCode) ||
      lseek(output_alias, 0, SEEK_CUR) != OutputStart + sizeof(NewCode)) {
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  stage = "mapped aliases and executable code refresh while private COW survives";
  if (memcmp(shared + OutputStart, NewCode, sizeof(NewCode)) != 0 ||
      memcmp(clean_private + OutputStart, NewCode, sizeof(NewCode)) != 0 ||
      memcmp(cow_private + OutputStart, OldCode, sizeof(OldCode)) != 0 ||
      shared[DirtyOffset] != 'S' || cow_private[DirtyOffset] != 'P' || execute() != 73) {
    errno = EIO;
    goto cleanup;
  }
  stage = "implicit source and destination offsets advance together";
  if (sendfile(output_alias, source, NULL, 3) != 3 || lseek(source, 0, SEEK_CUR) != InputStart + sizeof(NewCode) + 3 ||
      lseek(output, 0, SEEK_CUR) != OutputStart + sizeof(NewCode) + 3 ||
      memcmp(shared + OutputStart + sizeof(NewCode), "end", 3) != 0) {
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  stage = "closed output number remains EBADF";
  int closed_output = dup(source);
  if (closed_output < 0 || close(closed_output) != 0) goto cleanup;
  errno = 0;
  if (sendfile(closed_output, source, NULL, 1) != -1 || errno != EBADF ||
      lseek(source, 0, SEEK_CUR) != InputStart + sizeof(NewCode) + 3) {
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  stage = "offset copyout fault follows data and mapping commit";
  read_only_offset = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (read_only_offset == MAP_FAILED) goto cleanup;
  *read_only_offset = InputStart + sizeof(NewCode);
  if (mprotect(read_only_offset, PageSize, PROT_READ) != 0) goto cleanup;
  errno = 0;
  if (sendfile(output, source, read_only_offset, 3) != -1 || errno != EFAULT ||
      lseek(output_alias, 0, SEEK_CUR) != OutputStart + sizeof(NewCode) + 6 ||
      memcmp(shared + OutputStart + sizeof(NewCode), "endend", 6) != 0) {
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (read_only_offset != MAP_FAILED) (void)munmap(read_only_offset, PageSize);
    if (executable != MAP_FAILED) (void)munmap(executable, PageSize);
    if (cow_private != MAP_FAILED) (void)munmap(cow_private, PageSize);
    if (clean_private != MAP_FAILED) (void)munmap(clean_private, PageSize);
    if (shared != MAP_FAILED) (void)munmap(shared, PageSize);
    if (source_mapping != MAP_FAILED) (void)munmap(source_mapping, PageSize);
    if (output_alias >= 0) (void)close(output_alias);
    if (output >= 0) (void)close(output);
    if (output_owner >= 0) (void)close(output_owner);
    if (source >= 0) (void)close(source);
    (void)unlink(output_path);
    (void)unlink(source_path);
    errno = saved_errno;
  }
  if (stage != NULL) {
    fprintf(stderr, "SENDFILE_MAPPED_DESTINATION_FAIL:%s errno=%d\n", stage, errno);
    return 1;
  }
  puts("SENDFILE_MAPPED_DESTINATION_OK");
  return 0;
}
