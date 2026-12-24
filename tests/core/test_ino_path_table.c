// The table from a file's number to its last path (core/fs/ino_path_table.h), past its largest size.
#include "check.h"
#include "core/fs/ino_path_table.h"

#include <stdio.h>

static int holds(KernelInoPathTable *table, uint64_t number, const char *want) {
    char path[64];
    int64_t got = kernel_ino_path_table_get(table, number, path, sizeof(path));
    return got == (int64_t)strlen(want) + 1 && !strcmp(path, want);
}

int main(void) {
    KernelInoPathTable table;
    char path[64];
    kernel_ino_path_table_init(&table);
    CHECK_EQ(kernel_ino_path_table_get(&table, 7, path, sizeof(path)), 0);
    kernel_ino_path_table_put(&table, 7, "relative");
    kernel_ino_path_table_put(&table, 0, "/zero");
    CHECK_EQ(kernel_ino_path_table_get(&table, 7, path, sizeof(path)), 0);
    kernel_ino_path_table_put(&table, 7, "/first");
    kernel_ino_path_table_put(&table, 7, "/second");
    CHECK(holds(&table, 7, "/second"));
    CHECK_EQ(kernel_ino_path_table_get(&table, 7, path, 7), -1);
    CHECK_EQ(kernel_ino_path_table_get(&table, 7, path, 8), 8);
    CHECK_EQ(table.count, 1u);

    // Many more than it holds: what was put last is always found, and nothing under another's number.
    enum { NUMBERS = 3 * KERNEL_INO_PATH_MAX_CAP };
    unsigned missing = 0, wrong = 0, found = 0;
    for (uint64_t n = 1; n <= NUMBERS; ++n) {
        snprintf(path, sizeof(path), "/file/%llu", (unsigned long long)n);
        kernel_ino_path_table_put(&table, n * 4096u, path);
        missing += !holds(&table, n * 4096u, path);
    }
    CHECK_EQ(missing, 0u);
    CHECK_EQ(table.capacity, (size_t)KERNEL_INO_PATH_MAX_CAP);
    for (uint64_t n = 1; n <= NUMBERS; ++n) {
        char want[64];
        if (kernel_ino_path_table_get(&table, n * 4096u, path, sizeof(path)) <= 0) continue;
        snprintf(want, sizeof(want), "/file/%llu", (unsigned long long)n);
        ++found;
        wrong += strcmp(path, want) != 0;
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ((size_t)found, table.count - (holds(&table, 7, "/second") ? 1u : 0u)); // each entry can be found
    CHECK(table.count * 10 <= table.capacity * 7);
    kernel_ino_path_table_destroy(&table);
    return check_result();
}
