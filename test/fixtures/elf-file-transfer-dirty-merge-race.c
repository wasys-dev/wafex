// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none -pthread \
 *   test/fixtures/elf-file-transfer-dirty-merge-race.c -o /tmp/elf-file-transfer-dirty-merge-race
 */
// Exercise a shared mapping store after copy_file_range has reached that byte.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define COPY_SIZE (64u * 1024u * 1024u)
#define MARKER_OFFSET (COPY_SIZE / 2u)
#define PAGE_SIZE 4096u

struct writer_state {
  int destination_fd;
  unsigned char* mapping;
  atomic_int started;
  atomic_int copy_returned;
  atomic_int wrote;
  atomic_int error;
};

static int fail(const char* stage) {
  fprintf(stderr, "FILE_TRANSFER_DIRTY_MERGE_RACE_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

static int write_all_at(int fd, const unsigned char* bytes, size_t length, off_t offset) {
  size_t done = 0;
  while (done < length) {
    ssize_t result = pwrite(fd, bytes + done, length - done, offset + (off_t)done);
    if (result < 0 && errno == EINTR) continue;
    if (result <= 0) return -1;
    done += (size_t)result;
  }
  return 0;
}

static void* write_after_copy_reaches_midpoint(void* opaque) {
  struct writer_state* state = (struct writer_state*)opaque;
  unsigned char observed = 0;
  while (!atomic_load_explicit(&state->started, memory_order_acquire)) {}
  while (!atomic_load_explicit(&state->copy_returned, memory_order_acquire)) {
    ssize_t result = pread(state->destination_fd, &observed, 1, (off_t)MARKER_OFFSET);
    if (result < 0 && errno == EINTR) continue;
    if (result != 1) {
      atomic_store_explicit(&state->error, errno != 0 ? errno : EIO, memory_order_release);
      return NULL;
    }
    if (observed == 'H') {
      state->mapping[MARKER_OFFSET] = 'G';
      atomic_store_explicit(&state->wrote, 1, memory_order_release);
      return NULL;
    }
  }
  return NULL;
}

int main(void) {
  char source_path[] = "/tmp/fex-copy-range-race-source-XXXXXX";
  char destination_path[] = "/tmp/fex-copy-range-race-destination-XXXXXX";
  int source = -1;
  int destination = -1;
  int mapping_fd = -1;
  unsigned char* mapping = MAP_FAILED;
  unsigned char block[64 * 1024];
  memset(block, 'A', sizeof(block));
  int status = 1;
  const char* stage = "unknown";
  struct writer_state writer = {0};
  pthread_t thread;
  int thread_started = 0;

  source = mkstemp(source_path);
  if (source < 0) { stage = "create source"; goto cleanup; }
  destination = mkstemp(destination_path);
  if (destination < 0) { stage = "create destination"; goto cleanup; }
  for (uint64_t offset = 0; offset < COPY_SIZE; offset += sizeof(block)) {
    if (write_all_at(source, block, sizeof(block), (off_t)offset) != 0) { stage = "fill source"; goto cleanup; }
  }
  if (pwrite(source, "H", 1, (off_t)MARKER_OFFSET) != 1 || ftruncate(destination, COPY_SIZE) != 0) {
    stage = "initialize files";
    goto cleanup;
  }
  if (close(source) != 0) { source = -1; stage = "close source writer"; goto cleanup; }
  source = open(source_path, O_RDONLY | O_CLOEXEC);
  if (source < 0) { stage = "open source"; goto cleanup; }
  if (close(destination) != 0) { destination = -1; stage = "close destination writer"; goto cleanup; }
  destination = open(destination_path, O_RDWR | O_CLOEXEC);
  mapping_fd = open(destination_path, O_RDWR | O_CLOEXEC);
  if (destination < 0 || mapping_fd < 0) { stage = "open destination"; goto cleanup; }
  mapping = mmap(NULL, COPY_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mapping_fd, 0);
  if (mapping == MAP_FAILED) { stage = "map destination"; goto cleanup; }

  writer.destination_fd = destination;
  writer.mapping = mapping;
  atomic_init(&writer.started, 0);
  atomic_init(&writer.copy_returned, 0);
  atomic_init(&writer.wrote, 0);
  atomic_init(&writer.error, 0);
  if (pthread_create(&thread, NULL, write_after_copy_reaches_midpoint, &writer) != 0) {
    stage = "create writer";
    goto cleanup;
  }
  thread_started = 1;

  off_t input_offset = 0;
  off_t output_offset = 0;
  atomic_store_explicit(&writer.started, 1, memory_order_release);
  ssize_t copied = copy_file_range(source, &input_offset, destination, &output_offset, COPY_SIZE, 0);
  atomic_store_explicit(&writer.copy_returned, 1, memory_order_release);
  if (pthread_join(thread, NULL) != 0) { thread_started = 0; stage = "join writer"; goto cleanup; }
  thread_started = 0;
  if (atomic_load_explicit(&writer.error, memory_order_acquire) != 0) {
    errno = atomic_load_explicit(&writer.error, memory_order_relaxed);
    stage = "writer pread";
    goto cleanup;
  }
  if (copied != COPY_SIZE || input_offset != COPY_SIZE || output_offset != COPY_SIZE) {
    stage = "copy_file_range";
    if (copied >= 0) errno = EIO;
    goto cleanup;
  }
  if (!atomic_load_explicit(&writer.wrote, memory_order_acquire)) {
    stage = "writer did not observe host copy in progress";
    errno = ETIMEDOUT;
    goto cleanup;
  }
  if (mapping[MARKER_OFFSET] != 'G' || mapping[MARKER_OFFSET + 1] != 'A') {
    stage = "copy readback overwrote concurrent mapped store or missed clean bytes";
    errno = EIO;
    goto cleanup;
  }
  if (msync(mapping + (MARKER_OFFSET & ~(PAGE_SIZE - 1u)), PAGE_SIZE, MS_SYNC) != 0) {
    stage = "flush preserved dirty byte";
    goto cleanup;
  }
  unsigned char persisted = 0;
  if (pread(destination, &persisted, 1, (off_t)MARKER_OFFSET) != 1 || persisted != 'G') {
    stage = "preserved dirty byte reached file";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  status = 0;
  stage = NULL;
cleanup: {
    int saved_errno = errno;
    if (thread_started) {
      atomic_store_explicit(&writer.copy_returned, 1, memory_order_release);
      (void)pthread_join(thread, NULL);
    }
    if (mapping != MAP_FAILED) (void)munmap(mapping, COPY_SIZE);
    if (mapping_fd >= 0) (void)close(mapping_fd);
    if (destination >= 0) (void)close(destination);
    if (source >= 0) (void)close(source);
    (void)unlink(source_path);
    (void)unlink(destination_path);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("FILE_TRANSFER_DIRTY_MERGE_RACE_OK");
#else
  puts("NATIVE_FILE_TRANSFER_DIRTY_MERGE_RACE_OK");
#endif
  return 7;
}
