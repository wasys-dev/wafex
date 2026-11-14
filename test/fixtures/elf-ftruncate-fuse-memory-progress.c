// SPDX-License-Identifier: MIT
//
// Exercise a file-size mutation whose filesystem service re-enters the same
// process. The FUSE daemon replies to SETATTR only after another guest thread
// has accessed memory, so holding the process-wide guest-memory guard across
// ftruncate deadlocks this fixture.
//
// Build: cc -O2 -pthread test/fixtures/elf-ftruncate-fuse-memory-progress.c -o /tmp/elf-ftruncate-fuse-memory-progress

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum {
  TestRootInode = 1,
  TestFileInode = 2,
  MutationWatchdogSeconds = 15,
};

static int FuseFD = -1;
static _Atomic int StopThreads;
static _Atomic int SetattrReceived;
static _Atomic int WorkerCompleted;
static _Atomic int SetattrReplyStatus;
static uint64_t FileSize;
static volatile sig_atomic_t WatchdogExpired;

static void HandleWatchdog(int Signal) {
  (void)Signal;
  WatchdogExpired = 1;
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
  int IOVCount = PayloadSize == 0 ? 1 : 2;
  ssize_t Result;
  do {
    Result = writev(FuseFD, IOV, IOVCount);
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
    Output.max_write = 4096;
    Output.max_background = 16;
    Output.congestion_threshold = 12;
    return SendFuseReply(Header->unique, 0, &Output, sizeof(Output));
  }
  case FUSE_LOOKUP: {
    if (Header->nodeid != TestRootInode || PayloadSize == 0 || Payload[0] != 'f' ||
        PayloadSize < 5 || memcmp(Payload, "file\0", 5) != 0) {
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
  case FUSE_SETATTR: {
    if (Header->nodeid != TestFileInode || PayloadSize < sizeof(struct fuse_setattr_in)) {
      return SendFuseReply(Header->unique, -EINVAL, NULL, 0);
    }
    const struct fuse_setattr_in *Input = (const struct fuse_setattr_in *)Payload;
    if ((Input->valid & FATTR_SIZE) == 0) {
      return SendFuseReply(Header->unique, -EINVAL, NULL, 0);
    }
    FileSize = Input->size;
    atomic_store_explicit(&SetattrReceived, 1, memory_order_release);
    struct timespec Now;
    clock_gettime(CLOCK_MONOTONIC, &Now);
    const time_t Deadline = Now.tv_sec + MutationWatchdogSeconds - 1;
    while (!atomic_load_explicit(&WorkerCompleted, memory_order_acquire) &&
           !atomic_load_explicit(&StopThreads, memory_order_acquire)) {
      clock_gettime(CLOCK_MONOTONIC, &Now);
      if (Now.tv_sec >= Deadline) {
        atomic_store_explicit(&SetattrReplyStatus, -ETIMEDOUT, memory_order_release);
        return SendFuseReply(Header->unique, -ETIMEDOUT, NULL, 0);
      }
      sched_yield();
    }
    if (!atomic_load_explicit(&WorkerCompleted, memory_order_acquire)) {
      atomic_store_explicit(&SetattrReplyStatus, -EIO, memory_order_release);
      return SendFuseReply(Header->unique, -EIO, NULL, 0);
    }
    atomic_store_explicit(&SetattrReplyStatus, 0, memory_order_release);
    return ReplyAttr(Header->unique, TestFileInode);
  }
  case FUSE_FLUSH:
  case FUSE_RELEASE:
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
  unsigned char Buffer[65536];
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
  static volatile unsigned char Memory[4096];
  while (!atomic_load_explicit(&SetattrReceived, memory_order_acquire) &&
         !atomic_load_explicit(&StopThreads, memory_order_acquire)) {
    sched_yield();
  }
  if (!atomic_load_explicit(&SetattrReceived, memory_order_acquire)) {
    return NULL;
  }
  for (size_t I = 0; I < sizeof(Memory); ++I) {
    Memory[I] = (unsigned char)(I ^ 0x5a);
  }
  for (size_t I = 0; I < sizeof(Memory); ++I) {
    if (Memory[I] != (unsigned char)(I ^ 0x5a)) {
      atomic_store_explicit(&StopThreads, 1, memory_order_release);
      return NULL;
    }
  }
  atomic_store_explicit(&WorkerCompleted, 1, memory_order_release);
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
  if (FuseFD >= 0) {
    close(FuseFD);
    FuseFD = -1;
  }
  if (MountPath != NULL && rmdir(MountPath) != 0 && errno != ENOENT) {
    perror("rmdir");
    Failed = 1;
  }
  return Failed;
}

int main(void) {
  char MountPath[] = "/tmp/fex-ftruncate-fuse-XXXXXX";
  int Mounted = 0;
  int ServerStarted = 0;
  int WorkerStarted = 0;
  pthread_t ServerThread;
  pthread_t WorkerThread;
  int Result = 1;

  sigset_t AlarmSet;
  sigemptyset(&AlarmSet);
  sigaddset(&AlarmSet, SIGALRM);
  pthread_sigmask(SIG_BLOCK, &AlarmSet, NULL);

  struct sigaction Action = {};
  Action.sa_handler = HandleWatchdog;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGALRM, &Action, NULL) != 0) {
    perror("sigaction");
    goto Cleanup;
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

  char MountOptions[128];
  const int MountOptionsLength = snprintf(MountOptions, sizeof(MountOptions), "fd=%d,rootmode=40000,user_id=%u,group_id=%u,max_read=4096",
                                          FuseFD, (unsigned)getuid(), (unsigned)getgid());
  if (MountOptionsLength < 0 || (size_t)MountOptionsLength >= sizeof(MountOptions)) {
    fprintf(stderr, "mount options overflow\n");
    goto Cleanup;
  }
  if (mount("fex-memory-guard", MountPath, "fuse", MS_NOSUID | MS_NODEV, MountOptions) != 0) {
    fprintf(stderr, "SKIP: FUSE mount unavailable: %s\n", strerror(errno));
    Result = 77;
    goto Cleanup;
  }
  Mounted = 1;

  char FilePath[256];
  const int FilePathLength = snprintf(FilePath, sizeof(FilePath), "%s/file", MountPath);
  if (FilePathLength < 0 || (size_t)FilePathLength >= sizeof(FilePath)) {
    fprintf(stderr, "file path overflow\n");
    goto Cleanup;
  }
  const int FileFD = open(FilePath, O_RDWR | O_CLOEXEC);
  if (FileFD < 0) {
    perror("open FUSE file");
    goto Cleanup;
  }
  if (pthread_create(&WorkerThread, NULL, GuestMemoryWorker, NULL) != 0) {
    perror("pthread_create memory worker");
    close(FileFD);
    goto Cleanup;
  }
  WorkerStarted = 1;

  // Keep the watchdog signal blocked in the FUSE server and guest-memory
  // worker so it interrupts the thread blocked in ftruncate.
  pthread_sigmask(SIG_UNBLOCK, &AlarmSet, NULL);
  alarm(MutationWatchdogSeconds);
  errno = 0;
  const int TruncateResult = ftruncate(FileFD, 4096);
  const int TruncateError = errno;
  alarm(0);
  if (TruncateResult != 0 || WatchdogExpired || atomic_load_explicit(&SetattrReplyStatus, memory_order_acquire) != 0 ||
      !atomic_load_explicit(&WorkerCompleted, memory_order_acquire)) {
    fprintf(stderr, "FAIL: ftruncate=%d errno=%d watchdog=%d setattr_status=%d worker=%d\n", TruncateResult, TruncateError,
            (int)WatchdogExpired, atomic_load_explicit(&SetattrReplyStatus, memory_order_acquire),
            atomic_load_explicit(&WorkerCompleted, memory_order_acquire));
    close(FileFD);
    goto Cleanup;
  }
  if (close(FileFD) != 0) {
    perror("close FUSE file");
    goto Cleanup;
  }

  printf("FTRUNCATE_FUSE_MEMORY_PROGRESS_OK\n");
  Result = 0;

Cleanup:
  if (CleanupMount(MountPath, Mounted, ServerThread, ServerStarted, WorkerThread, WorkerStarted) != 0 && Result == 0) {
    Result = 1;
  }
  return Result;
}
