// SPDX-License-Identifier: MIT
#include "include/wafex/AudioBridgeABI.h"
#include "ThunkLibs/libasound/AlsaBridgeRuntime.h"

#undef NDEBUG
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

void NoopSignalHandler(int) {}

struct MockAlsaAudio {
  int32_t next_handle = 50;
  int open_calls = 0;
  int notify_calls = 0;
  int pause_calls = 0;
  int close_calls = 0;
  uint32_t last_sample_rate = 0;
  uint32_t last_channels = 0;
  uint32_t last_format = 0;
  uint32_t last_paused = 0;
  uint64_t ring_ptr = 0;
  uint32_t capacity = 0;
};

int32_t MockOpen(uint32_t sample_rate, uint32_t channels, uint32_t format,
                 uint64_t ring_guest_ptr, uint32_t capacity_bytes, void* userdata) {
  auto* st = static_cast<MockAlsaAudio*>(userdata);
  ++st->open_calls;
  st->last_sample_rate = sample_rate;
  st->last_channels = channels;
  st->last_format = format;
  st->ring_ptr = ring_guest_ptr;
  st->capacity = capacity_bytes;
  return st->next_handle++;
}

int32_t MockNotify(int32_t handle, uint32_t bytes_written, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockAlsaAudio*>(userdata);
  ++st->notify_calls;
  if (bytes_written == 0 && st->ring_ptr != 0) {
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
    hdr->read_pos = hdr->write_pos;
  }
  return 0;
}

int32_t MockPause(int32_t handle, uint32_t paused, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockAlsaAudio*>(userdata);
  ++st->pause_calls;
  st->last_paused = paused;
  return 0;
}

int32_t MockClose(int32_t handle, void* userdata) {
  (void)handle;
  auto* st = static_cast<MockAlsaAudio*>(userdata);
  ++st->close_calls;
  return 0;
}

void TestSetParamsAndWriteiS16LE() {
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock{};
  FexAudioHostDispatch dispatch{
      .stream_open = &MockOpen,
      .stream_write_notify = &MockNotify,
      .stream_pause = &MockPause,
      .stream_close = &MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0 && pcm != nullptr);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  assert(mock.open_calls == 1 && mock.last_sample_rate == 48000 && mock.last_channels == 2 &&
         mock.last_format == FEX_AUDIO_FORMAT_S16LE && mock.capacity == 131072u);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);
  assert(snd_pcm_frames_to_bytes(pcm, 10) == 40);
  assert(snd_pcm_bytes_to_frames(pcm, 40) == 10);
  assert(snd_pcm_format_physical_width(SND_PCM_FORMAT_S16_LE) == 16);

  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  assert(hdr != nullptr && hdr->capacity_bytes == 131072u && hdr->frame_bytes == 4u);

  std::vector<int16_t> samples(1000 * 2, 0x1234);
  assert(snd_pcm_writei(pcm, samples.data(), 1000) == 1000);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);
  assert(hdr->write_pos == 4000u && mock.notify_calls == 1);

  snd_pcm_sframes_t delay = 0;
  assert(snd_pcm_delay(pcm, &delay) == 0 && delay >= 900 && delay <= 1000);
  const snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
  assert(avail >= 1400 && avail <= 1500);

  assert(snd_pcm_pause(pcm, 1) == 0 && mock.pause_calls == 1 && mock.last_paused == 1u);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PAUSED);
  assert(snd_pcm_drain(pcm) == 0 && snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);
  assert(mock.pause_calls == 2 && mock.last_paused == 0u);
  assert(snd_pcm_close(pcm) == 0 && mock.close_calls == 1);
}

void TestHwParamsAndFloatLEWraparound() {
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock{};
  FexAudioHostDispatch dispatch{
      .stream_open = &MockOpen,
      .stream_write_notify = &MockNotify,
      .stream_pause = &MockPause,
      .stream_close = &MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "hw:0,0", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0 && hw != nullptr);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0);
  assert(snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_FLOAT_LE) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 2) == 0);
  unsigned int rate = 44100;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
  snd_pcm_uframes_t buf_sz = 4096;
  snd_pcm_uframes_t per_sz = 512;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf_sz) == 0);
  assert(snd_pcm_hw_params_set_period_size_near(pcm, hw, &per_sz, &dir) == 0);
  assert(snd_pcm_hw_params(pcm, hw) == 0);

  unsigned int got_ch = 0, got_rate = 0;
  snd_pcm_uframes_t got_buf = 0, got_per = 0;
  assert(snd_pcm_hw_params_get_channels(hw, &got_ch) == 0 && got_ch == 2);
  assert(snd_pcm_hw_params_get_rate(hw, &got_rate, &dir) == 0 && got_rate == 44100);
  assert(snd_pcm_hw_params_get_buffer_size(hw, &got_buf) == 0 && got_buf == 4096);
  assert(snd_pcm_hw_params_get_period_size(hw, &got_per, &dir) == 0 && got_per == 512);
  snd_pcm_hw_params_free(hw);

  assert(mock.last_format == FEX_AUDIO_FORMAT_F32LE && mock.last_sample_rate == 44100);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  assert(hdr->frame_bytes == 8u);

  // Write 16000 frames (128000 bytes), advance read_pos, then write 1000 frames (8000 bytes) to wrap 131072.
  std::vector<float> f1(16000 * 2, 0.25f);
  assert(snd_pcm_writei(pcm, f1.data(), 16000) == 16000);
  assert(hdr->write_pos == 128000u);
  hdr->read_pos = 128000u;

  std::vector<float> f2(1000 * 2, -0.5f);
  assert(snd_pcm_writei(pcm, f2.data(), 1000) == 1000);
  assert(hdr->write_pos == 136000u);

  const uint8_t* ring_data = reinterpret_cast<const uint8_t*>(hdr) + FEX_AUDIO_RING_HEADER_BYTES;
  float first_val = 0.0f, wrapped_val = 0.0f;
  std::memcpy(&first_val, ring_data + 128000, sizeof(float));
  std::memcpy(&wrapped_val, ring_data + 0, sizeof(float));
  assert(first_val == -0.5f && wrapped_val == -0.5f);

  assert(snd_pcm_close(pcm) == 0);
}

