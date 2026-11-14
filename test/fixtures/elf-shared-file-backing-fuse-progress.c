// SPDX-License-Identifier: MIT
//
// A FUSE read is delayed until another guest thread stores to a different
// already-mapped page in the same shared-file backing chunk. The store must be
// able to take the chunk lock while the new page is being read.
//
// Build: cc -O2 -pthread test/fixtures/elf-shared-file-backing-fuse-progress.c -o /tmp/elf-shared-file-backing-fuse-progress

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum {
  TestRootInode = 1,
  TestFileInode = 2,
  GuestStoreValue = 0xa5,
  ReadWatchdogSeconds = 4,
};

static int FuseFD = -1;
static int FileFD = -1;
static size_t BackendChunkSize;
static size_t FileSize;
static unsigned char *FileData;
static volatile unsigned char *ExistingPage;
static _Atomic int StopThreads;
static _Atomic int EnableDelayedRead;
static _Atomic int TriggerGuestStore;
static _Atomic int GuestStoreCompleted;
static _Atomic int DelayedReadStatus;

static int ParseBackendChunkSize(int Argc, char **Argv, size_t *Size, int *WasDeclared) {
  if (Argc == 1) {
    const long SystemPageSize = sysconf(_SC_PAGESIZE);
    if (SystemPageSize <= 0) {
      return -1;
    }
    *Size = (size_t)SystemPageSize;
    if ((long)*Size != SystemPageSize) {
      return -1;
    }
    *WasDeclared = 0;
    return 0;
  }

  static const char Prefix[] = "--backend-chunk-size=";
  if (Argc != 2 || strncmp(Argv[1], Prefix, sizeof(Prefix) - 1) != 0) {
    return -1;
  }
  const char *Digits = Argv[1] + sizeof(Prefix) - 1;
  if (*Digits == '\0') {
    return -1;
  }
  for (const char *Cursor = Digits; *Cursor != '\0'; ++Cursor) {
    if (*Cursor < '0' || *Cursor > '9') {
      return -1;
    }
  }

  errno = 0;
  char *End = NULL;
  const unsigned long long Parsed = strtoull(Digits, &End, 10);
  const size_t ParsedSize = (size_t)Parsed;
  if (errno == ERANGE || End == Digits || *End != '\0' || Parsed == 0 || (unsigned long long)ParsedSize != Parsed ||
      Parsed % 4096 != 0) {
    return -1;
  }
  *Size = ParsedSize;
  *WasDeclared = 1;
  return 0;
}

static int SendFuseReply(uint64_t Unique, int Error, const void *Payload, size_t PayloadSize) {
  struct fuse_out_header Header = {
    .len = (uint32_t)(sizeof(Header) + PayloadSize),
    .error = Error,
    .unique = Unique,
  };
  struct iovec IOV[2] = {
    {&Header, sizeof(Header)},
    {(void *)Payload, PayloadSize},
  };
  ssize_t Result;
  do {
    Result = writev(FuseFD, IOV, PayloadSize == 0 ? 1 : 2);
  } while (Result < 0 && errno == EINTR);
  return Result == (ssize_t)(sizeof(Header) + PayloadSize) ? 0 : -1;
}

static void FillAttr(struct fuse_attr *Attr, uint64_t Inode) {
  memset(Attr, 0, sizeof(*Attr));
  Attr->ino = Inode;
  Attr->size = Inode == TestFileInode ? FileSize : 0;
  Attr->mode = Inode == TestRootInode ? (S_IFDIR | 0755) : (S_IFREG | 0600);
  Attr->nlink = Inode == TestRootInode ? 2 : 1;
  Attr->uid = getuid();
  Attr->gid = getgid();
  Attr->blksize = 4096;
}

static int ReplyAttr(uint64_t Unique, uint64_t Inode) {
  struct fuse_attr_out Output = {};
  FillAttr(&Output.attr, Inode);
  return SendFuseReply(Unique, 0, &Output, sizeof(Output));
}

