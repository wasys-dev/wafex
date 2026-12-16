// SPDX-License-Identifier: MIT
#include "AlsaBridgeRuntime.h"
#include "../../include/wafex/AudioBridgeABI.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <sys/uio.h>
#include <unistd.h>

namespace {

bool AlsaDebugEnabled() noexcept {
  static const bool enabled = []() {
    const char* v = std::getenv("FEX_ALSA_DEBUG");
    return v && v[0] == '1' && v[1] == '\0';
  }();
  return enabled;
}

void LogAlsaDebug(const char* fmt, ...) noexcept {
  if (!AlsaDebugEnabled()) return;
  char buf[768];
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

std::mutex g_alsa_mutex;
#if !defined(__wasm__)
FexAudioHostDispatch g_alsa_audio_dispatch{};
#endif

std::atomic<int> g_cached_max_rate{-1};
std::atomic<int> g_cached_max_channels{-1};
std::atomic<int> g_cached_min_period_us{-1};

int ParseClampedEnvInt(const char* name, std::atomic<int>& cache, int default_val, int min_val, int max_val) noexcept {
  const int cached = cache.load(std::memory_order_acquire);
  if (cached >= 0) return cached;
  int parsed = default_val;
  if (const char* v = std::getenv(name); v && v[0] != '\0') {
    char* end = nullptr;
    errno = 0;
    const long raw = std::strtol(v, &end, 10);
    if (errno == 0 && end != v && *end == '\0') {
      if (raw < min_val) {
        parsed = min_val;
      } else if (raw > max_val) {
        parsed = max_val;
      } else {
        parsed = static_cast<int>(raw);
      }
    }
  }
  cache.store(parsed, std::memory_order_release);
  return parsed;
}

unsigned int GetMaxRate() noexcept {
  return static_cast<unsigned int>(
      ParseClampedEnvInt("FEX_ALSA_MAX_RATE", g_cached_max_rate, 96000, 8000, 96000));
}

unsigned int GetMaxChannels() noexcept {
  return static_cast<unsigned int>(
      ParseClampedEnvInt("FEX_ALSA_MAX_CHANNELS", g_cached_max_channels, 2, 1, 2));
}

unsigned int GetMinPeriodUs() noexcept {
  return static_cast<unsigned int>(
      ParseClampedEnvInt("FEX_ALSA_MIN_PERIOD_US", g_cached_min_period_us, 0, 0, 100000));
}

uint32_t FormatToFexAudio(snd_pcm_format_t fmt, uint32_t* out_sample_bytes) noexcept {
  switch (fmt) {
    case SND_PCM_FORMAT_FLOAT_LE:
      if (out_sample_bytes) *out_sample_bytes = 4u;
      return FEX_AUDIO_FORMAT_F32LE;
    case SND_PCM_FORMAT_S32_LE:
      if (out_sample_bytes) *out_sample_bytes = 4u;
      return FEX_AUDIO_FORMAT_S32LE;
    case SND_PCM_FORMAT_U8:
    case SND_PCM_FORMAT_S8:
      if (out_sample_bytes) *out_sample_bytes = 1u;
      return FEX_AUDIO_FORMAT_S16LE;
    case SND_PCM_FORMAT_S16_LE:
    default:
      if (out_sample_bytes) *out_sample_bytes = 2u;
      return FEX_AUDIO_FORMAT_S16LE;
  }
}

} // namespace

#if !defined(__wasm__)
extern "C" {

__attribute__((weak))
void fex_audio_set_host_dispatch(const FexAudioHostDispatch* dispatch) {
  std::lock_guard<std::mutex> lock(g_alsa_mutex);
  if (dispatch) {
    g_alsa_audio_dispatch = *dispatch;
  } else {
    g_alsa_audio_dispatch = FexAudioHostDispatch{};
  }
}

__attribute__((weak))
int32_t fex_audio_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t format,
                              uint64_t ring_guest_ptr, uint32_t capacity_bytes) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_alsa_mutex);
    dispatch = g_alsa_audio_dispatch;
  }
  if (dispatch.stream_open) {
    return dispatch.stream_open(sample_rate, channels, format, ring_guest_ptr, capacity_bytes,
                                dispatch.userdata);
  }
  static std::atomic<int32_t> next_handle{1};
  return next_handle.fetch_add(1, std::memory_order_relaxed);
}

__attribute__((weak))
int32_t fex_audio_stream_write_notify(int32_t handle, uint32_t bytes_written) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_alsa_mutex);
    dispatch = g_alsa_audio_dispatch;
  }
  if (dispatch.stream_write_notify) {
    return dispatch.stream_write_notify(handle, bytes_written, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_audio_stream_pause(int32_t handle, uint32_t paused) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_alsa_mutex);
    dispatch = g_alsa_audio_dispatch;
  }
  if (dispatch.stream_pause) {
    return dispatch.stream_pause(handle, paused, dispatch.userdata);
  }
  return 0;
}

__attribute__((weak))
int32_t fex_audio_stream_close(int32_t handle) {
  FexAudioHostDispatch dispatch{};
  {
    std::lock_guard<std::mutex> lock(g_alsa_mutex);
    dispatch = g_alsa_audio_dispatch;
  }
  if (dispatch.stream_close) {
    return dispatch.stream_close(handle, dispatch.userdata);
  }
  return 0;
}

} // extern "C"
#endif

struct DurationStats {
  uint64_t samples = 0;
  uint64_t over_20ms = 0;
  uint64_t over_100ms = 0;
  uint64_t max_ns = 0;
};

struct WriteiTimingStats {
  DurationStats host_entry_gap;
  DurationStats host_guest_copy;
  DurationStats gap;
  DurationStats runtime_writei;
  DurationStats notify;
};

struct _snd_pcm {
  std::string name;
  snd_pcm_stream_t stream = SND_PCM_STREAM_PLAYBACK;
  int mode = 0;
  snd_pcm_state_t state = SND_PCM_STATE_OPEN;
  snd_pcm_format_t format = SND_PCM_FORMAT_S16_LE;
  snd_pcm_access_t access = SND_PCM_ACCESS_RW_INTERLEAVED;
  unsigned int channels = 2;
  unsigned int rate = 44100;
  snd_pcm_uframes_t buffer_size = 16384;
  snd_pcm_uframes_t period_size = 1024;
  snd_pcm_uframes_t start_threshold = 1;
  snd_pcm_uframes_t avail_min = 1;
  int32_t stream_handle = 0;
  bool uses_linux_device = false;
  int dev_fd = -1;
  std::unique_ptr<uint8_t[]> ring_storage;
  uint32_t ring_capacity = 131072u;
  bool logged_first_write = false;
  uint32_t last_underrun_count = 0;
  uint32_t debug_write_logs = 0;
  uint32_t debug_avail_logs = 0;
  uint64_t written_frames = 0;
  uint64_t consumed_frames = 0;
  uint64_t clock_anchor_ns = 0;
  bool clock_running = false;
  uint64_t stat_avail_calls = 0;
  uint64_t stat_writei_calls = 0;
  uint64_t stat_writei_frames = 0;
  uint64_t stat_writei_partial_calls = 0;
  uint64_t stat_writei_notify_skips = 0;
  uint64_t stat_writei_waits = 0;
  uint64_t stat_writei_last_ns = 0;
  uint64_t stat_writei_max_gap_ns = 0;
  uint64_t stat_last_log_ns = 0;
  std::mutex stat_writei_timing_mutex;
  WriteiTimingStats stat_writei_timing{};
  uint32_t stat_host_writei_active_calls = 0;
  uint64_t stat_host_writei_last_return_ns = 0;
  uint32_t stat_writei_active_calls = 0;
  uint64_t stat_writei_last_return_ns = 0;
  std::mutex io_mutex;
};

struct _snd_ctl {
  int card = 0;
};

