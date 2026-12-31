#ifndef ELF_RUNTIME_HOST_LINUX_CLOUDFS_ABSENT_H
#define ELF_RUNTIME_HOST_LINUX_CLOUDFS_ABSENT_H

// Which parts of a cloudfs volume's working files this machine does not have (refactor/63-cloudfs.md, section 9).
//
// A file is cut into pieces of CLOUDFS_PIECE bytes. An absent piece is a hole in the working file, and its bytes are
// those the session's version has there: whatever changes a piece has it brought first. Everything else
// is present, and so is what the map does not know.
//
// The map is memory that every process of the instance maps, of a file beside the working files, so that it is
// there after all of them are killed, as they are. It is changed under the volume's lock, and looked at
// without it: who reads a file then asks `moves` whether a piece may have gone meanwhile.

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    CLOUDFS_PIECE = 1 << 20,
    CLOUDFS_SPAN_WORDS = 8,
    CLOUDFS_SPAN_PIECES = CLOUDFS_SPAN_WORDS * 64,
    CLOUDFS_SPANS = 4096,
};

typedef _Atomic uint64_t CloudfsPieces[CLOUDFS_SPAN_WORDS]; // a bit for each piece of a span

typedef struct {
    _Atomic uint64_t inode; // of the working file; what a span without an absent piece says counts for nothing
    _Atomic uint64_t index; // it is of pieces [index, index + 1) * CLOUDFS_SPAN_PIECES
    _Atomic uint64_t id;    // the file's in the version
    CloudfsPieces absent;
    // Requests, to the broker's process (cloudfs_pieces.c): who waits for a piece asks for it here.
    CloudfsPieces wanted, failed;
} CloudfsSpan;

typedef struct {
    _Atomic uint64_t count; // of absent pieces
    _Atomic uint64_t moves; // raised after a piece is marked and before its bytes go
    CloudfsSpan spans[CLOUDFS_SPANS];
} CloudfsAbsent;

// The pieces that hold bytes [offset, end), end > offset: from cloudfs_piece(offset) to cloudfs_piece(end - 1).
static inline uint64_t cloudfs_piece(uint64_t offset) { return offset / CLOUDFS_PIECE; }

#define CLOUDFS_NO_PIECE UINT64_MAX
// The first absent piece of [first, last], or CLOUDFS_NO_PIECE. `span`, when given, is where it is recorded.
uint64_t cloudfs_absent_next(CloudfsAbsent *map, uint64_t inode, uint64_t first, uint64_t last, CloudfsSpan **span);
// The bytes, in whole blocks, that absent pieces of a file of `size` bytes stand for.
uint64_t cloudfs_absent_bytes(CloudfsAbsent *map, uint64_t inode, uint64_t size);

// The id in the version of a file of `size` bytes that has an absent piece; 0 for one that has none.
uint64_t cloudfs_absent_id(CloudfsAbsent *map, uint64_t inode, uint64_t size);

// With the volume's lock held. mark: 0, or -LINUX_ENOSPC when the map has no room, and the piece must stay.
int cloudfs_absent_mark(CloudfsAbsent *map, uint64_t inode, uint64_t id, uint64_t piece);
void cloudfs_absent_clear(CloudfsAbsent *map, uint64_t inode, uint64_t piece);
// Of the file's pieces from `first` on: they are no part of it any more.
void cloudfs_absent_forget(CloudfsAbsent *map, uint64_t inode, uint64_t first);
// As the last instance left it: without its requests.
void cloudfs_absent_adopt(CloudfsAbsent *map);

static inline int cloudfs_piece_get(CloudfsPieces pieces, uint64_t piece) {
    const unsigned bit = piece % CLOUDFS_SPAN_PIECES;
    return (int)(atomic_load_explicit(&pieces[bit / 64], memory_order_acquire) >> (bit % 64) & 1);
}
static inline void cloudfs_piece_set(CloudfsPieces pieces, uint64_t piece, int value) {
    const unsigned bit = piece % CLOUDFS_SPAN_PIECES;
    if (value) atomic_fetch_or(&pieces[bit / 64], UINT64_C(1) << (bit % 64));
    else atomic_fetch_and(&pieces[bit / 64], ~(UINT64_C(1) << (bit % 64)));
}

#endif
