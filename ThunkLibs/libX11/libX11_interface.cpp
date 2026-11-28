// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <common/GeneratorInterface.h>

#include "X11BridgeRuntime.h"

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

template<>
struct fex_gen_type<Display> : fexgen::opaque_type {};

template<>
struct fex_gen_type<_XGC> : fexgen::opaque_type {};

template<>
struct fex_gen_type<XImage> : fexgen::opaque_type {};

template<>
struct fex_gen_type<XEvent> : fexgen::opaque_type {};

template<>
struct fex_gen_config<&::fex_XOpenDisplay> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XCloseDisplay> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XDefaultRootWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XCreateSimpleWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XDestroyWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XMapWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XStoreName> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XSelectInput> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XCreateGC> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XFreeGC> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XPutImage> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XFlush> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XSync> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XPending> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XNextEvent> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XDefaultScreen> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XRootWindow> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XSetForeground> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XFillRectangle> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fex_XResizeWindow> : fexgen::custom_host_impl {};