namespace {

uint64_t MonotonicNowNs() noexcept {
  struct timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

constexpr uint64_t WriteiSlowThresholdNs = 20'000'000ull;
constexpr uint64_t WriteiVerySlowThresholdNs = 100'000'000ull;

void RecordTimingDuration(uint64_t duration_ns, DurationStats& stats) noexcept {
  ++stats.samples;
  stats.max_ns = std::max(stats.max_ns, duration_ns);
  if (duration_ns > WriteiSlowThresholdNs) ++stats.over_20ms;
  if (duration_ns > WriteiVerySlowThresholdNs) ++stats.over_100ms;
}

void ResetWriteiTimingBaselineLocked(snd_pcm_t* pcm) noexcept {
  if (!pcm) return;
  std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
  pcm->stat_writei_last_return_ns = 0;
  pcm->stat_host_writei_last_return_ns = 0;
}

WriteiTimingStats TakeWriteiTimingStats(snd_pcm_t* pcm) noexcept {
  std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
  const WriteiTimingStats snapshot = pcm->stat_writei_timing;
  pcm->stat_writei_timing = {};
  return snapshot;
}

void EmitWriteiDebugStatsLocked(snd_pcm_t* pcm, uint64_t now_ns,
                                snd_pcm_uframes_t avail, uint64_t delay) noexcept {
  const WriteiTimingStats timing = TakeWriteiTimingStats(pcm);
  LogAlsaDebug("[fex-alsa-stat] avail_calls=%llu writei_calls=%llu writei_frames=%llu partial=%llu notify_skips=%llu waits=%llu max_gap_us=%llu host_gap_n=%llu host_gap_us=%llu host_gap20=%llu host_gap100=%llu host_copy_n=%llu host_copy_us=%llu host_copy20=%llu host_copy100=%llu runtime_gap_n=%llu runtime_gap_us=%llu runtime_gap20=%llu runtime_gap100=%llu runtime_call_n=%llu runtime_call_us=%llu runtime_call20=%llu runtime_call100=%llu notify_n=%llu notify_us=%llu notify20=%llu notify100=%llu rate=%u ch=%u buf=%lu per=%lu avail=%lu delay=%llu state=%d\n",
               static_cast<unsigned long long>(pcm->stat_avail_calls),
               static_cast<unsigned long long>(pcm->stat_writei_calls),
               static_cast<unsigned long long>(pcm->stat_writei_frames),
               static_cast<unsigned long long>(pcm->stat_writei_partial_calls),
               static_cast<unsigned long long>(pcm->stat_writei_notify_skips),
               static_cast<unsigned long long>(pcm->stat_writei_waits),
               static_cast<unsigned long long>(pcm->stat_writei_max_gap_ns / 1000ull),
               static_cast<unsigned long long>(timing.host_entry_gap.samples),
               static_cast<unsigned long long>(timing.host_entry_gap.max_ns / 1000ull),
               static_cast<unsigned long long>(timing.host_entry_gap.over_20ms),
               static_cast<unsigned long long>(timing.host_entry_gap.over_100ms),
               static_cast<unsigned long long>(timing.host_guest_copy.samples),
               static_cast<unsigned long long>(timing.host_guest_copy.max_ns / 1000ull),
               static_cast<unsigned long long>(timing.host_guest_copy.over_20ms),
               static_cast<unsigned long long>(timing.host_guest_copy.over_100ms),
               static_cast<unsigned long long>(timing.gap.samples),
               static_cast<unsigned long long>(timing.gap.max_ns / 1000ull),
               static_cast<unsigned long long>(timing.gap.over_20ms),
               static_cast<unsigned long long>(timing.gap.over_100ms),
               static_cast<unsigned long long>(timing.runtime_writei.samples),
               static_cast<unsigned long long>(timing.runtime_writei.max_ns / 1000ull),
               static_cast<unsigned long long>(timing.runtime_writei.over_20ms),
               static_cast<unsigned long long>(timing.runtime_writei.over_100ms),
               static_cast<unsigned long long>(timing.notify.samples),
               static_cast<unsigned long long>(timing.notify.max_ns / 1000ull),
               static_cast<unsigned long long>(timing.notify.over_20ms),
               static_cast<unsigned long long>(timing.notify.over_100ms),
               pcm->rate, pcm->channels,
               static_cast<unsigned long>(pcm->buffer_size),
               static_cast<unsigned long>(pcm->period_size),
               static_cast<unsigned long>(avail),
               static_cast<unsigned long long>(delay),
               static_cast<int>(pcm->state));
  pcm->stat_avail_calls = 0;
  pcm->stat_writei_calls = 0;
  pcm->stat_writei_frames = 0;
  pcm->stat_writei_partial_calls = 0;
  pcm->stat_writei_notify_skips = 0;
  pcm->stat_writei_waits = 0;
  pcm->stat_writei_max_gap_ns = 0;
  pcm->stat_last_log_ns = now_ns;
}

class WriteiTimingScope {
public:
  WriteiTimingScope(snd_pcm_t* pcm, bool enabled) noexcept
    : pcm{enabled ? pcm : nullptr} {
    if (!this->pcm) return;
    start_ns = MonotonicNowNs();
    if (start_ns == 0) {
      this->pcm = nullptr;
      return;
    }

    std::lock_guard<std::mutex> lock(this->pcm->stat_writei_timing_mutex);
    if (this->pcm->stat_writei_active_calls == 0 &&
        this->pcm->stat_writei_last_return_ns != 0 &&
        start_ns > this->pcm->stat_writei_last_return_ns) {
      const uint64_t gap_ns = start_ns - this->pcm->stat_writei_last_return_ns;
      RecordTimingDuration(gap_ns, this->pcm->stat_writei_timing.gap);
    }
    ++this->pcm->stat_writei_active_calls;
  }

  ~WriteiTimingScope() {
    if (!pcm) return;
    const uint64_t end_ns = MonotonicNowNs();
    std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
    if (end_ns >= start_ns && end_ns != 0) {
      RecordTimingDuration(end_ns - start_ns, pcm->stat_writei_timing.runtime_writei);
      pcm->stat_writei_last_return_ns =
          std::max(pcm->stat_writei_last_return_ns, end_ns);
    }
    if (pcm->stat_writei_active_calls != 0) {
      // The next entry uses this timestamp only when the active count is zero.
      --pcm->stat_writei_active_calls;
    }
  }

  WriteiTimingScope(const WriteiTimingScope&) = delete;
  WriteiTimingScope& operator=(const WriteiTimingScope&) = delete;

private:
  snd_pcm_t* pcm = nullptr;
  uint64_t start_ns = 0;
};

void RecordWriteiNotifyDuration(snd_pcm_t* pcm, uint64_t duration_ns) noexcept {
  std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
  RecordTimingDuration(duration_ns, pcm->stat_writei_timing.notify);
}

extern "C" void fex_alsa_debug_host_writei_begin(snd_pcm_t* pcm, uint64_t entry_ns) noexcept {
  if (!pcm || entry_ns == 0 || !AlsaDebugEnabled()) return;
  std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
  if (pcm->stat_host_writei_active_calls == 0 &&
      pcm->stat_host_writei_last_return_ns != 0 &&
      entry_ns > pcm->stat_host_writei_last_return_ns) {
    RecordTimingDuration(entry_ns - pcm->stat_host_writei_last_return_ns,
                         pcm->stat_writei_timing.host_entry_gap);
  }
  ++pcm->stat_host_writei_active_calls;
}

extern "C" void fex_alsa_debug_host_writei_copy(snd_pcm_t* pcm, uint64_t duration_ns) noexcept {
  if (!pcm || !AlsaDebugEnabled()) return;
  std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
  RecordTimingDuration(duration_ns, pcm->stat_writei_timing.host_guest_copy);
}

extern "C" void fex_alsa_debug_host_writei_end(snd_pcm_t* pcm, uint64_t return_ns) noexcept {
  if (!pcm || !AlsaDebugEnabled()) return;
  std::lock_guard<std::mutex> lock(pcm->stat_writei_timing_mutex);
  if (return_ns != 0) {
    pcm->stat_host_writei_last_return_ns = std::max(pcm->stat_host_writei_last_return_ns, return_ns);
  } else {
    // The scope still began, so always balance its active count. Discard the
    // baseline when the clock failed to avoid recording a misleading gap.
    pcm->stat_host_writei_last_return_ns = 0;
  }
  if (pcm->stat_host_writei_active_calls != 0) {
    --pcm->stat_host_writei_active_calls;
  }
}

void ResetVirtualClockLocked(snd_pcm_t* pcm) noexcept {
  if (!pcm) return;
  pcm->written_frames = 0;
  pcm->consumed_frames = 0;
  pcm->clock_anchor_ns = 0;
  pcm->clock_running = false;
  pcm->stat_writei_last_ns = 0;
  if (AlsaDebugEnabled()) {
    ResetWriteiTimingBaselineLocked(pcm);
  }
}

void AdvanceVirtualClockLocked(snd_pcm_t* pcm) noexcept {
  if (!pcm || !pcm->clock_running || pcm->state != SND_PCM_STATE_RUNNING || pcm->rate == 0) {
    return;
  }
  const uint64_t now_ns = MonotonicNowNs();
  if (now_ns == 0 || pcm->clock_anchor_ns == 0 || now_ns <= pcm->clock_anchor_ns) {
    return;
  }
  const uint64_t elapsed_ns = now_ns - pcm->clock_anchor_ns;
  const uint64_t played =
      static_cast<uint64_t>((static_cast<__uint128_t>(elapsed_ns) * pcm->rate) / 1000000000ull);
  if (played == 0) {
    return;
  }
  const uint64_t queued =
      (pcm->written_frames > pcm->consumed_frames) ? (pcm->written_frames - pcm->consumed_frames) : 0ull;
  if (played >= queued) {
    pcm->consumed_frames = pcm->written_frames;
    pcm->clock_anchor_ns = now_ns;
  } else {
    pcm->consumed_frames += played;
    pcm->clock_anchor_ns +=
        static_cast<uint64_t>((static_cast<__uint128_t>(played) * 1000000000ull) / pcm->rate);
  }
}

snd_pcm_uframes_t MinPeriodFramesForRate(unsigned int rate) noexcept {
  const unsigned int min_period_us = GetMinPeriodUs();
  if (min_period_us == 0u || rate == 0u) return 0ul;
  return static_cast<snd_pcm_uframes_t>(
      (static_cast<uint64_t>(rate) * min_period_us) / 1000000ull);
}

snd_pcm_uframes_t MaxRingFramesForParams(snd_pcm_format_t format, unsigned int channels,
                                         uint32_t ring_capacity) noexcept {
  if (channels == 0 || ring_capacity == 0) return 0;
  uint32_t sample_bytes = 2u;
  (void)FormatToFexAudio(format, &sample_bytes);
  const uint32_t frame_bytes = channels * sample_bytes;
  return frame_bytes > 0 ? static_cast<snd_pcm_uframes_t>(ring_capacity / frame_bytes) : 0ul;
}

uint64_t QueuedFramesLocked(snd_pcm_t* pcm) noexcept {
  if (!pcm) return 0;
  AdvanceVirtualClockLocked(pcm);
  uint64_t clock_queued =
      (pcm->written_frames > pcm->consumed_frames) ? (pcm->written_frames - pcm->consumed_frames) : 0ull;
  uint64_t ring_queued = 0;
  if (pcm->ring_storage) {
    const auto* hdr = reinterpret_cast<const FexAudioRingHeader*>(pcm->ring_storage.get());
    if (hdr->frame_bytes > 0) {
      const uint32_t used = hdr->write_pos - hdr->read_pos;
      ring_queued = static_cast<uint64_t>(used / hdr->frame_bytes);
      const uint64_t max_ring_frames = static_cast<uint64_t>(pcm->ring_capacity / hdr->frame_bytes);
      const uint64_t cap_frames = std::max<uint64_t>(pcm->buffer_size, max_ring_frames);
      if (clock_queued > cap_frames) {
        clock_queued = cap_frames;
      }
    }
  }
  return std::max(clock_queued, ring_queued);
}

snd_pcm_uframes_t AvailFramesLocked(snd_pcm_t* pcm) noexcept {
  if (!pcm) return 0;
  if (!pcm->ring_storage) return pcm->buffer_size;
  const auto* hdr = reinterpret_cast<const FexAudioRingHeader*>(pcm->ring_storage.get());
  const uint64_t queued = QueuedFramesLocked(pcm);
  const snd_pcm_uframes_t ring_cap_frames =
      (hdr->frame_bytes > 0) ? static_cast<snd_pcm_uframes_t>(pcm->ring_capacity / hdr->frame_bytes) : 0ul;
  const snd_pcm_uframes_t buf_cap =
      (pcm->buffer_size > 0 && ring_cap_frames > 0)
          ? std::min(pcm->buffer_size, ring_cap_frames)
          : (pcm->buffer_size > 0 ? pcm->buffer_size : ring_cap_frames);
  snd_pcm_uframes_t avail_frames =
      (queued < buf_cap) ? static_cast<snd_pcm_uframes_t>(buf_cap - queued) : 0ul;
  const uint32_t used = hdr->write_pos - hdr->read_pos;
  const uint32_t free_bytes = (used < pcm->ring_capacity) ? (pcm->ring_capacity - used) : 0u;
  const snd_pcm_uframes_t ring_free_frames =
      (hdr->frame_bytes > 0) ? static_cast<snd_pcm_uframes_t>(free_bytes / hdr->frame_bytes) : 0ul;
  avail_frames = std::min(avail_frames, ring_free_frames);
  return avail_frames;
}

enum class AudioBackendMode {
  Auto,
  HostOnly,
  LinuxDevice,
};

AudioBackendMode GetAudioBackendMode() noexcept {
  const char* v = std::getenv("WAFEX_AUDIO_BACKEND");
  if (!v || v[0] == '\0' || std::strcmp(v, "auto") == 0) {
    return AudioBackendMode::Auto;
  }
  if (std::strcmp(v, "alsa_dev") == 0) {
    return AudioBackendMode::LinuxDevice;
  }
  if (std::strcmp(v, "host") == 0) {
    return AudioBackendMode::HostOnly;
  }
  return AudioBackendMode::Auto;
}

const char* GetAlsaPcmPath() noexcept {
  const char* v = std::getenv("WAFEX_ALSA_PCM_PATH");
  return (v && v[0] != '\0') ? v : "/dev/snd/pcmC0D0p";
}

int OpenLinuxAlsaPcm() noexcept {
  const char* path = GetAlsaPcmPath();
  int fd = ::open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0 && errno == EINVAL) {
    fd = ::open(path, O_WRONLY | O_CLOEXEC);
  }
  return fd;
}

int32_t FlushLinuxAlsaRing(snd_pcm_t* pcm, uint32_t bytes_hint) noexcept {
  if (!pcm || !pcm->uses_linux_device || pcm->dev_fd < 0 || !pcm->ring_storage) {
    return -EBADF;
  }
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
  const uint32_t cap = hdr->capacity_bytes;
  if (cap == 0) return -EINVAL;
  const uint32_t read_pos = hdr->read_pos;
  const uint32_t write_pos = hdr->write_pos;
  const uint32_t buffered = write_pos - read_pos;
  if (buffered > cap) return -EIO;
  const uint32_t to_drain = (bytes_hint > 0 && bytes_hint < buffered) ? bytes_hint : buffered;
  if (to_drain == 0) return 0;

  const uint32_t r = read_pos % cap;
  const uint8_t* data = pcm->ring_storage.get() + FEX_AUDIO_RING_HEADER_BYTES;
  struct iovec iov[2];
  int iovcnt = 0;
  const uint32_t first = std::min(to_drain, cap - r);
  iov[iovcnt].iov_base = const_cast<uint8_t*>(data + r);
  iov[iovcnt].iov_len = first;
  ++iovcnt;
  if (to_drain > first) {
    iov[iovcnt].iov_base = const_cast<uint8_t*>(data);
    iov[iovcnt].iov_len = to_drain - first;
    ++iovcnt;
  }
  ssize_t n;
  do {
    n = ::writev(pcm->dev_fd, iov, iovcnt);
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -errno;
  }
  hdr->read_pos = read_pos + static_cast<uint32_t>(n);
  return 0;
}

void ClosePcmStream(snd_pcm_t* pcm) {
  if (pcm && pcm->uses_linux_device) {
    if (pcm->dev_fd >= 0) {
      ::close(pcm->dev_fd);
      pcm->dev_fd = -1;
    }
    pcm->uses_linux_device = false;
    pcm->stream_handle = 0;
  } else if (pcm && pcm->stream_handle > 0) {
    (void)fex_audio_stream_close(pcm->stream_handle);
    pcm->stream_handle = 0;
  }
  ResetVirtualClockLocked(pcm);
}

bool EnsurePcmStreamOpen(snd_pcm_t* pcm) {
  if (!pcm || pcm->channels == 0 || pcm->channels > 1024u || pcm->rate == 0) return false;
  if (pcm->stream_handle > 0) return true;
  ResetVirtualClockLocked(pcm);
  uint32_t sample_bytes = 2u;
  const uint32_t fex_fmt = FormatToFexAudio(pcm->format, &sample_bytes);
  pcm->ring_capacity = 131072u;
  pcm->ring_storage = std::make_unique<uint8_t[]>(FEX_AUDIO_RING_HEADER_BYTES + pcm->ring_capacity);
  std::memset(pcm->ring_storage.get(), 0, FEX_AUDIO_RING_HEADER_BYTES + pcm->ring_capacity);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
  hdr->write_pos = 0;
  hdr->read_pos = 0;
  hdr->capacity_bytes = pcm->ring_capacity;
  hdr->frame_bytes = static_cast<uint32_t>(pcm->channels) * sample_bytes;
  hdr->sample_rate = static_cast<uint32_t>(pcm->rate);
  hdr->channels = static_cast<uint32_t>(pcm->channels);
  hdr->format = fex_fmt;
  hdr->underrun_count = 0;
  pcm->last_underrun_count = 0;
  const AudioBackendMode mode = GetAudioBackendMode();
  if (mode != AudioBackendMode::LinuxDevice) {
    pcm->stream_handle = fex_audio_stream_open(
        hdr->sample_rate, hdr->channels, hdr->format,
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pcm->ring_storage.get())),
        pcm->ring_capacity);
  } else {
    pcm->stream_handle = -ENOSYS;
  }
  if (pcm->stream_handle <= 0 &&
      (mode == AudioBackendMode::LinuxDevice ||
       (mode == AudioBackendMode::Auto && pcm->stream_handle == -ENOSYS))) {
    const int fd = OpenLinuxAlsaPcm();
    if (fd >= 0) {
      static std::atomic<int32_t> next_dev_handle{0x20000};
      pcm->uses_linux_device = true;
      pcm->dev_fd = fd;
      pcm->stream_handle = next_dev_handle.fetch_add(1, std::memory_order_relaxed);
    }
  }
  LogAlsaDebug("[fex-alsa] EnsurePcmStreamOpen stream_handle=%d rate=%u channels=%u format=%u cap=%u linux_dev=%d\n",
               pcm->stream_handle, hdr->sample_rate, hdr->channels, hdr->format, pcm->ring_capacity,
               pcm->uses_linux_device ? 1 : 0);
  return pcm->stream_handle > 0;
}