void TestCardEnumerationAndWineAlsaHelpers() {
  fex::alsa::ResetBridgeStateForTesting();
  int card = -1;
  assert(snd_card_next(&card) == 0 && card == 0);
  char* card_name = nullptr;
  assert(snd_card_get_name(card, &card_name) == 0 && card_name != nullptr);
  assert(std::strcmp(card_name, "FEX Virtual Audio") == 0);
  std::free(card_name);
  assert(snd_card_next(&card) == 0 && card == -1);

  snd_ctl_t* ctl = nullptr;
  assert(snd_ctl_open(&ctl, "hw:0", 0) == 0 && ctl != nullptr);
  int dev = -1;
  assert(snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev == 0);
  snd_pcm_info_t* info = nullptr;
  assert(snd_pcm_info_malloc(&info) == 0 && info != nullptr);
  snd_pcm_info_set_device(info, 0);
  snd_pcm_info_set_subdevice(info, 0);
  snd_pcm_info_set_stream(info, SND_PCM_STREAM_PLAYBACK);
  assert(snd_ctl_pcm_info(ctl, info) == 0);
  assert(std::strcmp(snd_pcm_info_get_name(info), "FEX Virtual PCM") == 0);
  snd_pcm_info_set_device(info, 1);
  assert(snd_ctl_pcm_info(ctl, info) < 0);
  snd_pcm_info_free(info);
  assert(snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev == -1);
  assert(snd_ctl_close(ctl) == 0);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  unsigned int cmin = 0, cmax = 0, rmin = 0, rmax = 0, periods = 4;
  int dir = 0;
  assert(snd_pcm_hw_params_get_channels_min(hw, &cmin) == 0 && cmin == 1);
  assert(snd_pcm_hw_params_get_channels_max(hw, &cmax) == 0 && cmax == 2);
  assert(snd_pcm_hw_params_get_rate_min(hw, &rmin, &dir) == 0 && rmin == 8000);
  assert(snd_pcm_hw_params_get_rate_max(hw, &rmax, &dir) == 0 && rmax == 96000);
  assert(snd_pcm_hw_params_set_periods_near(pcm, hw, &periods, &dir) == 0);
  std::vector<uint8_t> fmask_buf(snd_pcm_format_mask_sizeof(), 0);
  auto* fmask = reinterpret_cast<snd_pcm_format_mask_t*>(fmask_buf.data());
  snd_pcm_hw_params_get_format_mask(hw, fmask);
  assert(snd_pcm_format_mask_test(fmask, SND_PCM_FORMAT_S16_LE) == 1);
  assert(snd_pcm_format_mask_test(fmask, SND_PCM_FORMAT_FLOAT_LE) == 1);
  snd_pcm_hw_params_free(hw);

  uint8_t sil[8];
  std::memset(sil, 0x5A, sizeof(sil));
  assert(snd_pcm_format_set_silence(SND_PCM_FORMAT_S16_LE, sil, 4) == 0);
  for (uint8_t b : sil) assert(b == 0);
  assert(snd_pcm_readi(pcm, sil, 2) == 2);
  assert(snd_pcm_rewind(pcm, 1) == 0);
  assert(snd_pcm_close(pcm) == 0);

  snd_seq_t* seq = nullptr;
  assert(snd_seq_open(&seq, "default", 0, 0) < 0);
  assert(snd_seq_close(seq) == 0);
  snd_midi_event_t* midi = nullptr;
  assert(snd_midi_event_new(16, &midi) < 0);
}

void TestOversizedWriteiClampsToRingCapacityAndDrains() {
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock;
  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = MockNotify,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);

  // 2ch S16_LE = 4 bytes/frame -> 131072 / 4 = 32768 max frames per ring capacity.
  const snd_pcm_uframes_t oversized_frames = 40000;
  std::vector<int16_t> samples(oversized_frames * 2, 123);
  const snd_pcm_sframes_t written = snd_pcm_writei(pcm, samples.data(), oversized_frames);
  assert(written == 32768);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);
  assert(snd_pcm_avail_update(pcm) == 0);
  snd_pcm_sframes_t delay = -1;
  assert(snd_pcm_delay(pcm, &delay) == 0 && delay == 32768);
  assert(snd_pcm_drain(pcm) == 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);
  assert(snd_pcm_close(pcm) == 0);
}

