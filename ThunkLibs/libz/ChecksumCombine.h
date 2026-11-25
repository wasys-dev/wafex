// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <type_traits>
#include <zlib.h>

// The pinned library builds the ordinary and large-file symbols. The public
// zlib header can hide or alias declarations based on large-file macros.
#ifdef crc32_combine
#undef crc32_combine
#endif
#ifdef crc32_combine_gen
#undef crc32_combine_gen
#endif
#ifdef adler32_combine
#undef adler32_combine
#endif

static_assert(sizeof(z_off_t) == sizeof(int64_t) && std::is_signed_v<z_off_t>);
static_assert(sizeof(z_off64_t) == sizeof(int64_t) && std::is_signed_v<z_off64_t>);

extern "C" uLong ZEXPORT crc32_combine(uLong First, uLong Second, z_off_t SecondLength);
extern "C" uLong ZEXPORT crc32_combine64(uLong First, uLong Second, z_off64_t SecondLength);
extern "C" uLong ZEXPORT crc32_combine_gen(z_off_t SecondLength);
extern "C" uLong ZEXPORT crc32_combine_gen64(z_off64_t SecondLength);
extern "C" uLong ZEXPORT crc32_combine_op(uLong First, uLong Second, uLong Operator);
extern "C" uLong ZEXPORT adler32_combine(uLong First, uLong Second, z_off_t SecondLength);
extern "C" uLong ZEXPORT adler32_combine64(uLong First, uLong Second, z_off64_t SecondLength);