ssize_t FramesToBytesLocked(const snd_pcm_t* pcm, snd_pcm_sframes_t frames) noexcept {
  if (!pcm || frames < 0 || pcm->channels == 0) return -EINVAL;
  uint32_t sample_bytes = 2u;
  (void)FormatToFexAudio(pcm->format, &sample_bytes);
  const ssize_t frame_bytes = static_cast<ssize_t>(pcm->channels) * static_cast<ssize_t>(sample_bytes);
  if (frame_bytes <= 0) return -EINVAL;
  if (static_cast<ssize_t>(frames) > std::numeric_limits<ssize_t>::max() / frame_bytes) {
    return -EINVAL;
  }
  return static_cast<ssize_t>(frames) * frame_bytes;
}

// The caller enters and returns with io_lock unlocked. Reopen on a stale handle
// while preserving the shared ring cursors, then retry the same notification.
int32_t NotifyPcmStream(snd_pcm_t* pcm, std::unique_lock<std::mutex>& io_lock,
                        int32_t& notify_handle, uint32_t bytes_written) {
  if (pcm->uses_linux_device) {
    return FlushLinuxAlsaRing(pcm, bytes_written);
  }
  int32_t notify_rc = fex_audio_stream_write_notify(notify_handle, bytes_written);
  if (notify_rc != -EBADF) return notify_rc;

  io_lock.lock();
  if (pcm->ring_storage && pcm->stream_handle == notify_handle) {
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
    const int32_t old_handle = pcm->stream_handle;
    const uint32_t saved_r = hdr->read_pos;
    const uint32_t saved_w = hdr->write_pos;
    const int32_t new_handle = fex_audio_stream_open(
        hdr->sample_rate, hdr->channels, hdr->format,
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pcm->ring_storage.get())),
        pcm->ring_capacity);
    if (new_handle > 0) {
      pcm->stream_handle = new_handle;
    }
    hdr->read_pos = saved_r;
    hdr->write_pos = saved_w;
    notify_handle = pcm->stream_handle;
    io_lock.unlock();
    notify_rc = fex_audio_stream_write_notify(notify_handle, bytes_written);
    LogAlsaDebug("[fex-alsa] stream notify reopen old=%d new=%d retry_rc=%d\n",
                 old_handle, new_handle, notify_rc);
  } else {
    io_lock.unlock();
  }
  return notify_rc;
}

