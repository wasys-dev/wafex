// SPDX-License-Identifier: MIT
/*
$info$
tags: protosubset|utils
desc: Minimal CompilerDefs subset. Merge note: drop in favor of FEXCore's real
CompilerDefs when merging; spellings here match upstream.
$end_info$
*/
#pragma once

#define FEX_DEFAULT_VISIBILITY __attribute__((visibility("default")))
#define FEX_ALLOCA_MAX_SIZE (2 * 1024 * 1024)
#define FEXCORE_PRESERVE_ALL_ABI __attribute__((preserve_all))
#define FEX_PACKED __attribute__((packed))
