// Zstandard's encoder, the second compilation unit built of the vendored sources in lib/: what upstream's
// build/single_file_libs/zstd-in.c amalgamates beyond the decoder's files, with the same settings. It
// links with zstd_decoder.c, which has what both use (lib/common). Nothing under lib/ is edited
// (UPSTREAM.txt). vmia calls it only through core/util/zstd_compress.h.

// The settings of upstream's single-file library: no debugging, no legacy formats, no assembly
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
// One thread: zstdmt_compress.c is not vendored.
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

#include "lib/compress/fse_compress.c"
#include "lib/compress/hist.c"
#include "lib/compress/huf_compress.c"
#include "lib/compress/zstd_compress_literals.c"
#include "lib/compress/zstd_compress_sequences.c"
#include "lib/compress/zstd_compress_superblock.c"
#include "lib/compress/zstd_preSplit.c"
#include "lib/compress/zstd_compress.c"
#include "lib/compress/zstd_double_fast.c"
#include "lib/compress/zstd_fast.c"
#include "lib/compress/zstd_lazy.c"
#include "lib/compress/zstd_ldm.c"
#include "lib/compress/zstd_opt.c"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