int32_t NotifyPcmStreamFromWritei(snd_pcm_t* pcm, std::unique_lock<std::mutex>& io_lock,
                                  int32_t& notify_handle, uint32_t bytes_written) {
  if (!AlsaDebugEnabled()) {
    return NotifyPcmStream(pcm, io_lock, notify_handle, bytes_written);
  }

  const uint64_t start_ns = MonotonicNowNs();
  const int32_t rc = NotifyPcmStream(pcm, io_lock, notify_handle, bytes_written);
  const uint64_t end_ns = MonotonicNowNs();
  if (start_ns != 0 && end_ns >= start_ns) {
    RecordWriteiNotifyDuration(pcm, end_ns - start_ns);
  }
  return rc;
}

// Called with io_lock held; returns with it held. The sleep is period-based,
// bounded, and interruptible so waiters do not spin while the consumer runs.
int WaitForPcmConsumerPeriod(snd_pcm_t* pcm, std::unique_lock<std::mutex>& io_lock) {
  const uint32_t rate = pcm->rate;
  const snd_pcm_uframes_t period = pcm->period_size;
  uint64_t wait_ns = (period > 0 && rate > 0)
      ? (static_cast<uint64_t>(period) * 1000000000ull) / rate
      : 1000000ull;
  wait_ns = std::clamp<uint64_t>(wait_ns, 1000000ull, 50000000ull);
  io_lock.unlock();
  const struct timespec req{
      .tv_sec = static_cast<time_t>(wait_ns / 1000000000ull),
      .tv_nsec = static_cast<long>(wait_ns % 1000000000ull),
  };
  const int sleep_rc = ::nanosleep(&req, nullptr);
  const int sleep_error = errno;
  io_lock.lock();
  return sleep_rc == 0 ? 0 : -sleep_error;
}

bool RingReadCursorReached(uint32_t read_pos, uint32_t target_write_pos) noexcept {
  return static_cast<uint32_t>(read_pos - target_write_pos) < 0x80000000u;
}

} // namespace

namespace fex::alsa {
void ResetBridgeStateForTesting() noexcept {
  g_cached_max_rate.store(-1, std::memory_order_release);
  g_cached_max_channels.store(-1, std::memory_order_release);
  g_cached_min_period_us.store(-1, std::memory_order_release);
#if !defined(__wasm__)
  std::lock_guard<std::mutex> lock(g_alsa_mutex);
  g_alsa_audio_dispatch = FexAudioHostDispatch{};
#endif
}
} // namespace fex::alsa

extern "C" {

int snd_pcm_open(snd_pcm_t** pcmp, const char* name, snd_pcm_stream_t stream, int mode) {
  if (!pcmp) return -EINVAL;
  if (stream != SND_PCM_STREAM_PLAYBACK) {
    LogAlsaDebug("[fex-alsa] snd_pcm_open name=%s stream=%d mode=%d rc=%d\n",
                 name ? name : "(null)", static_cast<int>(stream), mode, -ENODEV);
    return -ENODEV;
  }
  auto* pcm = new snd_pcm_t();
  pcm->name = name ? name : "default";
  pcm->stream = stream;
  pcm->mode = mode;
  pcm->state = SND_PCM_STATE_OPEN;
  *pcmp = pcm;
  LogAlsaDebug("[fex-alsa] snd_pcm_open name=%s stream=%d mode=%d rc=0 pcm=%p\n",
               pcm->name.c_str(), static_cast<int>(stream), mode, static_cast<void*>(pcm));
  return 0;
}

int snd_pcm_close(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  LogAlsaDebug("[fex-alsa] snd_pcm_close pcm=%p stream_handle=%d\n",
               static_cast<void*>(pcm), pcm->stream_handle);
  {
    std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
    ClosePcmStream(pcm);
  }
  delete pcm;
  return 0;
}

const char* snd_pcm_name(snd_pcm_t* pcm) {
  return pcm ? pcm->name.c_str() : "default";
}

snd_pcm_type_t snd_pcm_type(snd_pcm_t* pcm) {
  (void)pcm;
  return SND_PCM_TYPE_HW;
}

snd_pcm_stream_t snd_pcm_stream(snd_pcm_t* pcm) {
  if (!pcm) return SND_PCM_STREAM_PLAYBACK;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  return pcm->stream;
}

snd_pcm_state_t snd_pcm_state(snd_pcm_t* pcm) {
  if (!pcm) return SND_PCM_STATE_DISCONNECTED;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  return pcm->state;
}

int snd_pcm_prepare(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  ResetVirtualClockLocked(pcm);
  if (pcm->ring_storage) {
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
    hdr->read_pos = hdr->write_pos;
  }
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
}

int snd_pcm_start(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  pcm->state = SND_PCM_STATE_RUNNING;
  if (!pcm->clock_running) {
    pcm->clock_running = true;
    pcm->clock_anchor_ns = MonotonicNowNs();
  }
  return 0;
}

int snd_pcm_drop(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  if (pcm->ring_storage) {
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
    hdr->read_pos = hdr->write_pos;
  }
  ResetVirtualClockLocked(pcm);
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
}

int snd_pcm_drain(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  std::unique_lock<std::mutex> io_lock(pcm->io_mutex);
  if (!pcm->ring_storage) {
    ResetVirtualClockLocked(pcm);
    pcm->state = SND_PCM_STATE_PREPARED;
    return 0;
  }
  if (pcm->state == SND_PCM_STATE_PAUSED) {
    io_lock.unlock();
    const int resume_rc = snd_pcm_pause(pcm, 0);
    if (resume_rc < 0) return resume_rc;
    io_lock.lock();
  }

  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
  uint32_t target_write_pos = hdr->write_pos;
  uint64_t target_written_frames = pcm->written_frames;
  int32_t notify_handle = pcm->stream_handle;
  bool pending_notified = false;

  for (;;) {
    if (!pcm->ring_storage) return -EIO;
    hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
    AdvanceVirtualClockLocked(pcm);

    // A concurrent writer extends the drain boundary. Drain the additional data
    // as well instead of resetting its clock state as if it had played.
    if (pcm->written_frames > target_written_frames || hdr->write_pos != target_write_pos) {
      target_written_frames = pcm->written_frames;
      target_write_pos = hdr->write_pos;
      pending_notified = false;
    }

    const bool ring_drained = RingReadCursorReached(hdr->read_pos, target_write_pos);
    const bool clock_drained = pcm->consumed_frames >= target_written_frames;
    if (ring_drained && clock_drained) {
      ResetVirtualClockLocked(pcm);
      pcm->state = SND_PCM_STATE_PREPARED;
      return 0;
    }

    if (pcm->written_frames < target_written_frames) {
      // A concurrent drop/prepare explicitly reset the playback clock. Do not
      // turn that discard into a successful drain of the older target.
      return -EPIPE;
    }

    if (!ring_drained && !pending_notified) {
      if (pcm->stream_handle <= 0) return -EIO;
      notify_handle = pcm->stream_handle;
      io_lock.unlock();
      // The ring data was already committed by writei; use a zero-byte kick.
      const int32_t notify_rc = NotifyPcmStream(pcm, io_lock, notify_handle, 0);
      if (notify_rc < 0) return notify_rc;
      pending_notified = true;
      io_lock.lock();
      continue;
    }

    if ((pcm->mode & SND_PCM_NONBLOCK) != 0) return -EAGAIN;

    const int wait_rc = WaitForPcmConsumerPeriod(pcm, io_lock);
    if (wait_rc < 0) {
      hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
      AdvanceVirtualClockLocked(pcm);
      const bool interrupted_ring_drained =
          RingReadCursorReached(hdr->read_pos, target_write_pos);
      const bool interrupted_clock_drained =
          pcm->consumed_frames >= target_written_frames;
      if (!interrupted_ring_drained || !interrupted_clock_drained) return wait_rc;
    }
  }
}

int snd_pcm_pause(snd_pcm_t* pcm, int enable) {
  if (!pcm) return -EINVAL;
  std::unique_lock<std::mutex> io_lock(pcm->io_mutex);
  if (enable) {
    AdvanceVirtualClockLocked(pcm);
  }

  const int32_t pause_handle = pcm->stream_handle;
  io_lock.unlock();
  const int pause_rc = pause_handle > 0
      ? fex_audio_stream_pause(pause_handle, enable ? 1u : 0u)
      : 0;
  if (pause_rc < 0) return pause_rc;

  io_lock.lock();
  if (pcm->stream_handle != pause_handle) return -EBADF;
  if (enable) {
    AdvanceVirtualClockLocked(pcm);
    pcm->clock_running = false;
    pcm->state = SND_PCM_STATE_PAUSED;
  } else {
    pcm->state = SND_PCM_STATE_RUNNING;
    pcm->clock_running = true;
    pcm->clock_anchor_ns = MonotonicNowNs();
  }
  // Exclude explicit pause duration from the optional producer-gap sample.
  pcm->stat_writei_last_ns = 0;
  if (AlsaDebugEnabled()) {
    ResetWriteiTimingBaselineLocked(pcm);
  }
  return 0;
}

int snd_pcm_reset(snd_pcm_t* pcm) {
  return snd_pcm_drop(pcm);
}

int snd_pcm_recover(snd_pcm_t* pcm, int err, int silent) {
  (void)silent;
  if (!pcm) return -EINVAL;
  if (err == -EINTR) return 0;
  if (err == -EPIPE || err == -ESTRPIPE) {
    return snd_pcm_prepare(pcm);
  }
  return err;
}

int snd_pcm_nonblock(snd_pcm_t* pcm, int nonblock) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  if (nonblock) pcm->mode |= SND_PCM_NONBLOCK;
  else pcm->mode &= ~SND_PCM_NONBLOCK;
  return 0;
}

