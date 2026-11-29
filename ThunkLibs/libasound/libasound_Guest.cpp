// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|asound
$end_info$
*/

#include "AlsaBridgeRuntime.h"
#include "common/Guest.h"

#include <cerrno>

#include "thunkgen_guest_libasound.inl"

LOAD_LIB(libasound)

extern "C" {

const char* snd_pcm_name(snd_pcm_t* pcm) {
  (void)pcm;
  return "default";
}

size_t snd_pcm_hw_params_sizeof(void) { return 64; }
size_t snd_pcm_sw_params_sizeof(void) { return 32; }
size_t snd_pcm_info_sizeof(void) { return 16; }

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