static int HandleRequest(const unsigned char *Buffer, size_t Length) {
  if (Length < sizeof(struct fuse_in_header)) {
    return -1;
  }
  const struct fuse_in_header *Header = (const struct fuse_in_header *)Buffer;
  const unsigned char *Payload = Buffer + sizeof(*Header);
  const size_t PayloadSize = Length - sizeof(*Header);
  switch (Header->opcode) {
  case FUSE_INIT: {
    if (PayloadSize < sizeof(struct fuse_init_in)) {
      return SendFuseReply(Header->unique, -EINVAL, NULL, 0);
    }
    const struct fuse_init_in *Input = (const struct fuse_init_in *)Payload;
    struct fuse_init_out Output = {};
    Output.major = FUSE_KERNEL_VERSION;
    Output.minor = Input->minor < FUSE_KERNEL_MINOR_VERSION ? Input->minor : FUSE_KERNEL_MINOR_VERSION;
    Output.max_readahead = Input->max_readahead;
    Output.max_write = 65536;
    Output.max_background = 16;
    Output.congestion_threshold = 12;
    return SendFuseReply(Header->unique, 0, &Output, sizeof(Output));
  }
  case FUSE_LOOKUP: {
    if (Header->nodeid != TestRootInode || PayloadSize != 5 || memcmp(Payload, "file\0", 5) != 0) {
      return SendFuseReply(Header->unique, -ENOENT, NULL, 0);
    }
    struct fuse_entry_out Output = {};
    Output.nodeid = TestFileInode;
    Output.generation = 1;
    FillAttr(&Output.attr, TestFileInode);
    return SendFuseReply(Header->unique, 0, &Output, sizeof(Output));
  }
  case FUSE_GETATTR:
    if (Header->nodeid != TestRootInode && Header->nodeid != TestFileInode) {
      return SendFuseReply(Header->unique, -ENOENT, NULL, 0);
    }
    return ReplyAttr(Header->unique, Header->nodeid);
  case FUSE_OPEN: {
    if (Header->nodeid != TestFileInode) {
      return SendFuseReply(Header->unique, -ENOENT, NULL, 0);
    }
    struct fuse_open_out Output = {};
    Output.fh = 1;
    return SendFuseReply(Header->unique, 0, &Output, sizeof(Output));
  }
  case FUSE_READ: {
    if (Header->nodeid != TestFileInode || PayloadSize < sizeof(struct fuse_read_in)) {
      return SendFuseReply(Header->unique, -EINVAL, NULL, 0);
    }
    const struct fuse_read_in *Input = (const struct fuse_read_in *)Payload;
    if (Input->offset > FileSize) {
      return SendFuseReply(Header->unique, 0, NULL, 0);
    }
    int ExpectedStatus = 0;
    if (Input->offset == 0 && atomic_load_explicit(&EnableDelayedRead, memory_order_acquire) &&
        atomic_compare_exchange_strong_explicit(&DelayedReadStatus, &ExpectedStatus, 1, memory_order_acq_rel, memory_order_relaxed)) {
      struct timespec Start;
      clock_gettime(CLOCK_MONOTONIC, &Start);
      const time_t Deadline = Start.tv_sec + ReadWatchdogSeconds;
      atomic_store_explicit(&TriggerGuestStore, 1, memory_order_release);
      while (!atomic_load_explicit(&GuestStoreCompleted, memory_order_acquire) &&
             !atomic_load_explicit(&StopThreads, memory_order_acquire)) {
        struct timespec Now;
        clock_gettime(CLOCK_MONOTONIC, &Now);
        if (Now.tv_sec >= Deadline) {
          atomic_store_explicit(&DelayedReadStatus, -ETIMEDOUT, memory_order_release);
          return SendFuseReply(Header->unique, -ETIMEDOUT, NULL, 0);
        }
        sched_yield();
      }
      if (!atomic_load_explicit(&GuestStoreCompleted, memory_order_acquire)) {
        atomic_store_explicit(&DelayedReadStatus, -EIO, memory_order_release);
        return SendFuseReply(Header->unique, -EIO, NULL, 0);
      }
      atomic_store_explicit(&DelayedReadStatus, 2, memory_order_release);
    }
    const size_t Offset = (size_t)Input->offset;
    const size_t Remaining = FileSize - Offset;
    const size_t ReadSize = Input->size < Remaining ? Input->size : Remaining;
    return SendFuseReply(Header->unique, 0, FileData + Offset, ReadSize);
  }
  case FUSE_WRITE: {
    if (Header->nodeid != TestFileInode || PayloadSize < sizeof(struct fuse_write_in)) {
      return SendFuseReply(Header->unique, -EINVAL, NULL, 0);
    }
    const struct fuse_write_in *Input = (const struct fuse_write_in *)Payload;
    const size_t DataSize = PayloadSize - sizeof(*Input);
    if (Input->offset > FileSize || Input->size > FileSize - Input->offset || Input->size > DataSize) {
      return SendFuseReply(Header->unique, -EIO, NULL, 0);
    }
    memcpy(FileData + Input->offset, Payload + sizeof(*Input), Input->size);
    struct fuse_write_out Output = {.size = Input->size};
    return SendFuseReply(Header->unique, 0, &Output, sizeof(Output));
  }
  case FUSE_FLUSH:
  case FUSE_RELEASE:
  case FUSE_FSYNC:
  case FUSE_ACCESS:
    return SendFuseReply(Header->unique, 0, NULL, 0);
  case FUSE_FORGET:
  case FUSE_BATCH_FORGET:
  case FUSE_DESTROY:
    return 0;
  default:
    return SendFuseReply(Header->unique, -ENOSYS, NULL, 0);
  }
}

