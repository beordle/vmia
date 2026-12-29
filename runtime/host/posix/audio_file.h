#ifndef ELF_RUNTIME_HOST_POSIX_AUDIO_FILE_H
#define ELF_RUNTIME_HOST_POSIX_AUDIO_FILE_H

#include "core/host_audio.h"

// `--debug audio-file=FILE`: the instance's sound written to a file instead of played, on a machine
// without a sound device or for a test that wants to know what was played and when.
//
// The file is records, each of six little-endian uint32_t and what follows them: the process, the
// stream, what happens ('O' opened, 'W' written, 'D' dropped, 'C' closed), the monotonic time in
// milliseconds, the rate (of 'O': rate << 2 | channels), and the bytes of PCM that follow (of 'W').
// tests/linux/audio_file.py reads it.
//
// Makes FILE, or returns NULL with errno.
const HostAudio *posix_audio_file(const char *path);

#endif
