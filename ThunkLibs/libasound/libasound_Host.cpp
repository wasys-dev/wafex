// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|asound
$end_info$
*/

#include "AlsaBridgeRuntime.h"
#include "common/Host.h"
#include "Tools/LinuxEmulation/ThunkArguments.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <time.h>
#include <unistd.h>

#include "thunkgen_host_libasound.inl"

namespace {
bool AlsaHostDebugEnabled() noexcept {
  static const bool enabled = []() {
    const char* v = std::getenv("FEX_ALSA_DEBUG");
    return v && v[0] == '1' && v[1] == '\0';
  }();
  return enabled;
}

void LogAlsaHostDebug(const char* fmt, ...) noexcept {
  if (!AlsaHostDebugEnabled()) return;
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n > 0) {
    const size_t len = std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1);
    const ssize_t written = ::write(STDERR_FILENO, buf, len);
    (void)written;
  }
}

bool ShouldLogWriteiDebug() noexcept {
  if (!AlsaHostDebugEnabled()) return false;

  // Keep the detailed bridge logs useful without issuing a stderr write for
  // every PCM period. The runtime's interval summary remains enabled for the
  // whole diagnostic run.
  static std::atomic<unsigned> LoggedWriteiCalls {0};
  unsigned Logged = LoggedWriteiCalls.load(std::memory_order_relaxed);
  while (Logged < 2) {
    if (LoggedWriteiCalls.compare_exchange_weak(Logged, Logged + 1,
                                                 std::memory_order_relaxed)) {
      return true;
    }
  }
  return false;
}

uint64_t MonotonicNowNs() noexcept {
  timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

class HostWriteiTimingScope {
public:
  explicit HostWriteiTimingScope(snd_pcm_t* pcm) noexcept
    : pcm{AlsaHostDebugEnabled() ? pcm : nullptr} {
    if (!this->pcm) return;
    const uint64_t entry_ns = MonotonicNowNs();
    if (entry_ns == 0) {
      this->pcm = nullptr;
      return;
    }
    fex_alsa_debug_host_writei_begin(this->pcm, entry_ns);
    active = true;
  }

  ~HostWriteiTimingScope() {
    if (active) {
      fex_alsa_debug_host_writei_end(pcm, MonotonicNowNs());
    }
  }

  HostWriteiTimingScope(const HostWriteiTimingScope&) = delete;
  HostWriteiTimingScope& operator=(const HostWriteiTimingScope&) = delete;

  bool IsActive() const noexcept {
    return active;
  }

  void RecordGuestCopy(uint64_t start_ns, uint64_t end_ns) noexcept {
    if (active && start_ns != 0 && end_ns >= start_ns) {
      fex_alsa_debug_host_writei_copy(pcm, end_ns - start_ns);
    }
  }

private:
  snd_pcm_t* pcm {};
  bool active {};
};

struct FreeDeleter {
  void operator()(void* p) const noexcept { std::free(p); }
};
template <typename T>
using HostBuf = std::unique_ptr<T[], FreeDeleter>;

template <typename T>
HostBuf<T> AllocHostBuf(size_t count) noexcept {
  if (count == 0 || count > (std::numeric_limits<size_t>::max() / sizeof(T))) return {};
  return HostBuf<T>{static_cast<T*>(std::malloc(count * sizeof(T)))};
}

template <typename T>
bool ReadGuest(const T* guest_ptr, T* out) {
  if (!guest_ptr) return false;
  return Wasm64ReadThunkArguments(out, reinterpret_cast<uint64_t>(guest_ptr), sizeof(T));
}

template <typename T>
bool WriteGuest(T* guest_ptr, const T& val) {
  if (!guest_ptr) return false;
  return Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(guest_ptr), &val, sizeof(T));
}

template <typename T, typename Fn>
int MutateGuestStruct(T* guest_ptr, Fn&& fn) {
  T local{};
  if (!ReadGuest(guest_ptr, &local)) return -EFAULT;
  const int rc = fn(&local);
  if (rc == 0 && !WriteGuest(guest_ptr, local)) return -EFAULT;
  return rc;
}

template <typename ValT, typename Fn>
int HwParamsSetNear(snd_pcm_hw_params_t* params, ValT* val, int* dir, Fn&& fn) {
  snd_pcm_hw_params_t local{};
  ValT lval = 0;
  int ldir = 0;
  if (!ReadGuest(params, &local) || !ReadGuest(val, &lval)) return -EFAULT;
  if (dir && !ReadGuest(dir, &ldir)) return -EFAULT;
  const int rc = fn(&local, &lval, dir ? &ldir : nullptr);
  if (rc == 0) {
    if (!WriteGuest(params, local) || !WriteGuest(val, lval)) return -EFAULT;
    if (dir && !WriteGuest(dir, ldir)) return -EFAULT;
  }
  return rc;
}