int snd_pcm_set_params(snd_pcm_t* pcm, snd_pcm_format_t format, snd_pcm_access_t access,
                       unsigned int channels, unsigned int rate, int soft_resample,
                       unsigned int latency) {
  (void)soft_resample;
  if (!pcm || channels == 0 || rate == 0) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  ClosePcmStream(pcm);
  pcm->format = format;
  pcm->access = access;
  pcm->channels = channels;
  pcm->rate = rate;
  if (latency > 0) {
    const snd_pcm_uframes_t target =
        static_cast<snd_pcm_uframes_t>((static_cast<uint64_t>(rate) * latency) / 1000000ull);
    pcm->buffer_size = std::max<snd_pcm_uframes_t>(256ul, target);
    pcm->period_size = std::max<snd_pcm_uframes_t>(64ul, pcm->buffer_size / 4ul);
  }
  if (pcm->period_size > 0) {
    pcm->avail_min = std::max(pcm->avail_min, pcm->period_size);
  }
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
}

size_t snd_pcm_hw_params_sizeof(void) { return sizeof(snd_pcm_hw_params_t); }
int snd_pcm_hw_params_malloc(snd_pcm_hw_params_t** ptr) {
  if (!ptr) return -EINVAL;
  *ptr = new snd_pcm_hw_params_t();
  return 0;
}
void snd_pcm_hw_params_free(snd_pcm_hw_params_t* obj) { delete obj; }

int snd_pcm_hw_params_any(snd_pcm_t* pcm, snd_pcm_hw_params_t* params) {
  if (!pcm || !params) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  params->access = pcm->access;
  params->format = pcm->format;
  params->channels = pcm->channels;
  params->rate = pcm->rate;
  params->buffer_size = pcm->buffer_size;
  params->period_size = pcm->period_size;
  return 0;
}

int snd_pcm_hw_params_set_access(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_access_t access) {
  (void)pcm;
  if (!params) return -EINVAL;
  params->access = access;
  return 0;
}

int snd_pcm_hw_params_set_format(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_format_t val) {
  (void)pcm;
  if (!params) return -EINVAL;
  params->format = val;
  return 0;
}

int snd_pcm_hw_params_set_channels(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int val) {
  (void)pcm;
  if (!params || val == 0 || val > 1024u) return -EINVAL;
  params->channels = val;
  return 0;
}

int snd_pcm_hw_params_set_rate(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int val, int dir) {
  (void)pcm;
  (void)dir;
  if (!params || val == 0) return -EINVAL;
  params->rate = val;
  return 0;
}

int snd_pcm_hw_params_set_rate_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  (void)pcm;
  if (!params || !val || *val == 0) return -EINVAL;
  const unsigned int max_rate = GetMaxRate();
  if (*val > max_rate) {
    *val = max_rate;
    if (dir) *dir = -1;
  } else {
    if (dir) *dir = 0;
  }
  params->rate = *val;
  return 0;
}

int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val) {
  if (!params || !val || *val == 0) return -EINVAL;
  snd_pcm_uframes_t clamped = *val;
  const uint32_t ring_cap = pcm ? pcm->ring_capacity : 131072u;
  const snd_pcm_uframes_t max_ring_frames = MaxRingFramesForParams(params->format, params->channels, ring_cap);
  if (max_ring_frames > 0 && clamped > max_ring_frames) {
    clamped = max_ring_frames;
  }
  *val = clamped;
  params->buffer_size = clamped;
  const snd_pcm_uframes_t max_period = std::max<snd_pcm_uframes_t>(64ul, params->buffer_size / 2ul);
  if (params->period_size > max_period) {
    params->period_size = max_period;
  }
  return 0;
}

int snd_pcm_hw_params_set_period_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val, int* dir) {
  (void)pcm;
  if (!params || !val || *val == 0) return -EINVAL;
  const snd_pcm_uframes_t min_period_frames = MinPeriodFramesForRate(params->rate);
  bool raised = false;
  if (min_period_frames > 0 && *val < min_period_frames) {
    *val = min_period_frames;
    raised = true;
  }
  params->period_size = *val;
  if (dir) *dir = raised ? 1 : 0;
  return 0;
}

int snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  if (!params || !val) return -EINVAL;
  snd_pcm_uframes_t frames = static_cast<snd_pcm_uframes_t>(
      (static_cast<uint64_t>(params->rate) * (*val)) / 1000000ull);
  const uint32_t ring_cap = pcm ? pcm->ring_capacity : 131072u;
  const snd_pcm_uframes_t max_ring_frames =
      MaxRingFramesForParams(params->format, params->channels, ring_cap);
  bool clamped = false;
  if (max_ring_frames > 0 && frames > max_ring_frames) {
    frames = max_ring_frames;
    clamped = true;
    if (params->rate > 0) {
      const uint64_t clamped_us = (static_cast<uint64_t>(frames) * 1000000ull) / params->rate;
      *val = static_cast<unsigned int>(
          std::min<uint64_t>(clamped_us, std::numeric_limits<unsigned int>::max()));
    }
  }
  if (frames > 0) params->buffer_size = frames;
  if (dir) *dir = clamped ? -1 : 0;
  return 0;
}

int snd_pcm_hw_params_set_period_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  (void)pcm;
  if (!params || !val) return -EINVAL;
  const unsigned int min_period_us = GetMinPeriodUs();
  bool raised = false;
  if (min_period_us > 0u && *val < min_period_us) {
    *val = min_period_us;
    raised = true;
  }
  const snd_pcm_uframes_t frames = static_cast<snd_pcm_uframes_t>(
      (static_cast<uint64_t>(params->rate) * (*val)) / 1000000ull);
  if (frames > 0) params->period_size = frames;
  if (dir) *dir = raised ? 1 : 0;
  return 0;
}

int snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val) {
  if (!params || !val) return -EINVAL;
  *val = params->buffer_size;
  return 0;
}