void TestWriteiDoesNotOverwriteDelayedConsumerAcrossUnalignedWrap() {
  fex::alsa::ResetBridgeStateForTesting();
  struct DelayedConsumerMock : MockAlsaAudio {
    std::mutex mutex;
    std::condition_variable cv;
    bool notify_entered = false;
    bool release_consumer = false;
    uint32_t last_notify_bytes = 0;
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<DelayedConsumerMock*>(userdata);
    std::unique_lock<std::mutex> lock(st->mutex);
    const int call = ++st->notify_calls;
    st->last_notify_bytes = bytes_written;
    if (call == 1) {
      st->notify_entered = true;
      st->cv.notify_all();
      st->cv.wait(lock, [&] { return st->release_consumer; });
      auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
      hdr->read_pos = hdr->write_pos;
    }
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  assert(hdr->capacity_bytes == 131072u);

  // Exercise 3-channel S16 framing against the fixed byte ring. Its capacity is
  // not divisible by six, so this write leaves a two-byte tail at ring wrap.
  hdr->channels = 3;
  hdr->frame_bytes = 6;
  std::vector<uint8_t> initial(hdr->capacity_bytes - 2u, 0x11);
  std::atomic<snd_pcm_sframes_t> initial_result{-999};
  std::thread producer([&] {
    initial_result.store(snd_pcm_writei(pcm, initial.data(), initial.size() / 6u),
                         std::memory_order_release);
  });

  bool notify_entered = false;
  {
    std::unique_lock<std::mutex> lock(mock.mutex);
    notify_entered = mock.cv.wait_for(lock, std::chrono::seconds(2), [&] {
      return mock.notify_entered;
    });
  }

  snd_pcm_sframes_t partial_result = -999;
  snd_pcm_sframes_t full_result = -999;
  uint32_t write_pos_after_partial = 0;
  uint32_t write_pos_after_full = 0;
  bool unread_bytes_preserved = false;
  if (notify_entered) {
    // The delayed consumer has removed two complete frames. Fourteen bytes are
    // now free, which fits two six-byte frames and must not cross into unread data.
    hdr->read_pos = 12u;
    std::vector<uint8_t> next(3u * 6u, 0x22);
    partial_result = snd_pcm_writei(pcm, next.data(), 3);
    write_pos_after_partial = hdr->write_pos;
    unread_bytes_preserved = std::all_of(
        reinterpret_cast<const uint8_t*>(hdr) + FEX_AUDIO_RING_HEADER_BYTES + 12u,
        reinterpret_cast<const uint8_t*>(hdr) + FEX_AUDIO_RING_HEADER_BYTES + 16u,
        [](uint8_t byte) { return byte == 0x11; });

    // Two bytes remain unusable because they cannot hold one whole frame.
    full_result = snd_pcm_writei(pcm, next.data(), 1);
    write_pos_after_full = hdr->write_pos;
  }

  {
    std::lock_guard<std::mutex> lock(mock.mutex);
    mock.release_consumer = true;
  }
  mock.cv.notify_all();
  producer.join();

  assert(notify_entered);
  assert(initial_result.load(std::memory_order_acquire) == 21845);
  assert(hdr->write_pos == 131082u);
  assert(partial_result == 2);
  assert(write_pos_after_partial == 131082u);
  assert(unread_bytes_preserved);
  assert(full_result == -EAGAIN);
  assert(write_pos_after_full == 131082u);
  assert(hdr->read_pos == hdr->write_pos);
  assert(mock.notify_calls == 2);
  assert(mock.last_notify_bytes == 0u);
  assert(snd_pcm_close(pcm) == 0);
}

void TestBlockingWriteiNotifiesAndWaitsForRingSpace() {
  fex::alsa::ResetBridgeStateForTesting();
  struct DelayedConsumerMock : MockAlsaAudio {
    std::mutex mutex;
    std::condition_variable cv;
    uint32_t bytes_by_call[3]{};
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<DelayedConsumerMock*>(userdata);
    int call = 0;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      call = ++st->notify_calls;
      if (call <= 3) st->bytes_by_call[call - 1] = bytes_written;
    }
    if (call >= 2) {
      auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
      hdr->read_pos = hdr->write_pos;
    }
    st->cv.notify_all();
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  std::vector<int16_t> full_ring((131072u / 4u) * 2u, 0x1234);
  assert(snd_pcm_writei(pcm, full_ring.data(), 131072u / 4u) == 131072u / 4u);

  std::atomic<snd_pcm_sframes_t> second_result{-999};
  int16_t next_frame[2] = {0x2345, 0x2345};
  std::thread producer([&] {
    second_result.store(snd_pcm_writei(pcm, next_frame, 1), std::memory_order_release);
  });

  bool full_notify_seen = false;
  {
    std::unique_lock<std::mutex> lock(mock.mutex);
    full_notify_seen = mock.cv.wait_for(lock, std::chrono::seconds(2), [&] {
      return mock.notify_calls >= 2;
    });
  }
  // Ensure a faulty waiter cannot leave the test thread blocked forever.
  if (!full_notify_seen) {
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
    hdr->read_pos = hdr->write_pos;
  }
  producer.join();

  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  assert(full_notify_seen);
  assert(second_result.load(std::memory_order_acquire) == 1);
  assert(hdr->write_pos == 131076u);
  assert(hdr->read_pos == hdr->write_pos);
  assert(mock.notify_calls == 3);
  assert(mock.bytes_by_call[0] == 131072u);
  assert(mock.bytes_by_call[1] == 0u);
  assert(mock.bytes_by_call[2] == 4u);
  assert(snd_pcm_close(pcm) == 0);
}

void TestBlockingWriteiPropagatesNotifyErrorWithoutCommitting() {
  fex::alsa::ResetBridgeStateForTesting();
  struct FailingNotifyMock : MockAlsaAudio {
    uint32_t failed_notify_bytes = UINT32_MAX;
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<FailingNotifyMock*>(userdata);
    ++st->notify_calls;
    if (st->notify_calls == 2) st->failed_notify_bytes = bytes_written;
    return st->notify_calls == 1 ? 0 : -EIO;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  std::vector<int16_t> full_ring((131072u / 4u) * 2u, 0x1234);
  assert(snd_pcm_writei(pcm, full_ring.data(), 131072u / 4u) == 131072u / 4u);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  const uint32_t full_write_pos = hdr->write_pos;

  int16_t next_frame[2] = {0x2345, 0x2345};
  assert(snd_pcm_writei(pcm, next_frame, 1) == -EIO);
  assert(hdr->write_pos == full_write_pos);
  assert(mock.notify_calls == 2);
  assert(mock.failed_notify_bytes == 0u);
  assert(snd_pcm_close(pcm) == 0);
}

void TestBlockingWriteiReturnsEintrWithoutConsumerProgress() {
  fex::alsa::ResetBridgeStateForTesting();
  struct StalledConsumerMock : MockAlsaAudio {
    std::mutex mutex;
    std::condition_variable cv;
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<StalledConsumerMock*>(userdata);
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      ++st->notify_calls;
    }
    st->cv.notify_all();
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  struct sigaction action {};
  struct sigaction old_action {};
  action.sa_handler = &NoopSignalHandler;
  sigemptyset(&action.sa_mask);
  assert(sigaction(SIGUSR1, &action, &old_action) == 0);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  std::vector<int16_t> full_ring((131072u / 4u) * 2u, 0x1234);
  assert(snd_pcm_writei(pcm, full_ring.data(), 131072u / 4u) == 131072u / 4u);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  const uint32_t full_write_pos = hdr->write_pos;

  std::atomic<snd_pcm_sframes_t> second_result{-999};
  int16_t next_frame[2] = {0x2345, 0x2345};
  std::thread producer([&] {
    second_result.store(snd_pcm_writei(pcm, next_frame, 1), std::memory_order_release);
  });
  {
    std::unique_lock<std::mutex> lock(mock.mutex);
    (void)mock.cv.wait_for(lock, std::chrono::seconds(2), [&] {
      return mock.notify_calls >= 2;
    });
  }

  for (int attempt = 0; attempt < 1000 && second_result.load(std::memory_order_acquire) == -999; ++attempt) {
    (void)pthread_kill(producer.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (second_result.load(std::memory_order_acquire) == -999) {
    // Bound the test even if the platform does not interrupt nanosleep as expected.
    hdr->read_pos = hdr->write_pos;
  }
  producer.join();
  const snd_pcm_sframes_t result = second_result.load(std::memory_order_acquire);
  const uint32_t write_pos_after = hdr->write_pos;
  assert(sigaction(SIGUSR1, &old_action, nullptr) == 0);

  assert(result == -EINTR);
  assert(write_pos_after == full_write_pos);
  assert(mock.notify_calls == 2);
  assert(snd_pcm_close(pcm) == 0);
}

void TestDrainPreservesPendingDataOnNotifyError() {
  fex::alsa::ResetBridgeStateForTesting();
  struct FailingDrainMock : MockAlsaAudio {
    uint32_t drain_kick_bytes = UINT32_MAX;
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    auto* st = static_cast<FailingDrainMock*>(userdata);
    ++st->notify_calls;
    if (st->notify_calls == 1) return 0;
    st->drain_kick_bytes = bytes_written;
    return -EIO;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  int16_t samples[128]{};
  assert(snd_pcm_writei(pcm, samples, 64) == 64);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  const uint32_t write_pos = hdr->write_pos;

  assert(snd_pcm_drain(pcm) == -EIO);
  assert(hdr->read_pos == 0u);
  assert(hdr->write_pos == write_pos);
  assert(mock.notify_calls == 2);
  assert(mock.drain_kick_bytes == 0u);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);
  assert(snd_pcm_close(pcm) == 0);
}

void TestPausedDrainPropagatesResumeFailureWithoutDiscarding() {
  fex::alsa::ResetBridgeStateForTesting();
  struct ResumeFailureMock : MockAlsaAudio {
    uint32_t last_pause = UINT32_MAX;
    snd_pcm_t* pcm = nullptr;
    snd_pcm_state_t state_during_resume = SND_PCM_STATE_DISCONNECTED;
  } mock;

  auto pause_cb = [](int32_t handle, uint32_t paused, void* userdata) -> int32_t {
    (void)handle;
    auto* st = static_cast<ResumeFailureMock*>(userdata);
    ++st->pause_calls;
    st->last_pause = paused;
    if (paused == 0 && st->pcm) st->state_during_resume = snd_pcm_state(st->pcm);
    return paused == 0 ? -EIO : 0;
  };
  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = MockNotify,
      .stream_pause = pause_cb,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  mock.pcm = pcm;
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  int16_t samples[128]{};
  assert(snd_pcm_writei(pcm, samples, 64) == 64);
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  const uint32_t write_pos = hdr->write_pos;
  assert(snd_pcm_pause(pcm, 1) == 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PAUSED);

  assert(snd_pcm_drain(pcm) == -EIO);
  assert(mock.pause_calls == 2 && mock.last_pause == 0u);
  assert(mock.state_during_resume == SND_PCM_STATE_PAUSED);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PAUSED);
  assert(hdr->read_pos == 0u && hdr->write_pos == write_pos);
  assert(snd_pcm_drop(pcm) == 0);
  assert(snd_pcm_close(pcm) == 0);
}

void TestDrainWaitsForConsumerCursorAndPlaybackClock() {
  fex::alsa::ResetBridgeStateForTesting();
  struct PartialConsumerMock : MockAlsaAudio {
    uint32_t notify_bytes[3]{};
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    auto* st = static_cast<PartialConsumerMock*>(userdata);
    const int call = ++st->notify_calls;
    if (call <= 3) st->notify_bytes[call - 1] = bytes_written;
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
    if (call == 1) {
      hdr->read_pos += bytes_written / 2u;
    } else if (call == 2) {
      hdr->read_pos += 12000u;
    } else if (call == 3) {
      hdr->read_pos = hdr->write_pos;
    }
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  constexpr snd_pcm_uframes_t Frames = 24000; // 500 ms at 48 kHz
  std::vector<int16_t> samples(Frames * 2u, 0x1234);
  assert(snd_pcm_writei(pcm, samples.data(), Frames) == static_cast<snd_pcm_sframes_t>(Frames));
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  assert(hdr->write_pos == Frames * 4u);
  assert(hdr->read_pos == Frames * 2u);

  // The first kick consumes only part of the ring. Drain must report EAGAIN
  // without moving the cursor or claiming the remaining bytes were consumed.
  assert(snd_pcm_drain(pcm) == -EAGAIN);
  assert(hdr->read_pos == Frames * 2u + 12000u);
  assert(hdr->write_pos == Frames * 4u);

  // A second kick reaches the write cursor, but the started playback clock still
  // has frames queued. The nonblocking drain must wait for that estimate too.
  assert(snd_pcm_drain(pcm) == -EAGAIN);
  assert(hdr->read_pos == hdr->write_pos);
  assert(mock.notify_calls == 3);
  assert(mock.notify_bytes[0] == Frames * 4u);
  assert(mock.notify_bytes[1] == 0u && mock.notify_bytes[2] == 0u);
  snd_pcm_sframes_t delay = 0;
  assert(snd_pcm_delay(pcm, &delay) == 0 && delay > 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);

  std::this_thread::sleep_for(std::chrono::milliseconds(550));
  assert(snd_pcm_drain(pcm) == 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);
  assert(snd_pcm_delay(pcm, &delay) == 0 && delay == 0);
  assert(hdr->read_pos == hdr->write_pos);
  assert(mock.notify_calls == 3);
  assert(snd_pcm_close(pcm) == 0);
}

void TestBlockingDrainReturnsEintrWithoutDiscardingData() {
  fex::alsa::ResetBridgeStateForTesting();
  struct StalledConsumerMock : MockAlsaAudio {
    std::mutex mutex;
    std::condition_variable cv;
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<StalledConsumerMock*>(userdata);
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      ++st->notify_calls;
    }
    st->cv.notify_all();
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  struct sigaction action {};
  struct sigaction old_action {};
  action.sa_handler = &NoopSignalHandler;
  sigemptyset(&action.sa_mask);
  assert(sigaction(SIGUSR1, &action, &old_action) == 0);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 1, 50000) == 0);
  constexpr snd_pcm_uframes_t Frames = 8192;
  std::vector<int16_t> samples(Frames * 2u, 0x1234);
  assert(snd_pcm_writei(pcm, samples.data(), Frames) == static_cast<snd_pcm_sframes_t>(Frames));
  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  const uint32_t write_pos = hdr->write_pos;

  std::atomic<int> drain_result{INT32_MIN};
  std::thread drainer([&] {
    drain_result.store(snd_pcm_drain(pcm), std::memory_order_release);
  });
  {
    std::unique_lock<std::mutex> lock(mock.mutex);
    (void)mock.cv.wait_for(lock, std::chrono::seconds(2), [&] {
      return mock.notify_calls >= 2;
    });
  }

  for (int attempt = 0; attempt < 1000 && drain_result.load(std::memory_order_acquire) == INT32_MIN; ++attempt) {
    (void)pthread_kill(drainer.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (drain_result.load(std::memory_order_acquire) == INT32_MIN) {
    // Bound the test if the host does not deliver the interrupt as expected.
    hdr->read_pos = hdr->write_pos;
  }
  drainer.join();
  const int result = drain_result.load(std::memory_order_acquire);
  const uint32_t read_pos = hdr->read_pos;
  const uint32_t final_write_pos = hdr->write_pos;
  assert(sigaction(SIGUSR1, &old_action, nullptr) == 0);

  assert(result == -EINTR);
  assert(read_pos == 0u);
  assert(final_write_pos == write_pos);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);
  assert(snd_pcm_close(pcm) == 0);
}

void TestPodStructSizesAndGuestValueCopyMarshaling() {
  static_assert(std::is_trivially_copyable_v<snd_pcm_hw_params_t>);
  static_assert(std::is_trivially_copyable_v<snd_pcm_sw_params_t>);
  static_assert(std::is_trivially_copyable_v<snd_pcm_info_t>);
  static_assert(std::is_trivially_copyable_v<snd_pcm_format_mask_t>);

  assert(snd_pcm_hw_params_sizeof() == sizeof(snd_pcm_hw_params_t));
  assert(snd_pcm_sw_params_sizeof() == sizeof(snd_pcm_sw_params_t));
  assert(snd_pcm_info_sizeof() == sizeof(snd_pcm_info_t));
  assert(snd_pcm_format_mask_sizeof() == sizeof(snd_pcm_format_mask_t));

  // Simulate guest stack-allocated snd_pcm_info_t (alloca using snd_pcm_info_sizeof()).
  std::vector<uint8_t> info_buf(snd_pcm_info_sizeof(), 0);
  auto* info = reinterpret_cast<snd_pcm_info_t*>(info_buf.data());
  snd_pcm_info_set_device(info, 0);
  snd_pcm_info_set_subdevice(info, 0);
  snd_pcm_info_set_stream(info, SND_PCM_STREAM_PLAYBACK);
  assert(info->device == 0 && info->subdevice == 0 && info->stream == SND_PCM_STREAM_PLAYBACK);

  snd_ctl_t* ctl = nullptr;
  assert(snd_ctl_open(&ctl, "hw:0", 0) == 0 && ctl != nullptr);
  assert(snd_ctl_pcm_info(ctl, info) == 0);
  assert(std::strcmp(snd_pcm_info_get_name(info), "FEX Virtual PCM") == 0);

  // Changing device to non-existent 1 must return -ENOENT.
  snd_pcm_info_set_device(info, 1);
  assert(snd_ctl_pcm_info(ctl, info) < 0);
  assert(snd_ctl_close(ctl) == 0);
}

void TestAvailClampedToBufferSizeAndRecover() {
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock;
  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = MockNotify,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  // Request small buffer_size (1024 frames) while ring_capacity is 131072 bytes (32768 frames).
  snd_pcm_hw_params_t hw{};
  assert(snd_pcm_hw_params_any(pcm, &hw) == 0);
  snd_pcm_uframes_t buf_frames = 1024;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, &hw, &buf_frames) == 0);
  assert(snd_pcm_hw_params(pcm, &hw) == 0);

  assert(snd_pcm_recover(pcm, -EINTR, 1) == 0);
  assert(snd_pcm_recover(pcm, -EPIPE, 1) == 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);
  assert(snd_pcm_close(pcm) == 0);
}

void TestMono44100AudioProbeWriteAndDrain() {
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock;
  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = MockNotify,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  snd_pcm_hw_params_t hw{};
  assert(snd_pcm_hw_params_any(pcm, &hw) == 0);
  assert(snd_pcm_hw_params_set_access(pcm, &hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0);
  assert(snd_pcm_hw_params_set_format(pcm, &hw, SND_PCM_FORMAT_S16_LE) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, &hw, 1) == 0);
  unsigned int rate = 44100;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, &hw, &rate, &dir) == 0 && rate == 44100);
  assert(snd_pcm_hw_params(pcm, &hw) == 0);
  assert(mock.open_calls == 1 && mock.last_sample_rate == 44100 && mock.last_channels == 1 &&
         mock.last_format == FEX_AUDIO_FORMAT_S16LE);

  assert(snd_pcm_prepare(pcm) == 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);

  // Write 4410 frames (0.1s of 44100 Hz mono S16_LE = 8820 bytes).
  std::vector<int16_t> mono_samples(4410, 1000);
  assert(snd_pcm_frames_to_bytes(pcm, 4410) == 8820);
  assert(snd_pcm_writei(pcm, mono_samples.data(), 4410) == 4410);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING);
  assert(mock.notify_calls == 1);

  snd_pcm_sframes_t delay = -1;
  assert(snd_pcm_delay(pcm, &delay) == 0 && delay >= 4300 && delay <= 4410);
  const snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
  assert(avail >= 11974 && avail <= 12100);
  assert(snd_pcm_drain(pcm) == 0);
  assert(snd_pcm_state(pcm) == SND_PCM_STATE_PREPARED);
  assert(snd_pcm_close(pcm) == 0);
  assert(mock.close_calls == 1);
}

