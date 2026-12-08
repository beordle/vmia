#ifndef ELF_RUNTIME_WINDOWS_WIN_HAL_H
#define ELF_RUNTIME_WINDOWS_WIN_HAL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../../core/guest.h"
#include "core/event/waiter.h"

struct KernelProcess;
void windows_record_exit_usage(struct KernelProcess *process);

#endif