int snd_pcm_hw_params_get_period_size(const snd_pcm_hw_params_t* params, snd_pcm_uframes_t* frames, int* dir) {
  if (!params || !frames) return -EINVAL;
  *frames = params->period_size;
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_get_channels(const snd_pcm_hw_params_t* params, unsigned int* val) {
  if (!params || !val) return -EINVAL;
  *val = params->channels;
  return 0;
}

int snd_pcm_hw_params_get_rate(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  if (!params || !val) return -EINVAL;
  *val = params->rate;
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_get_channels_min(const snd_pcm_hw_params_t* params, unsigned int* val) {
  if (!params || !val) return -EINVAL;
  *val = 1u;
  return 0;
}

int snd_pcm_hw_params_get_channels_max(const snd_pcm_hw_params_t* params, unsigned int* val) {
  if (!params || !val) return -EINVAL;
  *val = GetMaxChannels();
  return 0;
}

int snd_pcm_hw_params_get_rate_min(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  if (!params || !val) return -EINVAL;
  *val = 8000u;
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_get_rate_max(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  if (!params || !val) return -EINVAL;
  *val = GetMaxRate();
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_set_periods_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  if (!params || !val || *val == 0) return -EINVAL;
  const snd_pcm_uframes_t min_period_frames = MinPeriodFramesForRate(params->rate);
  if (params->period_size > 0) {
    if (min_period_frames > 0 && params->period_size < min_period_frames) {
      params->period_size = min_period_frames;
    }
    const uint64_t target_buf_64 =
        static_cast<uint64_t>(params->period_size) * static_cast<uint64_t>(*val);
    const uint32_t ring_cap = pcm ? pcm->ring_capacity : 131072u;
    const snd_pcm_uframes_t max_ring_frames =
        MaxRingFramesForParams(params->format, params->channels, ring_cap);
    snd_pcm_uframes_t target_buf = static_cast<snd_pcm_uframes_t>(
        std::min<uint64_t>(target_buf_64, std::numeric_limits<snd_pcm_uframes_t>::max()));
    if (max_ring_frames > 0 && target_buf > max_ring_frames) {
      target_buf = max_ring_frames;
    }
    params->buffer_size = target_buf;
    const unsigned int orig_periods = *val;
    const unsigned int computed_periods = static_cast<unsigned int>(std::min<uint64_t>(
        std::numeric_limits<unsigned int>::max(), target_buf / params->period_size));
    *val = std::max(2u, computed_periods);
    if (dir) {
      if (*val < orig_periods) *dir = -1;
      else if (*val > orig_periods) *dir = 1;
      else *dir = 0;
    }
  } else {
    params->period_size = std::max<snd_pcm_uframes_t>(128u, params->buffer_size / *val);
    if (min_period_frames > 0 && params->period_size < min_period_frames) {
      params->period_size = min_period_frames;
    }
    if (dir) *dir = 0;
  }
  return 0;
}

void snd_pcm_hw_params_get_format_mask(snd_pcm_hw_params_t* params, snd_pcm_format_mask_t* mask) {
  (void)params;
  if (!mask) return;
  mask->bits = (1u << SND_PCM_FORMAT_U8) | (1u << SND_PCM_FORMAT_S16_LE) |
               (1u << SND_PCM_FORMAT_S32_LE) | (1u << SND_PCM_FORMAT_FLOAT_LE);
}

size_t snd_pcm_format_mask_sizeof(void) { return sizeof(snd_pcm_format_mask_t); }

int snd_pcm_format_mask_test(const snd_pcm_format_mask_t* mask, snd_pcm_format_t val) {
  if (!mask || static_cast<int>(val) < 0 || static_cast<int>(val) >= 32) return 0;
  return (mask->bits & (1u << static_cast<unsigned int>(val))) ? 1 : 0;
}

int snd_pcm_format_set_silence(snd_pcm_format_t format, void* buf, unsigned int samples) {
  if (!buf && samples > 0) return -EINVAL;
  if (samples == 0) return 0;
  const int width_bytes = std::max(1, snd_pcm_format_physical_width(format) / 8);
  const uint8_t fill = (format == SND_PCM_FORMAT_U8) ? 0x80u : 0x00u;
  std::memset(buf, fill, static_cast<size_t>(samples) * static_cast<size_t>(width_bytes));
  return 0;
}

int snd_pcm_hw_params(snd_pcm_t* pcm, snd_pcm_hw_params_t* params) {
  if (!pcm || !params) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  ClosePcmStream(pcm);
  pcm->logged_first_write = false;
  pcm->access = params->access;
  pcm->format = params->format;
  pcm->channels = params->channels;
  pcm->rate = params->rate;
  const snd_pcm_uframes_t max_ring_frames =
      MaxRingFramesForParams(params->format, params->channels, pcm->ring_capacity);
  if (max_ring_frames > 0 && params->buffer_size > max_ring_frames) {
    params->buffer_size = max_ring_frames;
  }
  pcm->buffer_size = params->buffer_size;
  pcm->period_size = params->period_size;
  if (pcm->buffer_size > 0) {
    const snd_pcm_uframes_t min_period_frames = MinPeriodFramesForRate(pcm->rate);
    if (min_period_frames > 0 && pcm->period_size < min_period_frames) {
      pcm->period_size = min_period_frames;
      params->period_size = min_period_frames;
    }
    const snd_pcm_uframes_t max_period = std::max<snd_pcm_uframes_t>(64ul, pcm->buffer_size / 2ul);
    if (pcm->period_size > max_period) {
      pcm->period_size = max_period;
      params->period_size = max_period;
    }
  }
  if (pcm->period_size > 0) {
    pcm->avail_min = std::max(pcm->avail_min, pcm->period_size);
  }
  const bool opened = EnsurePcmStreamOpen(pcm);
  const int rc = opened ? 0 : -EIO;
  if (opened) {
    pcm->state = SND_PCM_STATE_PREPARED;
  }
  LogAlsaDebug("[fex-alsa] snd_pcm_hw_params pcm=%p rate=%u channels=%u format=%d buf=%lu period=%lu rc=%d\n",
               static_cast<void*>(pcm), pcm->rate, pcm->channels, static_cast<int>(pcm->format),
               static_cast<unsigned long>(pcm->buffer_size), static_cast<unsigned long>(pcm->period_size), rc);
  return rc;
}

size_t snd_pcm_sw_params_sizeof(void) { return sizeof(snd_pcm_sw_params_t); }
int snd_pcm_sw_params_malloc(snd_pcm_sw_params_t** ptr) {
  if (!ptr) return -EINVAL;
  *ptr = new snd_pcm_sw_params_t();
  return 0;
}
void snd_pcm_sw_params_free(snd_pcm_sw_params_t* obj) { delete obj; }

int snd_pcm_sw_params_current(snd_pcm_t* pcm, snd_pcm_sw_params_t* params) {
  if (!pcm || !params) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  params->start_threshold = pcm->start_threshold;
  params->avail_min = pcm->avail_min;
  return 0;
}

int snd_pcm_sw_params_set_start_threshold(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  (void)pcm;
  if (!params) return -EINVAL;
  params->start_threshold = val;
  return 0;
}

int snd_pcm_sw_params_set_stop_threshold(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  (void)pcm;
  (void)val;
  if (!params) return -EINVAL;
  return 0;
}

int snd_pcm_sw_params_set_avail_min(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  (void)pcm;
  if (!params) return -EINVAL;
  params->avail_min = val;
  return 0;
}

int snd_pcm_sw_params(snd_pcm_t* pcm, snd_pcm_sw_params_t* params) {
  if (!pcm || !params) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  pcm->start_threshold = params->start_threshold;
  if (pcm->period_size > 0) {
    params->avail_min = std::max(params->avail_min, pcm->period_size);
  }
  pcm->avail_min = params->avail_min;
  return 0;
}

size_t snd_pcm_info_sizeof(void) { return sizeof(snd_pcm_info_t); }
int snd_pcm_info_malloc(snd_pcm_info_t** ptr) {
  if (!ptr) return -EINVAL;
  auto* obj = new snd_pcm_info_t{};
  std::snprintf(obj->name, sizeof(obj->name), "%s", "FEX Virtual PCM");
  *ptr = obj;
  return 0;
}
void snd_pcm_info_free(snd_pcm_info_t* obj) { delete obj; }
int snd_pcm_info(snd_pcm_t* pcm, snd_pcm_info_t* info) {
  if (!pcm || !info) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  info->card = 0;
  info->device = 0;
  info->subdevice = 0;
  info->stream = pcm->stream;
  std::snprintf(info->name, sizeof(info->name), "%s", "FEX Virtual PCM");
  return 0;
}

void snd_pcm_info_set_device(snd_pcm_info_t* obj, unsigned int val) {
  if (obj) obj->device = val;
}

void snd_pcm_info_set_subdevice(snd_pcm_info_t* obj, unsigned int val) {
  if (obj) obj->subdevice = val;
}

void snd_pcm_info_set_stream(snd_pcm_info_t* obj, snd_pcm_stream_t val) {
  if (obj) obj->stream = val;
}

const char* snd_pcm_info_get_name(const snd_pcm_info_t* obj) {
  return (obj && obj->name[0] != '\0') ? obj->name : "FEX Virtual PCM";
}

int snd_card_next(int* card) {
  if (!card) return -EINVAL;
  *card = (*card < 0) ? 0 : -1;
  return 0;
}

int snd_card_get_name(int card, char** name) {
  if (!name) return -EINVAL;
  if (card != 0) return -ENODEV;
  const char* label = "FEX Virtual Audio";
  const size_t len = std::strlen(label) + 1;
  char* out = static_cast<char*>(std::malloc(len));
  if (!out) return -ENOMEM;
  std::memcpy(out, label, len);
  *name = out;
  return 0;
}

int snd_ctl_open(snd_ctl_t** ctl, const char* name, int mode) {
  (void)mode;
  if (!ctl) return -EINVAL;
  int card = 0;
  if (name && std::strncmp(name, "hw:", 3) == 0) {
    card = std::atoi(name + 3);
  }
  if (card != 0) return -ENODEV;
  auto* obj = new snd_ctl_t();
  obj->card = card;
  *ctl = obj;
  return 0;
}

int snd_ctl_close(snd_ctl_t* ctl) {
  delete ctl;
  return 0;
}

int snd_ctl_pcm_next_device(snd_ctl_t* ctl, int* device) {
  if (!ctl || !device) return -EINVAL;
  *device = (*device < 0) ? 0 : -1;
  return 0;
}

int snd_ctl_pcm_info(snd_ctl_t* ctl, snd_pcm_info_t* info) {
  if (!ctl || !info) return -EINVAL;
  if (info->device != 0) return -ENOENT;
  info->card = ctl->card;
  std::snprintf(info->name, sizeof(info->name), "%s", "FEX Virtual PCM");
  return 0;
}

snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t* pcm, const void* buffer, snd_pcm_uframes_t size) {
  if (!pcm || !buffer) return -EINVAL;
  if (size == 0) return 0;
  WriteiTimingScope writei_timing{pcm, AlsaDebugEnabled()};
  std::unique_lock<std::mutex> io_lock(pcm->io_mutex);
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
  const uint32_t cap = pcm->ring_capacity;
  if (hdr->frame_bytes == 0 || hdr->frame_bytes > cap) return -EINVAL;

  int32_t notify_handle = pcm->stream_handle;
  bool pending_notified = false;
  for (;;) {
    hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
    const uint32_t ring_used = hdr->write_pos - hdr->read_pos;
    const uint32_t free_bytes = (ring_used < cap) ? (cap - ring_used) : 0u;
    const snd_pcm_uframes_t free_frames = free_bytes / hdr->frame_bytes;
    if (free_frames != 0) break;

    if (!pending_notified) {
      notify_handle = pcm->stream_handle;
      io_lock.unlock();
      // This is a consumer kick, not another write: bytes_written is an increment.
      const int32_t notify_rc = NotifyPcmStreamFromWritei(pcm, io_lock, notify_handle, 0);
      if (notify_rc < 0) return notify_rc;
      pending_notified = true;
      io_lock.lock();
      continue;
    }

    if ((pcm->mode & SND_PCM_NONBLOCK) != 0) return -EAGAIN;

    // For an asynchronous consumer, wait outside io_mutex and check the actual
    // shared read cursor again. A period-sized sleep bounds polling without a busy loop.
    if (AlsaDebugEnabled()) {
      ++pcm->stat_writei_waits;
    }
    const int wait_rc = WaitForPcmConsumerPeriod(pcm, io_lock);
    if (wait_rc < 0) {
      hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
      const uint32_t interrupted_used = hdr->write_pos - hdr->read_pos;
      const uint32_t interrupted_free = (interrupted_used < cap) ? (cap - interrupted_used) : 0u;
      if (interrupted_free < hdr->frame_bytes) return wait_rc;
    }
  }

  const bool was_running = (pcm->state == SND_PCM_STATE_RUNNING) && pcm->clock_running;
  pcm->state = SND_PCM_STATE_RUNNING;
  hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
  const uint32_t ring_used_before = hdr->write_pos - hdr->read_pos;
  const uint64_t buffered_frames_before =
      static_cast<uint64_t>(ring_used_before / hdr->frame_bytes);
  const bool had_underrun =
      (hdr->underrun_count != pcm->last_underrun_count) ||
      (was_running && ring_used_before == 0u);
  pcm->last_underrun_count = hdr->underrun_count;
  const bool need_notify =
      !was_running || had_underrun || pcm->period_size == 0 ||
      buffered_frames_before <= static_cast<uint64_t>(pcm->period_size) * 2ull;

  uint8_t* ring_data = pcm->ring_storage.get() + FEX_AUDIO_RING_HEADER_BYTES;
  const uint32_t free_bytes = (ring_used_before < cap) ? (cap - ring_used_before) : 0u;
  const snd_pcm_uframes_t max_frames = static_cast<snd_pcm_uframes_t>(free_bytes / hdr->frame_bytes);
  const snd_pcm_uframes_t write_frames = std::min(size, max_frames);
  if (write_frames == 0) return -EAGAIN;
  const uint32_t total_bytes = static_cast<uint32_t>(write_frames) * hdr->frame_bytes;
  const auto* src = static_cast<const uint8_t*>(buffer);
  uint32_t remaining = total_bytes;
  uint32_t src_off = 0;
  uint32_t cur_w = hdr->write_pos;
  while (remaining > 0) {
    const uint32_t idx = cur_w % cap;
    const uint32_t chunk = std::min(remaining, cap - idx);
    std::memcpy(ring_data + idx, src + src_off, chunk);
    cur_w += chunk;
    src_off += chunk;
    remaining -= chunk;
  }
  hdr->write_pos += total_bytes;
  if (!pcm->clock_running) {
    pcm->clock_running = true;
    pcm->clock_anchor_ns = MonotonicNowNs();
  } else {
    AdvanceVirtualClockLocked(pcm);
  }
  pcm->written_frames += static_cast<uint64_t>(write_frames);
  if (AlsaDebugEnabled()) {
    ++pcm->stat_writei_calls;
    pcm->stat_writei_frames += static_cast<uint64_t>(write_frames);
    if (write_frames < size) {
      ++pcm->stat_writei_partial_calls;
    }
    if (!need_notify) {
      ++pcm->stat_writei_notify_skips;
    }
    const uint64_t now_ns = MonotonicNowNs();
    if (pcm->stat_writei_last_ns != 0 && now_ns > pcm->stat_writei_last_ns) {
      pcm->stat_writei_max_gap_ns =
          std::max(pcm->stat_writei_max_gap_ns, now_ns - pcm->stat_writei_last_ns);
    }
    pcm->stat_writei_last_ns = now_ns;
    if (pcm->stat_last_log_ns == 0) {
      pcm->stat_last_log_ns = now_ns;
    } else if (now_ns > pcm->stat_last_log_ns && (now_ns - pcm->stat_last_log_ns) >= 10000000000ull) {
      const snd_pcm_uframes_t cur_avail = AvailFramesLocked(pcm);
      const uint64_t cur_delay = QueuedFramesLocked(pcm);
      EmitWriteiDebugStatsLocked(pcm, now_ns, cur_avail, cur_delay);
    }
  }
  bool should_log = false;
  uint32_t log_seq = 0;
  if (!pcm->logged_first_write || pcm->debug_write_logs < 5u) {
    pcm->logged_first_write = true;
    log_seq = ++pcm->debug_write_logs;
    should_log = true;
  }
  notify_handle = pcm->stream_handle;
  io_lock.unlock();

  int32_t notify_rc = 0;
  if (need_notify) {
    notify_rc = NotifyPcmStreamFromWritei(pcm, io_lock, notify_handle, total_bytes);
  }
  if (should_log) {
    LogAlsaDebug("[fex-alsa] snd_pcm_writei #%u pcm=%p stream_handle=%d frames=%lu bytes=%u notify_rc=%d\n",
                 log_seq, static_cast<void*>(pcm), notify_handle,
                 static_cast<unsigned long>(write_frames), total_bytes, notify_rc);
  }
  return static_cast<snd_pcm_sframes_t>(write_frames);
}

snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  const snd_pcm_uframes_t avail_frames = AvailFramesLocked(pcm);
  if (AlsaDebugEnabled()) {
    ++pcm->stat_avail_calls;
    const uint64_t now_ns = MonotonicNowNs();
    if (pcm->stat_last_log_ns == 0) {
      pcm->stat_last_log_ns = now_ns;
    } else if (now_ns > pcm->stat_last_log_ns && (now_ns - pcm->stat_last_log_ns) >= 10000000000ull) {
      const uint64_t cur_delay = QueuedFramesLocked(pcm);
      EmitWriteiDebugStatsLocked(pcm, now_ns, avail_frames, cur_delay);
    }
  }
  if (pcm->debug_avail_logs < 5u && pcm->ring_storage) {
    const auto* hdr = reinterpret_cast<const FexAudioRingHeader*>(pcm->ring_storage.get());
    const uint32_t used = hdr->write_pos - hdr->read_pos;
    const uint32_t free_bytes = (used < pcm->ring_capacity) ? (pcm->ring_capacity - used) : 0u;
    ++pcm->debug_avail_logs;
    LogAlsaDebug("[fex-alsa] snd_pcm_avail #%u pcm=%p avail=%lu buf=%lu used=%u free=%u\n",
                 pcm->debug_avail_logs, static_cast<void*>(pcm),
                 static_cast<unsigned long>(avail_frames),
                 static_cast<unsigned long>(pcm->buffer_size), used, free_bytes);
  }
  return static_cast<snd_pcm_sframes_t>(avail_frames);
}

snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t* pcm) {
  return snd_pcm_avail(pcm);
}