void TestTwoChunkWriteAndDebugEnv() {
  setenv("FEX_ALSA_DEBUG", "1", 1);
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock;
  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = MockNotify,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, 44100, 1, 50000) == 0);
  std::vector<int16_t> chunk(4410, 8000);
  assert(snd_pcm_writei(pcm, chunk.data(), 4410) == 4410);
  assert(snd_pcm_writei(pcm, chunk.data(), 4410) == 4410);
  assert(mock.notify_calls == 1);
  assert(snd_pcm_close(pcm) == 0);
}

void TestCrossWorkerEbadfReopenPreservesRingAndRetries() {
  fex::alsa::ResetBridgeStateForTesting();
  struct CrossWorkerMock : MockAlsaAudio {
    int ebadf_handle = 50;
    uint32_t last_notify_bytes = 0;
    uint32_t observed_write_pos = 0;
    uint32_t observed_read_pos = 0;
    int16_t observed_first_sample = 0;
  } mock;

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    auto* st = static_cast<CrossWorkerMock*>(userdata);
    ++st->notify_calls;
    if (handle == st->ebadf_handle) {
      return -EBADF;
    }
    st->last_notify_bytes = bytes_written;
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
    st->observed_read_pos = hdr->read_pos;
    st->observed_write_pos = hdr->write_pos;
    auto* samples = reinterpret_cast<const int16_t*>(
        reinterpret_cast<const uint8_t*>(hdr) + FEX_AUDIO_RING_HEADER_BYTES);
    st->observed_first_sample = samples[0];
    hdr->read_pos = hdr->write_pos;
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, 44100, 1, 50000) == 0);
  assert(mock.open_calls == 1);

  std::vector<int16_t> chunk(128, 0x2468);
  assert(snd_pcm_writei(pcm, chunk.data(), 128) == 128);
  assert(mock.open_calls == 2);
  assert(mock.notify_calls == 2);
  assert(mock.last_notify_bytes == 256u);
  assert(mock.observed_read_pos == 0u);
  assert(mock.observed_write_pos == 256u);
  assert(mock.observed_first_sample == 0x2468);

  // Subsequent write uses the newly registered handle without triggering another reopen.
  assert(snd_pcm_writei(pcm, chunk.data(), 128) == 128);
  assert(mock.open_calls == 2);
  assert(mock.notify_calls == 3);
  assert(snd_pcm_close(pcm) == 0);
}

