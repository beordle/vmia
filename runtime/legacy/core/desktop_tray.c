#include "desktop_tray.h"

#include <string.h>

_Static_assert(sizeof(VmiaTrayHeader) == 12 && sizeof(VmiaTrayAction) == 12, "tray frame fields");
_Static_assert(sizeof(VmiaTrayItem) == 16088 && sizeof(VmiaTrayMenuRow) == 140, "tray snapshot fields");

static VmiaTrayItem *find_item(VmiaTray *tray, uint32_t id) {
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i)
        if (tray->items[i].id == id) return &tray->items[i];
    return NULL;
}

const VmiaTrayItem *vmia_tray_find(const VmiaTray *tray, uint32_t id) {
    if (id)
        for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i)
            if (tray->items[i].id == id) return &tray->items[i];
    return NULL;
}

int vmia_tray_update(VmiaTray *tray, const VmiaTrayItem *item) {
    if (!item->id || !item->revision || item->menu_count > VMIA_TRAY_MENU_ROWS ||
        item->width > VMIA_TRAY_ICON_EDGE || item->height > VMIA_TRAY_ICON_EDGE ||
        (!item->width != !item->height) || !memchr(item->title, 0, sizeof(item->title))) return 0;
    for (size_t i = 0; i < item->menu_count; ++i) {
        const VmiaTrayMenuRow *row = &item->menu[i];
        if (row->parent < -1 || row->parent >= (int32_t)i ||
            (row->parent >= 0 && !(item->menu[row->parent].flags & VMIA_TRAY_MENU_SUBMENU)) ||
            !memchr(row->label, 0, sizeof(row->label))) return 0;
    }
    VmiaTrayItem *slot = find_item(tray, item->id);
    if (!slot) slot = find_item(tray, 0);
    if (!slot) return 0;
    *slot = *item;
    return 1;
}

int vmia_tray_remove(VmiaTray *tray, uint32_t id) {
    VmiaTrayItem *item = id ? find_item(tray, id) : NULL;
    if (!item) return 0;
    item->id = 0;
    return 1;
}

int vmia_tray_action(const VmiaTray *tray, VmiaTrayOpcode opcode, VmiaTrayAction action) {
    const VmiaTrayItem *item = vmia_tray_find(tray, action.id);
    if (!item || item->revision != action.revision) return 0;
    if (opcode == VMIA_TRAY_ACTIVATE) return !(item->flags & VMIA_TRAY_MENU_ONLY);
    if (opcode == VMIA_TRAY_MENU_OPEN) return action.menu_id == 0;
    if (opcode != VMIA_TRAY_MENU_CLICK) return 0;
    for (size_t i = 0; i < item->menu_count; ++i) {
        const VmiaTrayMenuRow *row = &item->menu[i];
        if (row->id == action.menu_id)
            return !(row->flags & (VMIA_TRAY_MENU_DISABLED | VMIA_TRAY_MENU_SEPARATOR | VMIA_TRAY_MENU_SUBMENU));
    }
    return 0;
}