template <typename ValT, typename Fn>
int HwParamsGetValDir(const snd_pcm_hw_params_t* params, ValT* val, int* dir, Fn&& fn) {
  snd_pcm_hw_params_t local{};
  if (!ReadGuest(params, &local)) return -EFAULT;
  ValT lval = 0;
  int ldir = 0;
  const int rc = fn(&local, &lval, dir ? &ldir : nullptr);
  if (rc == 0) {
    if (val && !WriteGuest(val, lval)) return -EFAULT;
    if (dir && !WriteGuest(dir, ldir)) return -EFAULT;
  }
  return rc;
}
} // namespace

static int fexfn_impl_libasound_snd_pcm_open(snd_pcm_t** pcmp, const char* name,
                                             snd_pcm_stream_t stream, int mode) {
  if (!pcmp) return -EINVAL;
  char name_buf[256] = {};
  const char* host_name = "default";
  if (name) {
    size_t len = 0;
    if (WafexReadThunkString(name_buf, reinterpret_cast<uint64_t>(name), sizeof(name_buf), &len) ==
        WafexThunkStringReadResult::Success) {
      host_name = name_buf;
    }
  }
  snd_pcm_t* local_pcm = nullptr;
  const int rc = ::snd_pcm_open(&local_pcm, host_name, stream, mode);
  if (rc == 0 && pcmp && !WriteGuest(pcmp, local_pcm)) {
    ::snd_pcm_close(local_pcm);
    return -EFAULT;
  }
  return rc;
}

static int fexfn_impl_libasound_snd_pcm_close(snd_pcm_t* pcm) { return ::snd_pcm_close(pcm); }
static const char* fexfn_impl_libasound_snd_pcm_name(snd_pcm_t* pcm) { return ::snd_pcm_name(pcm); }
static snd_pcm_type_t fexfn_impl_libasound_snd_pcm_type(snd_pcm_t* pcm) { return ::snd_pcm_type(pcm); }
static snd_pcm_stream_t fexfn_impl_libasound_snd_pcm_stream(snd_pcm_t* pcm) { return ::snd_pcm_stream(pcm); }
static snd_pcm_state_t fexfn_impl_libasound_snd_pcm_state(snd_pcm_t* pcm) { return ::snd_pcm_state(pcm); }
static int fexfn_impl_libasound_snd_pcm_prepare(snd_pcm_t* pcm) { return ::snd_pcm_prepare(pcm); }
static int fexfn_impl_libasound_snd_pcm_start(snd_pcm_t* pcm) { return ::snd_pcm_start(pcm); }
static int fexfn_impl_libasound_snd_pcm_drop(snd_pcm_t* pcm) { return ::snd_pcm_drop(pcm); }
static int fexfn_impl_libasound_snd_pcm_drain(snd_pcm_t* pcm) { return ::snd_pcm_drain(pcm); }
static int fexfn_impl_libasound_snd_pcm_pause(snd_pcm_t* pcm, int enable) { return ::snd_pcm_pause(pcm, enable); }
static int fexfn_impl_libasound_snd_pcm_reset(snd_pcm_t* pcm) { return ::snd_pcm_reset(pcm); }
static int fexfn_impl_libasound_snd_pcm_recover(snd_pcm_t* pcm, int err, int silent) { return ::snd_pcm_recover(pcm, err, silent); }
static int fexfn_impl_libasound_snd_pcm_nonblock(snd_pcm_t* pcm, int nonblock) { return ::snd_pcm_nonblock(pcm, nonblock); }

static int fexfn_impl_libasound_snd_pcm_set_params(snd_pcm_t* pcm, snd_pcm_format_t format,
                                                   snd_pcm_access_t access, unsigned int channels,
                                                   unsigned int rate, int soft_resample,
                                                   unsigned int latency) {
  return ::snd_pcm_set_params(pcm, format, access, channels, rate, soft_resample, latency);
}