void TestRingBoundsAndNullGuards() {
  fex::alsa::ResetBridgeStateForTesting();
  int16_t buf[16] {};
  snd_pcm_sframes_t delay = -1;

  assert(snd_pcm_writei(nullptr, buf, 4) == -EINVAL);
  assert(snd_pcm_readi(nullptr, buf, 4) == -EINVAL);
  assert(snd_pcm_avail(nullptr) == -EINVAL);
  assert(snd_pcm_delay(nullptr, &delay) == -EINVAL);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_writei(pcm, nullptr, 4) == -EINVAL);
  assert(snd_pcm_writei(pcm, buf, 0) == 0);
  assert(snd_pcm_readi(pcm, nullptr, 4) == -EINVAL);
  assert(snd_pcm_readi(pcm, buf, 0) == 0);
  assert(snd_pcm_delay(pcm, nullptr) == -EINVAL);
  assert(snd_pcm_delay(pcm, &delay) == 0 && delay == 0);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 0) == -EINVAL);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 2048) == -EINVAL);
  snd_pcm_hw_params_free(hw);
  assert(snd_pcm_close(pcm) == 0);

  // Null out-pointer guards on open/malloc and silence helper.
  assert(snd_pcm_open(nullptr, "default", SND_PCM_STREAM_PLAYBACK, 0) == -EINVAL);
  assert(snd_ctl_open(nullptr, "hw:0", 0) == -EINVAL);
  assert(snd_pcm_hw_params_malloc(nullptr) == -EINVAL);
  assert(snd_pcm_sw_params_malloc(nullptr) == -EINVAL);
  assert(snd_pcm_info_malloc(nullptr) == -EINVAL);
  assert(snd_pcm_format_set_silence(SND_PCM_FORMAT_S16_LE, nullptr, 4) == -EINVAL);
  assert(snd_pcm_format_set_silence(SND_PCM_FORMAT_S16_LE, nullptr, 0) == 0);

  // Negative/overflow snd_pcm_frames_to_bytes and oversized snd_pcm_readi guards.
  snd_pcm_t* pcm2 = nullptr;
  assert(snd_pcm_open(&pcm2, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_frames_to_bytes(pcm2, -1) == -EINVAL);
  assert(snd_pcm_frames_to_bytes(pcm2, std::numeric_limits<snd_pcm_sframes_t>::max()) == -EINVAL);
  const snd_pcm_uframes_t bad_read_frames =
      static_cast<snd_pcm_uframes_t>(std::numeric_limits<snd_pcm_sframes_t>::max()) + 1u;
  assert(snd_pcm_readi(pcm2, buf, bad_read_frames) == -EINVAL);
  assert(snd_pcm_close(pcm2) == 0);

  // 1-ch S16_LE (2 bytes/frame) with 64 KiB ring must still clamp avail <= buffer_size (16384).
  snd_pcm_t* pcm_mono = nullptr;
  assert(snd_pcm_open(&pcm_mono, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_set_params(pcm_mono, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, 44100, 1, 50000) == 0);
  const snd_pcm_sframes_t mono_avail = snd_pcm_avail_update(pcm_mono);
  assert(mono_avail >= 0 && static_cast<snd_pcm_uframes_t>(mono_avail) <= 16384u);
  assert(snd_pcm_close(pcm_mono) == 0);
}

void TestConcurrentWriteiAvailDelayAndHwParams() {
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock{};
  FexAudioHostDispatch dispatch{
      .stream_open = &MockOpen,
      .stream_write_notify = &MockNotify,
      .stream_pause = &MockPause,
      .stream_close = &MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0 && pcm != nullptr);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0 && hw != nullptr);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 1) == 0);
  unsigned int rate = 44100;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
  assert(snd_pcm_hw_params(pcm, hw) == 0);

  std::atomic<bool> stop{false};
  std::thread reader([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      const snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
      assert(avail >= 0);
      snd_pcm_sframes_t delay = -1;
      assert(snd_pcm_delay(pcm, &delay) == 0 && delay >= 0);
      const snd_pcm_state_t st = snd_pcm_state(pcm);
      assert(st == SND_PCM_STATE_PREPARED || st == SND_PCM_STATE_RUNNING);
      assert(snd_pcm_frames_to_bytes(pcm, 4410) == 8820);
    }
  });

  std::vector<int16_t> samples(441, 0x1111);
  for (int iter = 0; iter < 50; ++iter) {
    assert(snd_pcm_writei(pcm, samples.data(), 441) == 441);
    if ((iter % 10) == 0) {
      assert(snd_pcm_hw_params(pcm, hw) == 0);
    }
  }
  stop.store(true, std::memory_order_release);
  reader.join();

  snd_pcm_hw_params_free(hw);
  assert(snd_pcm_close(pcm) == 0);
}

