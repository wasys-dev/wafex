// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "AlsaBridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<>
struct fex_gen_type<snd_pcm_t> : fexgen::opaque_type {};

template<>
struct fex_gen_type<snd_pcm_hw_params_t> : fexgen::opaque_type {};

template<>
struct fex_gen_type<snd_pcm_sw_params_t> : fexgen::opaque_type {};

template<>
struct fex_gen_type<snd_pcm_info_t> : fexgen::opaque_type {};

template<>
struct fex_gen_type<snd_ctl_t> : fexgen::opaque_type {};

template<>
struct fex_gen_type<snd_pcm_format_mask_t> : fexgen::opaque_type {};

template<>
struct fex_gen_config<&::snd_pcm_open> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_close> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_name>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_type> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_stream> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_state> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_prepare> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_start> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_drop> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_drain> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_pause> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_reset> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_recover> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_nonblock> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_set_params> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::snd_pcm_hw_params_sizeof>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_malloc>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_free>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_any> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_access> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_format> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_channels> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_rate> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_rate_near> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_buffer_size_near> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_period_size_near> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_buffer_time_near> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_period_time_near> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_buffer_size> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_period_size> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_channels> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_rate> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::snd_pcm_sw_params_sizeof>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params_malloc>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params_free>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params_current> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params_set_start_threshold> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params_set_avail_min> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::snd_pcm_info_sizeof>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_info_malloc>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_info_free>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_pcm_info> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::snd_pcm_writei> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_avail> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_avail_update> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_delay> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_wait> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_frames_to_bytes> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_bytes_to_frames> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_format_physical_width>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_strerror>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::snd_card_next> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_card_get_name>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};
template<>
struct fex_gen_config<&::snd_ctl_open> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_ctl_close> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_ctl_pcm_next_device> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_ctl_pcm_info> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::snd_pcm_info_set_device> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_info_set_subdevice> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_info_set_stream> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_info_get_name>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_channels_min> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_channels_max> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_rate_min> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_rate_max> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_get_format_mask> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_hw_params_set_periods_near> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_sw_params_set_stop_threshold> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::snd_pcm_readi> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&::snd_pcm_rewind> : fexgen::custom_host_impl {};
