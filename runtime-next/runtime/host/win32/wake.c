// The Windows host's part of cross-process wake-ups (core/event/wake.h): each process that waits has a
// named auto-reset event, elfrun-wake-<host process id>, which only its relay thread waits on;
// a notifier opens another process's event once and keeps the handle. A set event stays set until
// the relay waits, so a wake between the relay's look and its sleep is never lost.

#include "core/event/wake.h"
#include "signals.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdlib.h>

enum { OPENED = 32 };

static SRWLOCK lock = SRWLOCK_INIT;
static struct {
    int64_t host;
    HANDLE event;
} opened[OPENED];
static unsigned next_slot;
static HANDLE own;

static void event_name(int64_t host, wchar_t name[WINDOWS_OBJECT_NAME_CHARS]) {
    windows_object_name(name, L"elfrun-wake-%lld", (long long)host);
}

static void event_wait(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    (void)context;
    if (atomic_load(word) == seen && own) WaitForSingleObject(own, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
}

static void event_wake(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context, (void)word;
    HANDLE event = NULL;
    AcquireSRWLockExclusive(&lock);
    for (unsigned index = 0; index < OPENED && !event; ++index)
        if (opened[index].event && opened[index].host == host) event = opened[index].event;
    if (!event) {
        wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
        event_name(host, name);
        event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        if (event) {
            unsigned index = next_slot++ % OPENED;
            if (opened[index].event) CloseHandle(opened[index].event);
            opened[index].host = host;
            opened[index].event = event;
        }
    }
    if (event) SetEvent(event);
    ReleaseSRWLockExclusive(&lock);
}

typedef struct {
    void (*run)(void *);
    void *argument;
} Start;

static DWORD WINAPI thread_main(void *argument) {
    Start start = *(Start *)argument;
    free(argument);
    start.run(start.argument);
    return 0;
}

// The event exists before the relay's doorbell can be rung: kernel_wake_arm starts the relay
// before it sets its first bit.
static int start_thread(void *context, void (*run)(void *), void *argument) {
    (void)context;
    if (!own) {
        wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
        event_name(GetCurrentProcessId(), name);
        if (!(own = CreateEventW(NULL, FALSE, FALSE, name))) return -12;
    }
    Start *start = malloc(sizeof(*start));
    if (!start) return -12;
    *start = (Start){run, argument};
    HANDLE thread = CreateThread(NULL, 64 * 1024, thread_main, start, 0, NULL);
    if (!thread) {
        free(start);
        return -11;
    }
    CloseHandle(thread);
    return 0;
}

static const KernelWakeHost host = {.wait = event_wait, .wake = event_wake, .thread = start_thread};

const KernelWakeHost *kernel_wake_host(void) { return &host; }