int snd_pcm_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* delayp) {
  if (!pcm || !delayp) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  if (!pcm->ring_storage) {
    *delayp = 0;
    return 0;
  }
  *delayp = static_cast<snd_pcm_sframes_t>(QueuedFramesLocked(pcm));
  return 0;
}

int snd_pcm_wait(snd_pcm_t* pcm, int timeout) {
  if (!pcm) return -EINVAL;
  const uint64_t deadline_ns =
      (timeout > 0) ? (MonotonicNowNs() + static_cast<uint64_t>(timeout) * 1000000ull) : 0ull;

  std::unique_lock<std::mutex> io_lock(pcm->io_mutex);
  while (true) {
    const snd_pcm_uframes_t cap = (pcm->buffer_size > 0) ? pcm->buffer_size : 1ul;
    const snd_pcm_uframes_t min_avail =
        (pcm->period_size > 0) ? std::max(pcm->avail_min, pcm->period_size) : pcm->avail_min;
    const snd_pcm_uframes_t needed = std::max<snd_pcm_uframes_t>(1ul, std::min(min_avail, cap));
    const snd_pcm_uframes_t avail = AvailFramesLocked(pcm);
    if (avail >= needed) {
      return 1;
    }
    if (timeout == 0) {
      return 0;
    }
    if (!pcm->clock_running || pcm->rate == 0) {
      return 1;
    }
    uint64_t wait_ns =
        (static_cast<uint64_t>(needed - avail) * 1000000000ull + pcm->rate - 1ull) / pcm->rate;
    if (timeout > 0) {
      const uint64_t now_ns = MonotonicNowNs();
      if (now_ns >= deadline_ns) {
        return 0;
      }
      wait_ns = std::min(wait_ns, deadline_ns - now_ns);
    }
    wait_ns = std::min<uint64_t>(wait_ns, 50000000ull);
    if (wait_ns == 0) {
      wait_ns = 1000000ull;
    }
    io_lock.unlock();
    struct timespec req{};
    req.tv_sec = static_cast<time_t>(wait_ns / 1000000000ull);
    req.tv_nsec = static_cast<long>(wait_ns % 1000000000ull);
    ::nanosleep(&req, nullptr);
    io_lock.lock();
  }
}

