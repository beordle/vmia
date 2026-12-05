#ifndef ELF_RUNTIME_WINDOWS_CONTROL_H
#define ELF_RUNTIME_WINDOWS_CONTROL_H

// A Windows worker's control channel (refactor/11-snapshot.md): what the Linux worker's
// ELFRUN_CONTROL FIFO is, over a named pipe \\.\pipe\NAME. The launcher makes the pipe
// (`elfrun run --control NAME`) and hands its server end to the worker, which answers one client
// at a time on a thread of its own. A client (`elfrun control NAME COMMAND [FILE]`) connects, writes
// one command line and reads the result. The CLI commands:
//
//   snapshot        the reply is the snapshot of the running process, which then goes on
//   snapshot-exit   the process ends with status 0 after publication is confirmed
//   camera-attach   attach the instance's virtual camera
//   camera-detach   detach the instance's virtual camera
//   audio-attach    attach the launcher's playback and capture endpoints
//   audio-detach    detach both audio endpoints while keeping the guest streams open
//   audio-select    select the host output or input used by the instance
//
// The worker never opens a host path, which a sandboxed worker cannot: the snapshot comes back
// through the pipe, and the client writes it to a temporary sibling and renames it to FILE once
// it is whole, as the Linux worker does. A reply is a run of frames, each u8 kind, u32 length
// (little-endian) and that many bytes: CONTROL_DATA frames hold the snapshot, and the last frame
// is CONTROL_DONE (no bytes) or CONTROL_FAILED (why, as text). For snapshot-exit-commit the
// worker remains frozen after CONTROL_DONE. The client sends 'c' after syncing and publishing
// FILE. The worker acknowledges it with 'a' and ends. Disconnect or timeout before 'c' thaws it.
// The old unconfirmed snapshot-exit wire command is refused.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stddef.h>
#include <stdbool.h>

// What the worker does for the channel.
typedef struct {
    // Freezes the process and writes its whole snapshot through `emit` (core/snapshot/snapshot.h's
    // SnapshotWriter.emit). Returns 0, or a negative Linux errno with why in `message`. The
    // process stays frozen until `resume`.
    int (*take)(int (*emit)(void *context, const void *data, size_t size), void *context, char *message,
                size_t capacity);
    // Lets the process go on; with `end` (the client authorized exit after publication), ends it
    // instead, with status 0.
    void (*resume)(int end);
    int (*camera)(bool present);
    int (*audio)(bool attached);
    int (*select_audio)(bool input, const char *id);
} WindowsControlHost;

// In the launcher: the server end of a new pipe \\.\pipe\`name`, inheritable, which only this
// user's processes on this machine can connect to. NULL, with the Windows error in *error.
HANDLE windows_control_create(const wchar_t *name, DWORD *error);

// In the worker: answers the commands that come on `pipe`, on a thread of its own, which takes
// the pipe. 0, or -1 when the thread cannot start.
int windows_control_start(HANDLE pipe, const WindowsControlHost *host);

// Sends a command to the worker, and writes the reply to `file` for snapshot commands.
// Returns 0, 1 if the worker rejects the command, or 125 if the channel fails.
int windows_control_command(const wchar_t *name, const wchar_t *command, const wchar_t *file);
int windows_control_select_audio(const wchar_t *name, const wchar_t *direction, const wchar_t *id);

#endif