static size_t fexfn_impl_libasound_snd_pcm_hw_params_sizeof(void) { return ::snd_pcm_hw_params_sizeof(); }
static int fexfn_impl_libasound_snd_pcm_hw_params_malloc(snd_pcm_hw_params_t** ptr) {
  if (!ptr) return -EINVAL;
  snd_pcm_hw_params_t* local = nullptr;
  const int rc = ::snd_pcm_hw_params_malloc(&local);
  if (rc == 0 && ptr && !WriteGuest(ptr, local)) {
    ::snd_pcm_hw_params_free(local);
    return -EFAULT;
  }
  return rc;
}
static void fexfn_impl_libasound_snd_pcm_hw_params_free(snd_pcm_hw_params_t* obj) { ::snd_pcm_hw_params_free(obj); }
static int fexfn_impl_libasound_snd_pcm_hw_params_any(snd_pcm_t* pcm, snd_pcm_hw_params_t* params) {
  if (!params) return -EINVAL;
  snd_pcm_hw_params_t local{};
  const int rc = ::snd_pcm_hw_params_any(pcm, &local);
  if (rc == 0 && !WriteGuest(params, local)) return -EFAULT;
  return rc;
}
static int fexfn_impl_libasound_snd_pcm_hw_params_set_access(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_access_t access) {
  return MutateGuestStruct(params, [&](snd_pcm_hw_params_t* p) {
    return ::snd_pcm_hw_params_set_access(pcm, p, access);
  });
}
static int fexfn_impl_libasound_snd_pcm_hw_params_set_format(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_format_t val) {
  return MutateGuestStruct(params, [&](snd_pcm_hw_params_t* p) {
    return ::snd_pcm_hw_params_set_format(pcm, p, val);
  });
}
static int fexfn_impl_libasound_snd_pcm_hw_params_set_channels(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int val) {
  return MutateGuestStruct(params, [&](snd_pcm_hw_params_t* p) {
    return ::snd_pcm_hw_params_set_channels(pcm, p, val);
  });
}
static int fexfn_impl_libasound_snd_pcm_hw_params_set_rate(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int val, int dir) {
  return MutateGuestStruct(params, [&](snd_pcm_hw_params_t* p) {
    return ::snd_pcm_hw_params_set_rate(pcm, p, val, dir);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_set_rate_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsSetNear(params, val, dir, [&](snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_set_rate_near(pcm, p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val) {
  return HwParamsSetNear(params, val, nullptr, [&](snd_pcm_hw_params_t* p, snd_pcm_uframes_t* v, int*) {
    return ::snd_pcm_hw_params_set_buffer_size_near(pcm, p, v);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_set_period_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val, int* dir) {
  return HwParamsSetNear(params, val, dir, [&](snd_pcm_hw_params_t* p, snd_pcm_uframes_t* v, int* d) {
    return ::snd_pcm_hw_params_set_period_size_near(pcm, p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsSetNear(params, val, dir, [&](snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_set_buffer_time_near(pcm, p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_set_period_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsSetNear(params, val, dir, [&](snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_set_period_time_near(pcm, p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val) {
  return HwParamsGetValDir(params, val, nullptr, [](const snd_pcm_hw_params_t* p, snd_pcm_uframes_t* v, int*) {
    return ::snd_pcm_hw_params_get_buffer_size(p, v);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_period_size(const snd_pcm_hw_params_t* params, snd_pcm_uframes_t* frames, int* dir) {
  return HwParamsGetValDir(params, frames, dir, [](const snd_pcm_hw_params_t* p, snd_pcm_uframes_t* v, int* d) {
    return ::snd_pcm_hw_params_get_period_size(p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_channels(const snd_pcm_hw_params_t* params, unsigned int* val) {
  return HwParamsGetValDir(params, val, nullptr, [](const snd_pcm_hw_params_t* p, unsigned int* v, int*) {
    return ::snd_pcm_hw_params_get_channels(p, v);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_rate(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsGetValDir(params, val, dir, [](const snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_get_rate(p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params(snd_pcm_t* pcm, snd_pcm_hw_params_t* params) {
  return MutateGuestStruct(params, [&](snd_pcm_hw_params_t* p) {
    return ::snd_pcm_hw_params(pcm, p);
  });
}

static size_t fexfn_impl_libasound_snd_pcm_sw_params_sizeof(void) { return ::snd_pcm_sw_params_sizeof(); }
static int fexfn_impl_libasound_snd_pcm_sw_params_malloc(snd_pcm_sw_params_t** ptr) {
  if (!ptr) return -EINVAL;
  snd_pcm_sw_params_t* local = nullptr;
  const int rc = ::snd_pcm_sw_params_malloc(&local);
  if (rc == 0 && ptr && !WriteGuest(ptr, local)) {
    ::snd_pcm_sw_params_free(local);
    return -EFAULT;
  }
  return rc;
}
static void fexfn_impl_libasound_snd_pcm_sw_params_free(snd_pcm_sw_params_t* obj) { ::snd_pcm_sw_params_free(obj); }
static int fexfn_impl_libasound_snd_pcm_sw_params_current(snd_pcm_t* pcm, snd_pcm_sw_params_t* params) {
  if (!params) return -EINVAL;
  snd_pcm_sw_params_t local{};
  const int rc = ::snd_pcm_sw_params_current(pcm, &local);
  if (rc == 0 && !WriteGuest(params, local)) return -EFAULT;
  return rc;
}
static int fexfn_impl_libasound_snd_pcm_sw_params_set_start_threshold(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  return MutateGuestStruct(params, [&](snd_pcm_sw_params_t* p) {
    return ::snd_pcm_sw_params_set_start_threshold(pcm, p, val);
  });
}
static int fexfn_impl_libasound_snd_pcm_sw_params_set_avail_min(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  return MutateGuestStruct(params, [&](snd_pcm_sw_params_t* p) {
    return ::snd_pcm_sw_params_set_avail_min(pcm, p, val);
  });
}
static int fexfn_impl_libasound_snd_pcm_sw_params(snd_pcm_t* pcm, snd_pcm_sw_params_t* params) {
  return MutateGuestStruct(params, [&](snd_pcm_sw_params_t* p) {
    return ::snd_pcm_sw_params(pcm, p);
  });
}

static size_t fexfn_impl_libasound_snd_pcm_info_sizeof(void) { return ::snd_pcm_info_sizeof(); }
static int fexfn_impl_libasound_snd_pcm_info_malloc(snd_pcm_info_t** ptr) {
  if (!ptr) return -EINVAL;
  snd_pcm_info_t* local = nullptr;
  const int rc = ::snd_pcm_info_malloc(&local);
  if (rc == 0 && ptr && !WriteGuest(ptr, local)) {
    ::snd_pcm_info_free(local);
    return -EFAULT;
  }
  return rc;
}
static void fexfn_impl_libasound_snd_pcm_info_free(snd_pcm_info_t* obj) { ::snd_pcm_info_free(obj); }
static int fexfn_impl_libasound_snd_pcm_info(snd_pcm_t* pcm, snd_pcm_info_t* info) {
  if (!info) return -EINVAL;
  snd_pcm_info_t local{};
  const int rc = ::snd_pcm_info(pcm, &local);
  if (rc == 0 && !WriteGuest(info, local)) return -EFAULT;
  return rc;
}

static snd_pcm_sframes_t fexfn_impl_libasound_snd_pcm_writei(snd_pcm_t* pcm, const void* buffer, snd_pcm_uframes_t size) {
  if (!pcm || !buffer) return -EINVAL;
  if (size == 0) return 0;
  HostWriteiTimingScope host_writei_timing{pcm};
  if (size > static_cast<snd_pcm_uframes_t>(std::numeric_limits<snd_pcm_sframes_t>::max())) {
    return -EINVAL;
  }
  const ssize_t total_bytes = ::snd_pcm_frames_to_bytes(pcm, static_cast<snd_pcm_sframes_t>(size));
  if (total_bytes < 0) return total_bytes;
  if (total_bytes == 0) return 0;
  uint8_t stack_buf[16384];
  HostBuf<uint8_t> heap_buf;
  uint8_t* ptr = stack_buf;
  if (static_cast<size_t>(total_bytes) > sizeof(stack_buf)) {
    heap_buf = AllocHostBuf<uint8_t>(static_cast<size_t>(total_bytes));
    if (!heap_buf) return -ENOMEM;
    ptr = heap_buf.get();
  }
  const uint64_t guest_copy_start_ns = host_writei_timing.IsActive() ? MonotonicNowNs() : 0;
  const bool copied = Wasm64ReadThunkArguments(ptr, reinterpret_cast<uint64_t>(buffer),
                                                static_cast<size_t>(total_bytes));
  const uint64_t guest_copy_end_ns = host_writei_timing.IsActive() ? MonotonicNowNs() : 0;
  host_writei_timing.RecordGuestCopy(guest_copy_start_ns, guest_copy_end_ns);
  if (!copied) {
    return -EFAULT;
  }
  const snd_pcm_sframes_t written = ::snd_pcm_writei(pcm, ptr, size);
  const bool log_writei = ShouldLogWriteiDebug();
  if (log_writei) {
    LogAlsaHostDebug("[fex-alsa-host] snd_pcm_writei post-call written=%ld total_bytes=%zd heap=%d\n",
                     static_cast<long>(written), total_bytes, heap_buf ? 1 : 0);
  }
  heap_buf.reset();
  if (log_writei) {
    LogAlsaHostDebug("[fex-alsa-host] snd_pcm_writei post-reset written=%ld\n",
                     static_cast<long>(written));
  }
  return written;
}

static snd_pcm_sframes_t fexfn_impl_libasound_snd_pcm_avail(snd_pcm_t* pcm) { return ::snd_pcm_avail(pcm); }
static snd_pcm_sframes_t fexfn_impl_libasound_snd_pcm_avail_update(snd_pcm_t* pcm) { return ::snd_pcm_avail_update(pcm); }
static int fexfn_impl_libasound_snd_pcm_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* delayp) {
  snd_pcm_sframes_t ld = 0;
  const int rc = ::snd_pcm_delay(pcm, &ld);
  if (rc == 0 && delayp && !WriteGuest(delayp, ld)) return -EFAULT;
  return rc;
}
static int fexfn_impl_libasound_snd_pcm_wait(snd_pcm_t* pcm, int timeout) { return ::snd_pcm_wait(pcm, timeout); }
static ssize_t fexfn_impl_libasound_snd_pcm_frames_to_bytes(snd_pcm_t* pcm, snd_pcm_sframes_t frames) { return ::snd_pcm_frames_to_bytes(pcm, frames); }
static snd_pcm_sframes_t fexfn_impl_libasound_snd_pcm_bytes_to_frames(snd_pcm_t* pcm, ssize_t bytes) { return ::snd_pcm_bytes_to_frames(pcm, bytes); }
static int fexfn_impl_libasound_snd_pcm_format_physical_width(snd_pcm_format_t format) { return ::snd_pcm_format_physical_width(format); }
static const char* fexfn_impl_libasound_snd_strerror(int errnum) { return ::snd_strerror(errnum); }

static int fexfn_impl_libasound_snd_card_next(int* card) {
  int lcard = -1;
  if (!ReadGuest(card, &lcard)) return -EFAULT;
  const int rc = ::snd_card_next(&lcard);
  if (rc == 0 && !WriteGuest(card, lcard)) return -EFAULT;
  return rc;
}

static int fexfn_impl_libasound_snd_card_get_name(int card, char** name) {
  (void)card;
  (void)name;
  return -ENOSYS;
}

static int fexfn_impl_libasound_snd_ctl_open(snd_ctl_t** ctl, const char* name, int mode) {
  if (!ctl) return -EINVAL;
  char name_buf[256] = {};
  const char* host_name = "hw:0";
  if (name) {
    size_t len = 0;
    if (WafexReadThunkString(name_buf, reinterpret_cast<uint64_t>(name), sizeof(name_buf), &len) ==
        WafexThunkStringReadResult::Success) {
      host_name = name_buf;
    }
  }
  snd_ctl_t* local_ctl = nullptr;
  const int rc = ::snd_ctl_open(&local_ctl, host_name, mode);
  if (rc == 0 && ctl && !WriteGuest(ctl, local_ctl)) {
    ::snd_ctl_close(local_ctl);
    return -EFAULT;
  }
  return rc;
}

static int fexfn_impl_libasound_snd_ctl_close(snd_ctl_t* ctl) { return ::snd_ctl_close(ctl); }

static int fexfn_impl_libasound_snd_ctl_pcm_next_device(snd_ctl_t* ctl, int* device) {
  int ldev = -1;
  if (!ReadGuest(device, &ldev)) return -EFAULT;
  const int rc = ::snd_ctl_pcm_next_device(ctl, &ldev);
  if (rc == 0 && !WriteGuest(device, ldev)) return -EFAULT;
  return rc;
}

static int fexfn_impl_libasound_snd_ctl_pcm_info(snd_ctl_t* ctl, snd_pcm_info_t* info) {
  return MutateGuestStruct(info, [&](snd_pcm_info_t* p) {
    return ::snd_ctl_pcm_info(ctl, p);
  });
}

static void fexfn_impl_libasound_snd_pcm_info_set_device(snd_pcm_info_t* obj, unsigned int val) {
  (void)MutateGuestStruct(obj, [&](snd_pcm_info_t* p) {
    ::snd_pcm_info_set_device(p, val);
    return 0;
  });
}

static void fexfn_impl_libasound_snd_pcm_info_set_subdevice(snd_pcm_info_t* obj, unsigned int val) {
  (void)MutateGuestStruct(obj, [&](snd_pcm_info_t* p) {
    ::snd_pcm_info_set_subdevice(p, val);
    return 0;
  });
}

static void fexfn_impl_libasound_snd_pcm_info_set_stream(snd_pcm_info_t* obj, snd_pcm_stream_t val) {
  (void)MutateGuestStruct(obj, [&](snd_pcm_info_t* p) {
    ::snd_pcm_info_set_stream(p, val);
    return 0;
  });
}

static const char* fexfn_impl_libasound_snd_pcm_info_get_name(const snd_pcm_info_t* obj) {
  snd_pcm_info_t local{};
  if (!ReadGuest(obj, &local)) return "";
  return "FEX Virtual PCM";
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_channels_min(const snd_pcm_hw_params_t* params, unsigned int* val) {
  return HwParamsGetValDir(params, val, nullptr, [](const snd_pcm_hw_params_t* p, unsigned int* v, int*) {
    return ::snd_pcm_hw_params_get_channels_min(p, v);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_channels_max(const snd_pcm_hw_params_t* params, unsigned int* val) {
  return HwParamsGetValDir(params, val, nullptr, [](const snd_pcm_hw_params_t* p, unsigned int* v, int*) {
    return ::snd_pcm_hw_params_get_channels_max(p, v);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_rate_min(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsGetValDir(params, val, dir, [](const snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_get_rate_min(p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_hw_params_get_rate_max(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsGetValDir(params, val, dir, [](const snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_get_rate_max(p, v, d);
  });
}

static void fexfn_impl_libasound_snd_pcm_hw_params_get_format_mask(snd_pcm_hw_params_t* params, snd_pcm_format_mask_t* mask) {
  if (!params || !mask) return;
  snd_pcm_hw_params_t local_params{};
  if (!ReadGuest(params, &local_params)) return;
  snd_pcm_format_mask_t local_mask{};
  ::snd_pcm_hw_params_get_format_mask(&local_params, &local_mask);
  (void)WriteGuest(mask, local_mask);
}

static int fexfn_impl_libasound_snd_pcm_hw_params_set_periods_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  return HwParamsSetNear(params, val, dir, [&](snd_pcm_hw_params_t* p, unsigned int* v, int* d) {
    return ::snd_pcm_hw_params_set_periods_near(pcm, p, v, d);
  });
}

static int fexfn_impl_libasound_snd_pcm_sw_params_set_stop_threshold(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  return MutateGuestStruct(params, [&](snd_pcm_sw_params_t* p) {
    return ::snd_pcm_sw_params_set_stop_threshold(pcm, p, val);
  });
}

static snd_pcm_sframes_t fexfn_impl_libasound_snd_pcm_readi(snd_pcm_t* pcm, void* buffer, snd_pcm_uframes_t size) {
  if (!pcm || !buffer) return -EINVAL;
  if (size == 0) return 0;
  if (size > static_cast<snd_pcm_uframes_t>(std::numeric_limits<snd_pcm_sframes_t>::max())) {
    return -EINVAL;
  }
  const ssize_t total_bytes = ::snd_pcm_frames_to_bytes(pcm, static_cast<snd_pcm_sframes_t>(size));
  if (total_bytes < 0) return total_bytes;
  if (total_bytes == 0) return 0;
  uint8_t stack_buf[16384];
  HostBuf<uint8_t> heap_buf;
  uint8_t* ptr = stack_buf;
  if (static_cast<size_t>(total_bytes) > sizeof(stack_buf)) {
    heap_buf = AllocHostBuf<uint8_t>(static_cast<size_t>(total_bytes));
    if (!heap_buf) return -ENOMEM;
    ptr = heap_buf.get();
  }
  const snd_pcm_sframes_t frames = ::snd_pcm_readi(pcm, ptr, size);
  if (frames > 0) {
    const ssize_t read_bytes = ::snd_pcm_frames_to_bytes(pcm, frames);
    if (read_bytes > 0 && read_bytes <= total_bytes &&
        !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(buffer), ptr,
                                 static_cast<size_t>(read_bytes))) {
      return -EFAULT;
    }
  }
  return frames;
}

static snd_pcm_sframes_t fexfn_impl_libasound_snd_pcm_rewind(snd_pcm_t* pcm, snd_pcm_uframes_t frames) {
  return ::snd_pcm_rewind(pcm, frames);
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libasound() {
  return exports;
}
