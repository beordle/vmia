// Zstandard's decoder (RFC 8878), the one compilation unit vmia builds of the vendored sources in
// lib/: the files upstream's build/single_file_libs/zstddeclib-in.c amalgamates, included here as
// they are, with the same settings. Nothing under lib/ is edited (UPSTREAM.txt; refactor/31-cli.md,
// section 2.1). vmia calls it only through core/util/archive.h.

// The settings of upstream's single-file decoder: no debugging, no legacy formats, no assembly
// (it is not portable to every host's assembler), xxHash private to this unit.
#define DEBUGLEVEL 0
#define MEM_MODULE
#undef XXH_NAMESPACE
#define XXH_NAMESPACE ZSTD_
#undef XXH_PRIVATE_API
#define XXH_PRIVATE_API
#undef XXH_INLINE_ALL
#define XXH_INLINE_ALL
#define ZSTD_LEGACY_SUPPORT 0
#define ZSTD_STRIP_ERROR_STRINGS
#define ZSTD_TRACE 0
#define ZSTD_DISABLE_ASM 1
// One thread: vmia decodes a stream at a time.
#define ZSTD_MULTITHREAD_DISABLED 1

#define ZSTD_DEPS_NEED_MALLOC
#include "lib/common/zstd_deps.h"

// Upstream's code is not written for vmia's warnings; it is checked by upstream, not here.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

#include "lib/common/debug.c"
#include "lib/common/entropy_common.c"
#include "lib/common/error_private.c"
#include "lib/common/fse_decompress.c"
#include "lib/common/zstd_common.c"

#include "lib/decompress/huf_decompress.c"
#include "lib/decompress/zstd_ddict.c"
#include "lib/decompress/zstd_decompress.c"
#include "lib/decompress/zstd_decompress_block.c"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
