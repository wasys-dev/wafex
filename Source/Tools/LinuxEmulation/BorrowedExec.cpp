// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/BorrowedExec.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include <cerrno>
#include <fcntl.h>
#include <new>
#include <stdexcept>
#include <string>
#include <sys/syscall.h>
#include <vector>

namespace FEX::HLE {

struct BorrowedExec::State {
  std::string Path;
  std::vector<std::string> Arguments;
  std::vector<std::string> Environment;
  std::vector<char*> ArgumentPointers;
  std::vector<char*> EnvironmentPointers;
  bool NullArguments {};
  bool NullEnvironment {};
  int InheritedChildFD {-1};
};

namespace {
void CopyVector(char* const* Source, std::vector<std::string>& Strings, std::vector<char*>& Pointers) {
  if (!Source) {
    return;
  }
  for (auto* const* Item = Source; *Item; ++Item) {
    Strings.emplace_back(*Item);
  }
  // Build pointers only after all strings are in their final vector locations.
  // In particular, short strings may reside inside the vector elements.
  Pointers.reserve(Strings.size() + 1);
  for (auto& String : Strings) {
    Pointers.push_back(String.data());
  }
  Pointers.push_back(nullptr);
}
} // namespace

BorrowedExec::BorrowedExec() noexcept = default;
BorrowedExec::~BorrowedExec() = default;

int BorrowedExec::Capture(const char* Path, char* const* Argv, char* const* Envp, int InheritedChildFD) noexcept {
  if (Pending) {
    return EBUSY;
  }
  if (!Path) {
    return EFAULT;
  }
  try {
    auto Next = std::make_unique<State>();
    Next->Path = Path;
    Next->NullArguments = !Argv;
    Next->NullEnvironment = !Envp;
    Next->InheritedChildFD = InheritedChildFD;
    CopyVector(Argv, Next->Arguments, Next->ArgumentPointers);
    CopyVector(Envp, Next->Environment, Next->EnvironmentPointers);
    Pending = std::move(Next);
    return 0;
  } catch (const std::bad_alloc&) {
    return ENOMEM;
  } catch (const std::length_error&) {
    return E2BIG;
  }
}

bool BorrowedExec::Ready() const noexcept {
  return static_cast<bool>(Pending);
}

long BorrowedExec::Execute() const noexcept {
  if (!Pending) {
    return -EINVAL;
  }
  const int SavedErrno = errno;
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_execveat, AT_FDCWD, reinterpret_cast<long>(Pending->Path.c_str()),
                                        reinterpret_cast<long>(Pending->NullArguments ? nullptr : Pending->ArgumentPointers.data()),
                                        reinterpret_cast<long>(Pending->NullEnvironment ? nullptr : Pending->EnvironmentPointers.data()), 0);
  const int HostError = errno;
  const long RawResult = Result == -1 ? -static_cast<long>(HostError != 0 ? HostError : EIO) : Result;
  errno = SavedErrno;
  return RawResult;
}

void BorrowedExec::ResetAfterFailedExec() noexcept {
  if (Pending && Pending->InheritedChildFD >= 0) {
    const int SavedErrno = errno;
    (void)::close(Pending->InheritedChildFD);
    errno = SavedErrno;
  }
  Pending.reset();
}

} // namespace FEX::HLE