void TestRealtimeClockPacingWhenHostConsumesRingImmediately() {
  fex::alsa::ResetBridgeStateForTesting();
  struct ImmediateConsumeMock : MockAlsaAudio {
  } mock{};

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<ImmediateConsumeMock*>(userdata);
    ++st->notify_calls;
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
    hdr->read_pos = hdr->write_pos;
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0 && pcm != nullptr);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0);
  assert(snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 2) == 0);
  unsigned int rate = 44100;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
  snd_pcm_uframes_t buf_sz = 4410;
  snd_pcm_uframes_t per_sz = 441;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf_sz) == 0);
  assert(snd_pcm_hw_params_set_period_size_near(pcm, hw, &per_sz, &dir) == 0);
  assert(snd_pcm_hw_params(pcm, hw) == 0);
  snd_pcm_hw_params_free(hw);

  snd_pcm_sw_params_t* sw = nullptr;
  assert(snd_pcm_sw_params_malloc(&sw) == 0);
  assert(snd_pcm_sw_params_current(pcm, sw) == 0);
  assert(snd_pcm_sw_params_set_avail_min(pcm, sw, 441) == 0);
  assert(snd_pcm_sw_params(pcm, pcm ? sw : nullptr) == 0);
  snd_pcm_sw_params_free(sw);

  std::vector<int16_t> full_buf(4410 * 2, 0x1000);
  assert(snd_pcm_writei(pcm, full_buf.data(), 4410) == 4410);

  snd_pcm_sframes_t delay0 = -1;
  assert(snd_pcm_delay(pcm, &delay0) == 0 && delay0 > 3500);
  const snd_pcm_sframes_t avail0 = snd_pcm_avail_update(pcm);
  assert(avail0 >= 0 && avail0 < 900);

  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  snd_pcm_sframes_t delay1 = -1;
  assert(snd_pcm_delay(pcm, &delay1) == 0);
  const snd_pcm_sframes_t avail1 = snd_pcm_avail_update(pcm);
  assert(delay1 < delay0 - 400 && delay1 > 1000);
  assert(avail1 > avail0 + 400);

  assert(snd_pcm_pause(pcm, 1) == 0);
  snd_pcm_sframes_t delay_paused = -1;
  assert(snd_pcm_delay(pcm, &delay_paused) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  snd_pcm_sframes_t delay_paused_after = -1;
  assert(snd_pcm_delay(pcm, &delay_paused_after) == 0 && delay_paused_after == delay_paused);

  assert(snd_pcm_pause(pcm, 0) == 0);
  const snd_pcm_sframes_t avail_before_refill = snd_pcm_avail_update(pcm);
  if (avail_before_refill > 0) {
    assert(snd_pcm_writei(pcm, full_buf.data(), static_cast<snd_pcm_uframes_t>(avail_before_refill)) ==
           avail_before_refill);
  }
  const auto t0 = std::chrono::steady_clock::now();
  const int wait_rc = snd_pcm_wait(pcm, 100);
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  assert(wait_rc == 1);
  assert(elapsed_ms >= 4);

  assert(snd_pcm_close(pcm) == 0);
}

void TestEnvRateChannelAndMinPeriodClamping() {
  setenv("FEX_ALSA_MAX_RATE", "22050", 1);
  setenv("FEX_ALSA_MAX_CHANNELS", "1", 1);
  setenv("FEX_ALSA_MIN_PERIOD_US", "40000", 1);
  fex::alsa::ResetBridgeStateForTesting();

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);

  unsigned int max_rate = 0;
  int dir = 99;
  assert(snd_pcm_hw_params_get_rate_max(hw, &max_rate, &dir) == 0);
  assert(max_rate == 22050u);
  assert(dir == 0);

  unsigned int max_channels = 0;
  assert(snd_pcm_hw_params_get_channels_max(hw, &max_channels) == 0);
  assert(max_channels == 1u);

  unsigned int rate = 44100u;
  dir = 99;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
  assert(rate == 22050u);
  assert(dir == -1);
  unsigned int got_rate = 0;
  assert(snd_pcm_hw_params_get_rate(hw, &got_rate, nullptr) == 0);
  assert(got_rate == 22050u);

  unsigned int low_rate = 11025u;
  dir = 99;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &low_rate, &dir) == 0);
  assert(low_rate == 11025u);
  assert(dir == 0);

  // Restore rate to 22050 before testing period_time_near calculation.
  rate = 22050u;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, nullptr) == 0);

  unsigned int period_us = 10000u;
  dir = 99;
  assert(snd_pcm_hw_params_set_period_time_near(pcm, hw, &period_us, &dir) == 0);
  assert(period_us == 40000u);
  assert(dir == 1);
  snd_pcm_uframes_t period_frames = 0;
  assert(snd_pcm_hw_params_get_period_size(hw, &period_frames, nullptr) == 0);
  assert(period_frames == 882u);

  unsigned int large_period_us = 50000u;
  dir = 99;
  assert(snd_pcm_hw_params_set_period_time_near(pcm, hw, &large_period_us, &dir) == 0);
  assert(large_period_us == 50000u);
  assert(dir == 0);
  assert(snd_pcm_hw_params_get_period_size(hw, &period_frames, nullptr) == 0);
  assert(period_frames == 1102u);

  // When set_periods_near is followed by a smaller set_buffer_size_near, period_size must clamp <= buffer_size / 2.
  unsigned int periods = 4u;
  assert(snd_pcm_hw_params_set_periods_near(pcm, hw, &periods, nullptr) == 0);
  snd_pcm_uframes_t small_buf = 882u;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &small_buf) == 0);
  assert(snd_pcm_hw_params_get_period_size(hw, &period_frames, nullptr) == 0);
  assert(period_frames <= small_buf / 2u);

  snd_pcm_hw_params_free(hw);
  assert(snd_pcm_close(pcm) == 0);

  unsetenv("FEX_ALSA_MAX_RATE");
  unsetenv("FEX_ALSA_MAX_CHANNELS");
  unsetenv("FEX_ALSA_MIN_PERIOD_US");
  fex::alsa::ResetBridgeStateForTesting();

  // Verify defaults are restored after ResetBridgeStateForTesting().
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_get_rate_max(hw, &max_rate, nullptr) == 0);
  assert(max_rate == 96000u);
  assert(snd_pcm_hw_params_get_channels_max(hw, &max_channels) == 0);
  assert(max_channels == 2u);
  snd_pcm_hw_params_free(hw);
  assert(snd_pcm_close(pcm) == 0);
}

