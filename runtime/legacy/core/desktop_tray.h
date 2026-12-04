#ifndef VMIA_DESKTOP_TRAY_H
#define VMIA_DESKTOP_TRAY_H

#include <stddef.h>
#include <stdint.h>

// Local stream shared by the guest session service and the desktop frontend.
// Both peers use little-endian Linux/desktop ABIs and the same protocol version.
enum {
    VMIA_TRAY_MAGIC = 0x31525456,
    VMIA_TRAY_ITEMS = 16,
    VMIA_TRAY_MENU_ROWS = 48,
    VMIA_TRAY_ICON_EDGE = 48,
    VMIA_TRAY_TEXT = 128,
};

typedef enum {
    VMIA_TRAY_UPDATE = 1,
    VMIA_TRAY_REMOVE,
    VMIA_TRAY_ACTIVATE,
    VMIA_TRAY_MENU_OPEN,
    VMIA_TRAY_MENU_CLICK,
} VmiaTrayOpcode;

enum {
    VMIA_TRAY_MENU_DISABLED = 1u << 0,
    VMIA_TRAY_MENU_SEPARATOR = 1u << 1,
    VMIA_TRAY_MENU_CHECKED = 1u << 2,
    VMIA_TRAY_MENU_SUBMENU = 1u << 3,
    VMIA_TRAY_MENU_ONLY = 1u << 0,
};

typedef struct {
    uint32_t magic, opcode, size;
} VmiaTrayHeader;

typedef struct {
    int32_t id, parent; // -1 for a top-level row, otherwise a preceding row index.
    uint32_t flags;
    char label[VMIA_TRAY_TEXT];
} VmiaTrayMenuRow;

typedef struct {
    uint32_t id, revision, flags, width, height, menu_count;
    char title[VMIA_TRAY_TEXT];
    VmiaTrayMenuRow menu[VMIA_TRAY_MENU_ROWS];
    uint8_t rgba[VMIA_TRAY_ICON_EDGE * VMIA_TRAY_ICON_EDGE * 4];
} VmiaTrayItem;

typedef struct {
    uint32_t id, revision;
    int32_t menu_id;
} VmiaTrayAction;

typedef struct {
    VmiaTrayItem items[VMIA_TRAY_ITEMS];
} VmiaTray;

int vmia_tray_update(VmiaTray *tray, const VmiaTrayItem *item);
int vmia_tray_remove(VmiaTray *tray, uint32_t id);
const VmiaTrayItem *vmia_tray_find(const VmiaTray *tray, uint32_t id);
int vmia_tray_action(const VmiaTray *tray, VmiaTrayOpcode opcode, VmiaTrayAction action);

#endif
