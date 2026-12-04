/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/desktop_tray.c -o /tmp/desktop-tray */
#include "../../runtime/legacy/core/desktop_tray.c"

#include <assert.h>

int main(void) {
    VmiaTray tray = {0}, other = {0};
    VmiaTrayItem item = {.id = 7, .revision = 1, .title = "Tray", .menu_count = 3,
        .menu = {
            {.id = 0, .parent = -1, .flags = VMIA_TRAY_MENU_SUBMENU},
            {.id = 10, .parent = 0, .label = "Change"},
            {.id = 11, .parent = -1, .flags = VMIA_TRAY_MENU_DISABLED, .label = "Disabled"},
        }};
    assert(vmia_tray_update(&tray, &item));
    assert(!vmia_tray_find(&other, 7));
    assert(vmia_tray_action(&tray, VMIA_TRAY_ACTIVATE, (VmiaTrayAction){7, 1, 0}));
    assert(vmia_tray_action(&tray, VMIA_TRAY_MENU_CLICK, (VmiaTrayAction){7, 1, 10}));
    assert(!vmia_tray_action(&tray, VMIA_TRAY_MENU_CLICK, (VmiaTrayAction){7, 1, 11}));
    item.menu[1].parent = 2;
    assert(!vmia_tray_update(&tray, &item));
    item.menu[1].parent = 0;
    item.revision = 2;
    item.flags = VMIA_TRAY_MENU_ONLY;
    assert(vmia_tray_update(&tray, &item));
    assert(!vmia_tray_action(&tray, VMIA_TRAY_MENU_CLICK, (VmiaTrayAction){7, 1, 10}));
    assert(!vmia_tray_action(&tray, VMIA_TRAY_ACTIVATE, (VmiaTrayAction){7, 2, 0}));
    assert(vmia_tray_action(&tray, VMIA_TRAY_MENU_OPEN, (VmiaTrayAction){7, 2, 0}));
    assert(vmia_tray_remove(&tray, 7));
    assert(!vmia_tray_action(&tray, VMIA_TRAY_MENU_CLICK, (VmiaTrayAction){7, 2, 10}));
    return 0;
}
