#ifndef VMIA_DARWIN_DISPLAY_H
#define VMIA_DARWIN_DISPLAY_H

// Opens the host Cocoa display window attached to a booted Darwin instance's control socket,
// presenting frames and forwarding pointer, scroll, keyboard, clipboard, and resize events.
int darwin_display_viewer(const char *control_path, const char *dump_png);

#endif