ssize_t snd_pcm_frames_to_bytes(snd_pcm_t* pcm, snd_pcm_sframes_t frames) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  return FramesToBytesLocked(pcm, frames);
}

snd_pcm_sframes_t snd_pcm_bytes_to_frames(snd_pcm_t* pcm, ssize_t bytes) {
  if (!pcm) return -EINVAL;
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  if (pcm->channels == 0) return -EINVAL;
  uint32_t sample_bytes = 2u;
  (void)FormatToFexAudio(pcm->format, &sample_bytes);
  const ssize_t fb = static_cast<ssize_t>(pcm->channels * sample_bytes);
  return fb > 0 ? static_cast<snd_pcm_sframes_t>(bytes / fb) : 0;
}

int snd_pcm_format_physical_width(snd_pcm_format_t format) {
  switch (format) {
    case SND_PCM_FORMAT_S8:
    case SND_PCM_FORMAT_U8:
      return 8;
    case SND_PCM_FORMAT_S16_LE:
    case SND_PCM_FORMAT_S16_BE:
    case SND_PCM_FORMAT_U16_LE:
    case SND_PCM_FORMAT_U16_BE:
      return 16;
    case SND_PCM_FORMAT_S24_LE:
    case SND_PCM_FORMAT_S24_BE:
    case SND_PCM_FORMAT_U24_LE:
    case SND_PCM_FORMAT_U24_BE:
      return 24;
    case SND_PCM_FORMAT_S32_LE:
    case SND_PCM_FORMAT_S32_BE:
    case SND_PCM_FORMAT_U32_LE:
    case SND_PCM_FORMAT_U32_BE:
    case SND_PCM_FORMAT_FLOAT_LE:
    case SND_PCM_FORMAT_FLOAT_BE:
      return 32;
    default:
      return 16;
  }
}

const char* snd_strerror(int errnum) {
  if (errnum == 0) return "Success";
  if (errnum == -EINVAL || errnum == EINVAL) return "Invalid argument";
  if (errnum == -EPIPE || errnum == EPIPE) return "Broken pipe";
  if (errnum == -EAGAIN || errnum == EAGAIN) return "Resource temporarily unavailable";
  return "ALSA error";
}

snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t* pcm, void* buffer, snd_pcm_uframes_t size) {
  if (!pcm || (!buffer && size > 0)) return -EINVAL;
  if (size == 0) return 0;
  if (size > static_cast<snd_pcm_uframes_t>(std::numeric_limits<snd_pcm_sframes_t>::max())) {
    return -EINVAL;
  }
  std::lock_guard<std::mutex> io_lock(pcm->io_mutex);
  const ssize_t bytes = FramesToBytesLocked(pcm, static_cast<snd_pcm_sframes_t>(size));
  if (bytes < 0) return bytes;
  if (bytes > 0) {
    const uint8_t fill = (pcm->format == SND_PCM_FORMAT_U8) ? 0x80u : 0x00u;
    std::memset(buffer, fill, static_cast<size_t>(bytes));
  }
  return static_cast<snd_pcm_sframes_t>(size);
}

snd_pcm_sframes_t snd_pcm_rewind(snd_pcm_t* pcm, snd_pcm_uframes_t frames) {
  (void)frames;
  return pcm ? 0 : -EINVAL;
}

int snd_midi_event_new(size_t bufsize, snd_midi_event_t** rdev) {
  (void)bufsize;
  if (rdev) *rdev = nullptr;
  return -ENOSYS;
}
void snd_midi_event_free(snd_midi_event_t* dev) { (void)dev; }
void snd_midi_event_init(snd_midi_event_t* dev) { (void)dev; }
long snd_midi_event_encode_byte(snd_midi_event_t* dev, int c, snd_seq_event_t* ev) {
  (void)dev; (void)c; (void)ev;
  return -ENOSYS;
}

int snd_seq_open(snd_seq_t** handle, const char* name, int streams, int mode) {
  (void)name; (void)streams; (void)mode;
  if (handle) *handle = nullptr;
  return -ENOSYS;
}
int snd_seq_close(snd_seq_t* handle) { (void)handle; return 0; }
int snd_seq_set_client_name(snd_seq_t* seq, const char* name) { (void)seq; (void)name; return -ENOSYS; }
int snd_seq_create_simple_port(snd_seq_t* seq, const char* name, unsigned int caps, unsigned int type) {
  (void)seq; (void)name; (void)caps; (void)type;
  return -ENOSYS;
}
int snd_seq_delete_simple_port(snd_seq_t* seq, int port) { (void)seq; (void)port; return -ENOSYS; }
int snd_seq_connect_from(snd_seq_t* seq, int my_port, int src_client, int src_port) {
  (void)seq; (void)my_port; (void)src_client; (void)src_port;
  return -ENOSYS;
}
int snd_seq_connect_to(snd_seq_t* seq, int my_port, int dest_client, int dest_port) {
  (void)seq; (void)my_port; (void)dest_client; (void)dest_port;
  return -ENOSYS;
}
int snd_seq_disconnect_from(snd_seq_t* seq, int my_port, int src_client, int src_port) {
  (void)seq; (void)my_port; (void)src_client; (void)src_port;
  return -ENOSYS;
}
int snd_seq_event_output_direct(snd_seq_t* seq, snd_seq_event_t* ev) { (void)seq; (void)ev; return -ENOSYS; }
int snd_seq_event_input(snd_seq_t* seq, snd_seq_event_t** ev) {
  (void)seq;
  if (ev) *ev = nullptr;
  return -ENOSYS;
}
int snd_seq_event_input_pending(snd_seq_t* seq, int fetch_sequencer) { (void)seq; (void)fetch_sequencer; return 0; }
int snd_seq_free_event(snd_seq_event_t* ev) { (void)ev; return 0; }
int snd_seq_poll_descriptors_count(snd_seq_t* handle, short events) { (void)handle; (void)events; return 0; }
int snd_seq_poll_descriptors(snd_seq_t* handle, struct pollfd* pfds, unsigned int space, short events) {
  (void)handle; (void)pfds; (void)space; (void)events;
  return 0;
}
size_t snd_seq_client_info_sizeof(void) { return 64; }
void snd_seq_client_info_set_client(snd_seq_client_info_t* info, int client) { (void)info; (void)client; }
int snd_seq_client_info_get_client(const snd_seq_client_info_t* info) { (void)info; return -1; }
const char* snd_seq_client_info_get_name(snd_seq_client_info_t* info) { (void)info; return ""; }
int snd_seq_client_info_get_type(const snd_seq_client_info_t* info) { (void)info; return 0; }
int snd_seq_query_next_client(snd_seq_t* handle, snd_seq_client_info_t* info) { (void)handle; (void)info; return -ENOENT; }
size_t snd_seq_port_info_sizeof(void) { return 64; }
void snd_seq_port_info_set_client(snd_seq_port_info_t* info, int client) { (void)info; (void)client; }
void snd_seq_port_info_set_port(snd_seq_port_info_t* info, int port) { (void)info; (void)port; }
const snd_seq_addr_t* snd_seq_port_info_get_addr(const snd_seq_port_info_t* info) { (void)info; return nullptr; }
int snd_seq_port_info_get_port(const snd_seq_port_info_t* info) { (void)info; return -1; }
const char* snd_seq_port_info_get_name(const snd_seq_port_info_t* info) { (void)info; return ""; }
unsigned int snd_seq_port_info_get_capability(const snd_seq_port_info_t* info) { (void)info; return 0; }
unsigned int snd_seq_port_info_get_type(const snd_seq_port_info_t* info) { (void)info; return 0; }
int snd_seq_query_next_port(snd_seq_t* handle, snd_seq_port_info_t* info) { (void)handle; (void)info; return -ENOENT; }

} // extern "C"