void TestFloatLEStereoDefaultBufferClampsToRingCapacityAndPaces() {
  fex::alsa::ResetBridgeStateForTesting();
  struct ImmediateConsumeMock : MockAlsaAudio {
  } mock{};

  auto notify_cb = [](int32_t handle, uint32_t bytes_written, void* userdata) -> int32_t {
    (void)handle;
    (void)bytes_written;
    auto* st = static_cast<ImmediateConsumeMock*>(userdata);
    ++st->notify_calls;
    auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(st->ring_ptr));
    hdr->read_pos = hdr->write_pos;
    return 0;
  };

  FexAudioHostDispatch dispatch{
      .stream_open = MockOpen,
      .stream_write_notify = notify_cb,
      .stream_pause = MockPause,
      .stream_close = MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0);
  assert(snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_FLOAT_LE) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 2) == 0);
  unsigned int rate = 22050u;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
  // Request oversized buffer_size = 32768 (> 16384 frames for 8 B/frame in 131072 B ring).
  snd_pcm_uframes_t req_buf = 32768u;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &req_buf) == 0 && req_buf == 16384u);
  assert(snd_pcm_hw_params(pcm, hw) == 0);

  snd_pcm_uframes_t buf_sz = 0, per_sz = 0;
  assert(snd_pcm_hw_params_get_buffer_size(hw, &buf_sz) == 0 && buf_sz == 16384u);
  assert(snd_pcm_hw_params_get_period_size(hw, &per_sz, nullptr) == 0 && per_sz <= 8192u);
  snd_pcm_hw_params_free(hw);

  std::vector<float> buf(8192 * 2, 0.1f);
  assert(snd_pcm_writei(pcm, buf.data(), 8192) == 8192);
  const snd_pcm_sframes_t avail_half = snd_pcm_avail_update(pcm);
  assert(avail_half >= 8000 && avail_half < 8500);

  assert(snd_pcm_writei(pcm, buf.data(), 8192) == 8192);
  const snd_pcm_sframes_t avail_full = snd_pcm_avail_update(pcm);
  assert(avail_full >= 0 && avail_full < 500);
  snd_pcm_sframes_t delay_full = -1;
  assert(snd_pcm_delay(pcm, &delay_full) == 0 && delay_full > 15500);

  assert(snd_pcm_close(pcm) == 0);
}

void TestSetPeriodsNearPreservesPeriodSizeAndClampsBufferTime() {
  setenv("FEX_ALSA_MIN_PERIOD_US", "20000", 1);
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock{};
  FexAudioHostDispatch dispatch{
      .stream_open = &MockOpen,
      .stream_write_notify = &MockNotify,
      .stream_pause = &MockPause,
      .stream_close = &MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);
  assert(snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_FLOAT_LE) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 2) == 0);
  unsigned int rate = 44100u;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);

  // 1. set_period_size_near raises small period_size to min_period_frames (44100 * 20000 / 1e6 = 882) with dir=1.
  snd_pcm_uframes_t req_period = 256u;
  dir = 0;
  assert(snd_pcm_hw_params_set_period_size_near(pcm, hw, &req_period, &dir) == 0);
  assert(req_period == 882u && dir == 1);

  // 2. set_periods_near preserves period_size (882) and updates buffer_size = 882 * 4 = 3528.
  unsigned int periods = 4u;
  dir = 99;
  assert(snd_pcm_hw_params_set_periods_near(pcm, hw, &periods, &dir) == 0);
  assert(periods == 4u && dir == 0);
  snd_pcm_uframes_t got_per = 0, got_buf = 0;
  assert(snd_pcm_hw_params_get_period_size(hw, &got_per, nullptr) == 0 && got_per == 882u);
  assert(snd_pcm_hw_params_get_buffer_size(hw, &got_buf) == 0 && got_buf == 3528u);

  // 3. set_periods_near clamps target_buf to MaxRingFramesForParams (131072 / 8 = 16384) and updates *val.
  req_period = 2048u;
  assert(snd_pcm_hw_params_set_period_size_near(pcm, hw, &req_period, &dir) == 0);
  assert(req_period == 2048u);
  periods = 16u;
  dir = 0;
  assert(snd_pcm_hw_params_set_periods_near(pcm, hw, &periods, &dir) == 0);
  assert(periods == 8u && dir == -1);
  assert(snd_pcm_hw_params_get_period_size(hw, &got_per, nullptr) == 0 && got_per == 2048u);
  assert(snd_pcm_hw_params_get_buffer_size(hw, &got_buf) == 0 && got_buf == 16384u);

  // 4. set_buffer_time_near clamps frames to MaxRingFramesForParams (16384) and updates *val/*dir.
  unsigned int buf_time_us = 1000000u; // 44100 frames > 16384 max frames
  dir = 0;
  assert(snd_pcm_hw_params_set_buffer_time_near(pcm, hw, &buf_time_us, &dir) == 0);
  assert(dir == -1 && buf_time_us < 1000000u);
  assert(snd_pcm_hw_params_get_buffer_size(hw, &got_buf) == 0 && got_buf == 16384u);

  // 5. snd_pcm_hw_params enforces min_period_frames (882) when period_size is smaller, clamped to buffer_size / 2.
  snd_pcm_uframes_t small_buf = 1200u;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &small_buf) == 0);
  // Force a small period_size directly to test snd_pcm_hw_params enforcement.
  hw->period_size = 100u;
  assert(snd_pcm_hw_params(pcm, hw) == 0);
  assert(mock.capacity == 131072u);
  assert(snd_pcm_hw_params_get_period_size(hw, &got_per, nullptr) == 0 && got_per == 600u);

  // 6. Larger buffer allows full min_period_frames (882).
  snd_pcm_uframes_t med_buf = 4096u;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &med_buf) == 0);
  hw->period_size = 100u;
  assert(snd_pcm_hw_params(pcm, hw) == 0);
  assert(snd_pcm_hw_params_get_period_size(hw, &got_per, nullptr) == 0 && got_per == 882u);

  snd_pcm_hw_params_free(hw);
  assert(snd_pcm_close(pcm) == 0);
  unsetenv("FEX_ALSA_MIN_PERIOD_US");
  fex::alsa::ResetBridgeStateForTesting();
}

