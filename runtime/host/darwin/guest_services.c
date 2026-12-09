#include "guest_services.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

#include "host/posix/errno_map.h"

// Darwin's signal of each Linux signal below the real-time ones; SIGSTKFLT and SIGPWR have none.
static const int darwin_signals[32] = {
    0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV,
    SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG,
    SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS,
};

int darwin_linux_to_darwin_sig(int lsig) {
    return lsig > 0 && lsig < 32 ? darwin_signals[lsig] : 0;
}

int darwin_darwin_to_linux_sig(int dsig) {
    for (int lsig = 1; dsig > 0 && lsig < 32; ++lsig)
        if (darwin_signals[lsig] == dsig) return lsig;
    return 0; // SIGEMT and SIGINFO
}