static void *FuseServer(void *Unused) {
  (void)Unused;
  unsigned char Buffer[131072];
  for (;;) {
    ssize_t Length;
    do {
      Length = read(FuseFD, Buffer, sizeof(Buffer));
    } while (Length < 0 && errno == EINTR);
    if (Length <= 0) {
      return NULL;
    }
    if (Length >= (ssize_t)sizeof(struct fuse_in_header)) {
      const struct fuse_in_header *Header = (const struct fuse_in_header *)Buffer;
      if (Header->opcode == FUSE_DESTROY) {
        return NULL;
      }
    }
    if (HandleRequest(Buffer, (size_t)Length) != 0) {
      return NULL;
    }
  }
}

static void *GuestMemoryWorker(void *Unused) {
  (void)Unused;
  while (!atomic_load_explicit(&TriggerGuestStore, memory_order_acquire) &&
         !atomic_load_explicit(&StopThreads, memory_order_acquire)) {
    sched_yield();
  }
  if (!atomic_load_explicit(&TriggerGuestStore, memory_order_acquire) || ExistingPage == NULL) {
    return NULL;
  }
  ExistingPage[0] = GuestStoreValue;
  atomic_store_explicit(&GuestStoreCompleted, 1, memory_order_release);
  return NULL;
}

static int CleanupMount(const char *MountPath, int Mounted, pthread_t ServerThread, int ServerStarted, pthread_t WorkerThread,
                        int WorkerStarted) {
  int Failed = 0;
  atomic_store_explicit(&StopThreads, 1, memory_order_release);
  if (Mounted && umount2(MountPath, MNT_DETACH) != 0) {
    perror("umount2");
    Failed = 1;
  }
  if (ServerStarted) {
    pthread_cancel(ServerThread);
    if (pthread_join(ServerThread, NULL) != 0) {
      Failed = 1;
    }
  }
  if (WorkerStarted && pthread_join(WorkerThread, NULL) != 0) {
    Failed = 1;
  }
  if (FileFD >= 0) {
    close(FileFD);
    FileFD = -1;
  }
  if (FuseFD >= 0) {
    close(FuseFD);
    FuseFD = -1;
  }
  if (MountPath != NULL && rmdir(MountPath) != 0 && errno != ENOENT) {
    perror("rmdir");
    Failed = 1;
  }
  free(FileData);
  FileData = NULL;
  return Failed;
}