void TestStereoDefaultAvailMinFloorAndWriteiNotifySkip() {
  unsetenv("FEX_ALSA_MAX_CHANNELS");
  fex::alsa::ResetBridgeStateForTesting();
  MockAlsaAudio mock{};
  FexAudioHostDispatch dispatch{
      .stream_open = &MockOpen,
      .stream_write_notify = &MockNotify,
      .stream_pause = &MockPause,
      .stream_close = &MockClose,
      .userdata = &mock,
  };
  fex_audio_set_host_dispatch(&dispatch);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0 && pcm != nullptr);
  snd_pcm_hw_params_t* hw = nullptr;
  assert(snd_pcm_hw_params_malloc(&hw) == 0);
  assert(snd_pcm_hw_params_any(pcm, hw) == 0);

  unsigned int max_ch = 0;
  assert(snd_pcm_hw_params_get_channels_max(hw, &max_ch) == 0 && max_ch == 2u);

  assert(snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0);
  assert(snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE) == 0);
  assert(snd_pcm_hw_params_set_channels(pcm, hw, 2) == 0);
  unsigned int rate = 44100;
  int dir = 0;
  assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
  snd_pcm_uframes_t buf_sz = 4096;
  snd_pcm_uframes_t per_sz = 512;
  assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf_sz) == 0);
  assert(snd_pcm_hw_params_set_period_size_near(pcm, hw, &per_sz, &dir) == 0);
  assert(snd_pcm_hw_params(pcm, hw) == 0);
  snd_pcm_hw_params_free(hw);

  // avail_min=1 must be floored to period_size (512).
  snd_pcm_sw_params_t* sw = nullptr;
  assert(snd_pcm_sw_params_malloc(&sw) == 0);
  assert(snd_pcm_sw_params_current(pcm, sw) == 0);
  assert(snd_pcm_sw_params_set_avail_min(pcm, sw, 1) == 0);
  assert(snd_pcm_sw_params(pcm, sw) == 0);
  assert(snd_pcm_sw_params_current(pcm, sw) == 0);
  assert(sw->avail_min == 512u);
  snd_pcm_sw_params_free(sw);

  auto* hdr = reinterpret_cast<FexAudioRingHeader*>(static_cast<uintptr_t>(mock.ring_ptr));
  assert(hdr != nullptr);

  // 1. Stream start notifies.
  std::vector<int16_t> frames1536(1536 * 2, 0x1111);
  assert(snd_pcm_writei(pcm, frames1536.data(), 1536) == 1536);
  assert(mock.notify_calls == 1);

  // 2. Running stream with buffered_frames (1536) > 2 * period_size (1024) skips redundant notify.
  std::vector<int16_t> frames512(512 * 2, 0x2222);
  assert(snd_pcm_writei(pcm, frames512.data(), 512) == 512);
  assert(mock.notify_calls == 1);

  // 3. Underrun recovery notifies even when buffered_frames > 2 * period_size.
  hdr->underrun_count = 1u;
  assert(snd_pcm_writei(pcm, frames512.data(), 512) == 512);
  assert(mock.notify_calls == 2);

  // 4. Drain notifies for pending bytes.
  assert(snd_pcm_drain(pcm) == 0);
  assert(mock.notify_calls == 3);

  assert(snd_pcm_close(pcm) == 0);
  fex::alsa::ResetBridgeStateForTesting();
}

void TestLinuxAlsaDeviceBackend() {
  const std::string pcm_path =
      "/tmp/wafex_alsa_dev_test_" + std::to_string(static_cast<long>(::getpid())) + ".pcm";
  {
    std::FILE* init_fp = std::fopen(pcm_path.c_str(), "wb");
    assert(init_fp != nullptr);
    std::fclose(init_fp);
  }
  ::setenv("WAFEX_AUDIO_BACKEND", "alsa_dev", 1);
  ::setenv("WAFEX_ALSA_PCM_PATH", pcm_path.c_str(), 1);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(pcm != nullptr);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                            2, 48000, 1, 20000) == 0);
  std::vector<int16_t> samples(256 * 2);
  for (size_t i = 0; i < samples.size(); ++i) {
    samples[i] = static_cast<int16_t>((i * 17) & 0x7fff);
  }
  assert(snd_pcm_writei(pcm, samples.data(), 256) == 256);
  assert(snd_pcm_drain(pcm) == 0);
  assert(snd_pcm_close(pcm) == 0);

  std::FILE* fp = std::fopen(pcm_path.c_str(), "rb");
  assert(fp != nullptr);
  std::vector<int16_t> readback(256 * 2);
  const size_t got = std::fread(readback.data(), sizeof(int16_t), readback.size(), fp);
  std::fclose(fp);
  assert(got == readback.size());
  assert(readback == samples);

  ::unlink(pcm_path.c_str());
  ::unsetenv("WAFEX_AUDIO_BACKEND");
  ::unsetenv("WAFEX_ALSA_PCM_PATH");
  fex::alsa::ResetBridgeStateForTesting();
}

void TestLinuxAlsaDeviceBackendWraparound() {
  fex::alsa::ResetBridgeStateForTesting();
  const std::string pcm_path =
      "/tmp/test_wafex_alsa_dev_wrap_" + std::to_string(static_cast<long>(::getpid())) + ".pcm";
  {
    std::FILE* init_fp = std::fopen(pcm_path.c_str(), "wb");
    assert(init_fp != nullptr);
    std::fclose(init_fp);
  }
  ::setenv("WAFEX_AUDIO_BACKEND", "alsa_dev", 1);
  ::setenv("WAFEX_ALSA_PCM_PATH", pcm_path.c_str(), 1);

  snd_pcm_t* pcm = nullptr;
  assert(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0);
  assert(pcm != nullptr);
  assert(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                            2, 48000, 1, 20000) == 0);

  // Write 60,000 stereo S16_LE frames (240,000 bytes > 131,072-byte ring capacity)
  // in 4,000-frame chunks to verify monotonic read_pos across ring wraparound.
  constexpr size_t kChunkFrames = 4000;
  constexpr size_t kChunks = 15;
  std::vector<int16_t> chunk(kChunkFrames * 2, 0x1122);
  for (size_t c = 0; c < kChunks; ++c) {
    assert(snd_pcm_writei(pcm, chunk.data(), kChunkFrames) == static_cast<snd_pcm_sframes_t>(kChunkFrames));
  }
  assert(snd_pcm_drain(pcm) == 0);
  assert(snd_pcm_close(pcm) == 0);

  std::FILE* fp = std::fopen(pcm_path.c_str(), "rb");
  assert(fp != nullptr);
  assert(std::fseek(fp, 0, SEEK_END) == 0);
  const long file_bytes = std::ftell(fp);
  std::fclose(fp);
  assert(file_bytes == static_cast<long>(kChunkFrames * kChunks * 4));

  ::unlink(pcm_path.c_str());
  ::unsetenv("WAFEX_AUDIO_BACKEND");
  ::unsetenv("WAFEX_ALSA_PCM_PATH");
  fex::alsa::ResetBridgeStateForTesting();
}

} // namespace

int main() {
  TestSetParamsAndWriteiS16LE();
  TestHwParamsAndFloatLEWraparound();
  TestCardEnumerationAndWineAlsaHelpers();
  TestOversizedWriteiClampsToRingCapacityAndDrains();
  TestWriteiDoesNotOverwriteDelayedConsumerAcrossUnalignedWrap();
  TestBlockingWriteiNotifiesAndWaitsForRingSpace();
  TestBlockingWriteiPropagatesNotifyErrorWithoutCommitting();
  TestBlockingWriteiReturnsEintrWithoutConsumerProgress();
  TestDrainPreservesPendingDataOnNotifyError();
  TestPausedDrainPropagatesResumeFailureWithoutDiscarding();
  TestDrainWaitsForConsumerCursorAndPlaybackClock();
  TestBlockingDrainReturnsEintrWithoutDiscardingData();
  TestPodStructSizesAndGuestValueCopyMarshaling();
  TestAvailClampedToBufferSizeAndRecover();
  TestMono44100AudioProbeWriteAndDrain();
  TestTwoChunkWriteAndDebugEnv();
  TestCrossWorkerEbadfReopenPreservesRingAndRetries();
  TestRingBoundsAndNullGuards();
  TestConcurrentWriteiAvailDelayAndHwParams();
  TestRealtimeClockPacingWhenHostConsumesRingImmediately();
  TestEnvRateChannelAndMinPeriodClamping();
  TestFloatLEStereoDefaultBufferClampsToRingCapacityAndPaces();
  TestSetPeriodsNearPreservesPeriodSizeAndClampsBufferTime();
  TestStereoDefaultAvailMinFloorAndWriteiNotifySkip();
  TestLinuxAlsaDeviceBackend();
  TestLinuxAlsaDeviceBackendWraparound();
  return 0;
}
