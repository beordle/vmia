#ifndef VMIA_DARWIN_GUEST_SERVICES_H
#define VMIA_DARWIN_GUEST_SERVICES_H

#include "core/guest.h"

int darwin_linux_to_darwin_sig(int signal);
int darwin_darwin_to_linux_sig(int signal);

#endif