int main(int Argc, char **Argv) {
  char MountPath[] = "/tmp/fex-shared-file-fuse-XXXXXX";
  int Mounted = 0;
  int ServerStarted = 0;
  int WorkerStarted = 0;
  pthread_t ServerThread;
  pthread_t WorkerThread;
  void *ExistingMapping = MAP_FAILED;
  void *NewMapping = MAP_FAILED;
  int Result = 1;

  int ChunkSizeWasDeclared = 0;
  if (ParseBackendChunkSize(Argc, Argv, &BackendChunkSize, &ChunkSizeWasDeclared) != 0) {
    fprintf(stderr, "Usage: %s [--backend-chunk-size=<positive multiple of 4096>]\n", Argv[0]);
    return 2;
  }
  if (BackendChunkSize <= 4096) {
    if (ChunkSizeWasDeclared) {
      fprintf(stderr, "SKIP: declared backend chunk size %zu cannot place two guest pages in one chunk\n", BackendChunkSize);
    } else {
      fprintf(stderr, "SKIP: system page size %zu cannot place two guest pages in one backing chunk\n", BackendChunkSize);
    }
    return 77;
  }
  if (BackendChunkSize > (1U << 20)) {
    fprintf(stderr, "SKIP: backend chunk size %zu exceeds fixture limit\n", BackendChunkSize);
    return 77;
  }
  if ((BackendChunkSize % 4096) != 0) {
    fprintf(stderr, "SKIP: backend chunk size %zu is not a guest-page multiple\n", BackendChunkSize);
    return 77;
  }
  // When explicitly supplied, this is the test runner's declaration of the
  // known Wasm backing-chunk configuration. It does not alter or prove the
  // host runtime's actual configuration; the delayed FUSE read/store still
  // has to complete for the fixture to pass.
  FileSize = BackendChunkSize;
  FileData = malloc(FileSize);
  if (FileData == NULL) {
    perror("malloc file data");
    goto Cleanup;
  }
  for (size_t I = 0; I < FileSize; ++I) {
    FileData[I] = (unsigned char)(I ^ 0x5a);
  }

  if (mkdtemp(MountPath) == NULL) {
    perror("mkdtemp");
    goto Cleanup;
  }
  FuseFD = open("/dev/fuse", O_RDWR | O_CLOEXEC);
  if (FuseFD < 0) {
    fprintf(stderr, "SKIP: /dev/fuse unavailable: %s\n", strerror(errno));
    Result = 77;
    goto Cleanup;
  }
  if (pthread_create(&ServerThread, NULL, FuseServer, NULL) != 0) {
    perror("pthread_create fuse server");
    goto Cleanup;
  }
  ServerStarted = 1;

  char MountOptions[160];
  const int MountOptionsLength = snprintf(MountOptions, sizeof(MountOptions), "fd=%d,rootmode=40000,user_id=%u,group_id=%u,max_read=65536",
                                          FuseFD, (unsigned)getuid(), (unsigned)getgid());
  if (MountOptionsLength < 0 || (size_t)MountOptionsLength >= sizeof(MountOptions)) {
    fprintf(stderr, "mount options overflow\n");
    goto Cleanup;
  }
  if (mount("fex-shared-file-acquire", MountPath, "fuse", MS_NOSUID | MS_NODEV, MountOptions) != 0) {
    fprintf(stderr, "SKIP: FUSE mount unavailable: %s\n", strerror(errno));
    Result = 77;
    goto Cleanup;
  }
  Mounted = 1;

  char Path[256];
  const int PathLength = snprintf(Path, sizeof(Path), "%s/file", MountPath);
  if (PathLength < 0 || (size_t)PathLength >= sizeof(Path)) {
    fprintf(stderr, "path overflow\n");
    goto Cleanup;
  }
  FileFD = open(Path, O_RDWR | O_CLOEXEC);
  if (FileFD < 0) {
    perror("open FUSE file");
    goto Cleanup;
  }
  ExistingMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, FileFD, 4096);
  if (ExistingMapping == MAP_FAILED) {
    perror("mmap existing page");
    goto Cleanup;
  }
  ExistingPage = ExistingMapping;
  if (ExistingPage[0] != FileData[4096]) {
    fprintf(stderr, "FAIL: initial mapped byte mismatch\n");
    goto Cleanup;
  }
  if (pthread_create(&WorkerThread, NULL, GuestMemoryWorker, NULL) != 0) {
    perror("pthread_create guest-memory worker");
    goto Cleanup;
  }
  WorkerStarted = 1;
  atomic_store_explicit(&EnableDelayedRead, 1, memory_order_release);

  errno = 0;
  NewMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, FileFD, 0);
  if (NewMapping == MAP_FAILED) {
    fprintf(stderr, "FAIL: delayed shared-page read failed errno=%d delayed=%d worker=%d\n", errno,
            atomic_load_explicit(&DelayedReadStatus, memory_order_acquire),
            atomic_load_explicit(&GuestStoreCompleted, memory_order_acquire));
    goto Cleanup;
  }
  if (atomic_load_explicit(&DelayedReadStatus, memory_order_acquire) != 2 ||
      atomic_load_explicit(&GuestStoreCompleted, memory_order_acquire) != 1 || ((volatile unsigned char *)NewMapping)[0] != FileData[0] ||
      ExistingPage[0] != GuestStoreValue) {
    fprintf(stderr, "FAIL: delayed read/store state delayed=%d worker=%d\n",
            atomic_load_explicit(&DelayedReadStatus, memory_order_acquire),
            atomic_load_explicit(&GuestStoreCompleted, memory_order_acquire));
    goto Cleanup;
  }
  if (msync((void *)ExistingMapping, 4096, MS_SYNC) != 0 || FileData[4096] != GuestStoreValue) {
    perror("msync dirty shared page");
    goto Cleanup;
  }

  printf("SHARED_FILE_BACKING_FUSE_PROGRESS_OK\n");
  Result = 0;

Cleanup:
  atomic_store_explicit(&StopThreads, 1, memory_order_release);
  if (WorkerStarted) {
    if (pthread_join(WorkerThread, NULL) != 0) {
      fprintf(stderr, "pthread_join guest-memory worker failed\n");
      if (Result == 0) {
        Result = 1;
      }
    }
    WorkerStarted = 0;
  }
  if (NewMapping != MAP_FAILED) {
    munmap(NewMapping, 4096);
  }
  if (ExistingMapping != MAP_FAILED) {
    munmap(ExistingMapping, 4096);
  }
  ExistingPage = NULL;
  if (CleanupMount(MountPath, Mounted, ServerThread, ServerStarted, WorkerThread, WorkerStarted) != 0 && Result == 0) {
    Result = 1;
  }
  return Result;
}
