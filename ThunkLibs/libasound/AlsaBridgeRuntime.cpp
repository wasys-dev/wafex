// SPDX-License-Identifier: MIT
#include "AlsaBridgeRuntime.h"
#include "../../include/FEXWasm/AudioBridgeABI.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace {

std::mutex g_alsa_mutex;
#if !defined(__wasm__)
FexAudioHostDispatch g_alsa_audio_dispatch{};
#endif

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
  static int32_t next_handle = 1;
  return next_handle++;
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
  std::unique_ptr<uint8_t[]> ring_storage;
  uint32_t ring_capacity = 65536u;
};

struct _snd_pcm_hw_params {
  snd_pcm_access_t access = SND_PCM_ACCESS_RW_INTERLEAVED;
  snd_pcm_format_t format = SND_PCM_FORMAT_S16_LE;
  unsigned int channels = 2;
  unsigned int rate = 44100;
  snd_pcm_uframes_t buffer_size = 16384;
  snd_pcm_uframes_t period_size = 1024;
};

struct _snd_pcm_sw_params {
  snd_pcm_uframes_t start_threshold = 1;
  snd_pcm_uframes_t avail_min = 1;
};

struct _snd_pcm_info {
  int card = 0;
  int device = 0;
};

namespace {

void ClosePcmStream(snd_pcm_t* pcm) {
  if (pcm && pcm->stream_handle > 0) {
    (void)fex_audio_stream_close(pcm->stream_handle);
    pcm->stream_handle = 0;
  }
}

bool EnsurePcmStreamOpen(snd_pcm_t* pcm) {
  if (!pcm) return false;
  if (pcm->stream_handle > 0) return true;
  uint32_t sample_bytes = 2u;
  const uint32_t fex_fmt = FormatToFexAudio(pcm->format, &sample_bytes);
  pcm->ring_capacity = 65536u;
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
  pcm->stream_handle = fex_audio_stream_open(
      hdr->sample_rate, hdr->channels, hdr->format,
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pcm->ring_storage.get())),
      pcm->ring_capacity);
  return pcm->stream_handle > 0;
}

} // namespace

namespace fex::alsa {
void ResetBridgeStateForTesting() noexcept {
#if !defined(__wasm__)
  std::lock_guard<std::mutex> lock(g_alsa_mutex);
  g_alsa_audio_dispatch = FexAudioHostDispatch{};
#endif
}
} // namespace fex::alsa

extern "C" {

int snd_pcm_open(snd_pcm_t** pcmp, const char* name, snd_pcm_stream_t stream, int mode) {
  if (!pcmp) return -EINVAL;
  if (stream != SND_PCM_STREAM_PLAYBACK) return -ENODEV;
  auto* pcm = new snd_pcm_t();
  pcm->name = name ? name : "default";
  pcm->stream = stream;
  pcm->mode = mode;
  pcm->state = SND_PCM_STATE_OPEN;
  *pcmp = pcm;
  return 0;
}

int snd_pcm_close(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  ClosePcmStream(pcm);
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
  return pcm ? pcm->stream : SND_PCM_STREAM_PLAYBACK;
}

snd_pcm_state_t snd_pcm_state(snd_pcm_t* pcm) {
  return pcm ? pcm->state : SND_PCM_STATE_DISCONNECTED;
}

int snd_pcm_prepare(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
}

int snd_pcm_start(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  pcm->state = SND_PCM_STATE_RUNNING;
  return 0;
}

int snd_pcm_drop(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  if (pcm->ring_storage) {
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
    hdr->read_pos = hdr->write_pos;
  }
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
}

int snd_pcm_drain(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
}

int snd_pcm_pause(snd_pcm_t* pcm, int enable) {
  if (!pcm) return -EINVAL;
  pcm->state = enable ? SND_PCM_STATE_PAUSED : SND_PCM_STATE_RUNNING;
  if (pcm->stream_handle > 0) {
    (void)fex_audio_stream_pause(pcm->stream_handle, enable ? 1u : 0u);
  }
  return 0;
}

int snd_pcm_reset(snd_pcm_t* pcm) {
  return snd_pcm_drop(pcm);
}

int snd_pcm_recover(snd_pcm_t* pcm, int err, int silent) {
  (void)silent;
  if (!pcm) return -EINVAL;
  if (err == -EPIPE || err == -ESTRPIPE) {
    return snd_pcm_prepare(pcm);
  }
  return err;
}

int snd_pcm_nonblock(snd_pcm_t* pcm, int nonblock) {
  if (!pcm) return -EINVAL;
  if (nonblock) pcm->mode |= SND_PCM_NONBLOCK;
  else pcm->mode &= ~SND_PCM_NONBLOCK;
  return 0;
}

int snd_pcm_set_params(snd_pcm_t* pcm, snd_pcm_format_t format, snd_pcm_access_t access,
                       unsigned int channels, unsigned int rate, int soft_resample,
                       unsigned int latency) {
  (void)soft_resample;
  if (!pcm || channels == 0 || rate == 0) return -EINVAL;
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
  if (!params || val == 0) return -EINVAL;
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
  params->rate = *val;
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val) {
  (void)pcm;
  if (!params || !val || *val == 0) return -EINVAL;
  params->buffer_size = *val;
  return 0;
}

int snd_pcm_hw_params_set_period_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val, int* dir) {
  (void)pcm;
  if (!params || !val || *val == 0) return -EINVAL;
  params->period_size = *val;
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  (void)pcm;
  if (!params || !val) return -EINVAL;
  const snd_pcm_uframes_t frames = static_cast<snd_pcm_uframes_t>(
      (static_cast<uint64_t>(params->rate) * (*val)) / 1000000ull);
  if (frames > 0) params->buffer_size = frames;
  if (dir) *dir = 0;
  return 0;
}

