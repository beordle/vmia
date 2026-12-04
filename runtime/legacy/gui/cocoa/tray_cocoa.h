#ifndef VMIA_TRAY_COCOA_H
#define VMIA_TRAY_COCOA_H

// Main thread only. The socket lives in the instance's private runtime directory.
void *cocoa_tray_start(const char *path);
void cocoa_tray_stop(void *handle);

#endif
