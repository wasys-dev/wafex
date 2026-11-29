// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "WaylandThinABI.h"
#include "WaylandBridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<>
struct fex_gen_type<wl_display> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_registry> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_compositor> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_surface> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_shm> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_shm_pool> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_buffer> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_seat> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_keyboard> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_pointer> : fexgen::opaque_type {};

template<>
struct fex_gen_type<xdg_wm_base> : fexgen::opaque_type {};

template<>
struct fex_gen_type<xdg_surface> : fexgen::opaque_type {};

template<>
struct fex_gen_type<xdg_toplevel> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_interface> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_registry_listener> : fexgen::opaque_type {};

template<>
struct fex_gen_type<xdg_toplevel_listener> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_keyboard_listener> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_pointer_listener> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_subcompositor> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_subsurface> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_data_device_manager> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_data_device> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_data_source> : fexgen::opaque_type {};

template<>
struct fex_gen_type<wl_data_offer> : fexgen::opaque_type {};

template<>
struct fex_gen_type<xdg_positioner> : fexgen::opaque_type {};

template<>
struct fex_gen_type<xdg_popup> : fexgen::opaque_type {};

template<>
struct fex_gen_config<&::fex_wl_display_connect> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_display_disconnect>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_display_dispatch>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_display_roundtrip>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_display_get_registry> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_registry_add_listener>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_registry_bind> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_compositor_create_surface> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_surface_attach>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_surface_damage> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_surface_commit>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_surface_destroy>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_shm_create_pool>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_shm_pool_get_data>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_shm_pool_create_buffer>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_shm_pool_destroy>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_buffer_destroy>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_xdg_wm_base_get_xdg_surface> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_xdg_surface_get_toplevel> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_xdg_toplevel_set_title> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_xdg_toplevel_add_listener>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_seat_get_keyboard> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_seat_get_pointer> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_wl_keyboard_add_listener>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::fex_wl_pointer_add_listener>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmWaylandUploadSurfacePixels>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<>
struct fex_gen_config<&::FEXWasmWaylandPollEvents>
    : fexgen::custom_host_impl, fexgen::custom_guest_entrypoint {};

template<> struct fex_gen_config<&::fex_wl_subcompositor_get_subsurface> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_subsurface_set_position> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_subsurface_place_above> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_subsurface_place_below> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_subsurface_set_sync> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_subsurface_set_desync> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_subsurface_destroy> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_device_manager_create_data_source> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_device_manager_get_data_device> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_source_offer> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_source_destroy> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_device_set_selection> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_offer_receive> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_data_offer_destroy> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_clipboard_set_text> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_wl_clipboard_get_text> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_wm_base_create_positioner> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_positioner_set_size> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_positioner_set_anchor_rect> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_positioner_set_anchor> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_positioner_set_gravity> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_positioner_set_offset> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_positioner_destroy> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_surface_get_popup> : fexgen::custom_host_impl {};
template<> struct fex_gen_config<&::fex_xdg_popup_destroy> : fexgen::custom_host_impl {};