int snd_pcm_hw_params_set_period_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir) {
  (void)pcm;
  if (!params || !val) return -EINVAL;
  const snd_pcm_uframes_t frames = static_cast<snd_pcm_uframes_t>(
      (static_cast<uint64_t>(params->rate) * (*val)) / 1000000ull);
  if (frames > 0) params->period_size = frames;
  if (dir) *dir = 0;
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

int snd_pcm_hw_params(snd_pcm_t* pcm, snd_pcm_hw_params_t* params) {
  if (!pcm || !params) return -EINVAL;
  ClosePcmStream(pcm);
  pcm->access = params->access;
  pcm->format = params->format;
  pcm->channels = params->channels;
  pcm->rate = params->rate;
  pcm->buffer_size = params->buffer_size;
  pcm->period_size = params->period_size;
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  pcm->state = SND_PCM_STATE_PREPARED;
  return 0;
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

int snd_pcm_sw_params_set_avail_min(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val) {
  (void)pcm;
  if (!params) return -EINVAL;
  params->avail_min = val;
  return 0;
}

int snd_pcm_sw_params(snd_pcm_t* pcm, snd_pcm_sw_params_t* params) {
  if (!pcm || !params) return -EINVAL;
  pcm->start_threshold = params->start_threshold;
  pcm->avail_min = params->avail_min;
  return 0;
}

size_t snd_pcm_info_sizeof(void) { return sizeof(snd_pcm_info_t); }
int snd_pcm_info_malloc(snd_pcm_info_t** ptr) {
  if (!ptr) return -EINVAL;
  *ptr = new snd_pcm_info_t();
  return 0;
}
void snd_pcm_info_free(snd_pcm_info_t* obj) { delete obj; }
int snd_pcm_info(snd_pcm_t* pcm, snd_pcm_info_t* info) {
  if (!pcm || !info) return -EINVAL;
  info->card = 0;
  info->device = 0;
  return 0;
}

snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t* pcm, const void* buffer, snd_pcm_uframes_t size) {
  if (!pcm || !buffer) return -EINVAL;
  if (size == 0) return 0;
  if (!EnsurePcmStreamOpen(pcm)) return -EIO;
  pcm->state = SND_PCM_STATE_RUNNING;

  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(pcm->ring_storage.get());
  uint8_t* ring_data = pcm->ring_storage.get() + FEX_AUDIO_RING_HEADER_BYTES;
  const uint32_t cap = pcm->ring_capacity;
  const uint32_t total_bytes = static_cast<uint32_t>(size) * hdr->frame_bytes;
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
  (void)fex_audio_stream_write_notify(pcm->stream_handle, total_bytes);
  return static_cast<snd_pcm_sframes_t>(size);
}

snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t* pcm) {
  if (!pcm) return -EINVAL;
  if (!pcm->ring_storage) return static_cast<snd_pcm_sframes_t>(pcm->buffer_size);
  const auto* hdr = reinterpret_cast<const FexAudioRingHeader*>(pcm->ring_storage.get());
  const uint32_t used = hdr->write_pos - hdr->read_pos;
  const uint32_t free_bytes = (used < pcm->ring_capacity) ? (pcm->ring_capacity - used) : 0u;
  return static_cast<snd_pcm_sframes_t>(hdr->frame_bytes > 0 ? free_bytes / hdr->frame_bytes : 0u);
}

snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t* pcm) {
  return snd_pcm_avail(pcm);
}

int snd_pcm_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* delayp) {
  if (!pcm || !delayp) return -EINVAL;
  if (!pcm->ring_storage) {
    *delayp = 0;
    return 0;
  }
  const auto* hdr = reinterpret_cast<const FexAudioRingHeader*>(pcm->ring_storage.get());
  const uint32_t used = hdr->write_pos - hdr->read_pos;
  *delayp = static_cast<snd_pcm_sframes_t>(hdr->frame_bytes > 0 ? used / hdr->frame_bytes : 0u);
  return 0;
}

int snd_pcm_wait(snd_pcm_t* pcm, int timeout) {
  (void)timeout;
  return pcm ? 1 : -EINVAL;
}

ssize_t snd_pcm_frames_to_bytes(snd_pcm_t* pcm, snd_pcm_sframes_t frames) {
  if (!pcm) return -EINVAL;
  uint32_t sample_bytes = 2u;
  (void)FormatToFexAudio(pcm->format, &sample_bytes);
  return static_cast<ssize_t>(frames) * static_cast<ssize_t>(pcm->channels * sample_bytes);
}

snd_pcm_sframes_t snd_pcm_bytes_to_frames(snd_pcm_t* pcm, ssize_t bytes) {
  if (!pcm || pcm->channels == 0) return -EINVAL;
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

} // extern "C"
