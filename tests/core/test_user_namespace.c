#include "check.h"
#include "core/linux_errno.h"
#include "core/instance/process_table.h"
#include "core/instance/user_namespace.h"

#include <stdlib.h>

static KernelIdMap singleton(uint32_t inside, uint32_t parent) {
    return (KernelIdMap){.count = 1, .extents = {{inside, parent, 1}}};
}

static void unprivileged_maps(void) {
    KernelUserNamespaces *store = calloc(1, sizeof(*store));
    if (!store) abort();
    KernelCredentials parent = kernel_cred_make(1000, 1001), child, grandchild;
    parent.no_new_privs = 1;
    CHECK_EQ(kernel_userns_create(store, &parent, &child), 0);
    KernelUserNamespaceId id = child.user_namespace;
    CHECK(id != 0);
    CHECK_EQ(child.euid, parent.euid);
    CHECK_EQ(child.egid, parent.egid);
    CHECK_EQ(child.no_new_privs, 1);
    CHECK(!kernel_cred_capable(&child, KERNEL_CAP_SYS_ADMIN));
    CHECK(!kernel_userns_capable(store, &child, 0, KERNEL_CAP_SYS_ADMIN));
    CHECK(kernel_userns_capable(store, &child, id, KERNEL_CAP_SYS_ADMIN));
    CHECK(kernel_userns_capable(store, &parent, id, KERNEL_CAP_SYS_ADMIN));
    CHECK_EQ(kernel_cred_permission(&child, 0100600, 0, 0, KERNEL_MAY_READ), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_permission(&child, 0100600, 1000, 1001, KERNEL_MAY_READ), 0);
    CHECK_EQ(kernel_cred_may_signal(&child, 0, 0, 15, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_userns_from_canonical(store, id, KERNEL_UID_MAP, child.euid), UINT32_MAX);
    CHECK_EQ(kernel_userns_to_canonical(store, id, KERNEL_UID_MAP, 0), UINT32_MAX);
    CHECK_EQ(kernel_userns_create(store, &child, &grandchild), -LINUX_EPERM);

    KernelIdMap map = singleton(0, 0);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &child, &child, &map), -LINUX_EPERM);
    map = singleton(0, parent.euid);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &child, &child, &map), 0);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &child, &child, &map), -LINUX_EPERM);
    CHECK_EQ(kernel_userns_to_canonical(store, id, KERNEL_UID_MAP, 0), parent.euid);
    CHECK_EQ(kernel_userns_from_canonical(store, id, KERNEL_UID_MAP, child.euid), 0);
    CHECK_EQ(kernel_userns_from_canonical(store, id, KERNEL_UID_MAP, 0), UINT32_MAX);

    map = singleton(0, parent.egid);
    CHECK(!kernel_userns_may_setgroups(store, id));
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_GID_MAP, &child, &child, &map), -LINUX_EPERM);
    CHECK_EQ(kernel_userns_setgroups(store, id, 0), 0);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_GID_MAP, &child, &child, &map), 0);
    CHECK_EQ(kernel_userns_setgroups(store, id, 1), -LINUX_EPERM);
    CHECK(!kernel_userns_may_setgroups(store, id));

    int changed = 0;
    const uint64_t drop_chown[6] = {24, KERNEL_CAP_CHOWN};
    CHECK_EQ(kernel_cred_prctl(&child, 24, drop_chown, &changed), 0);
    CHECK(changed && !(child.cap_bounding & KERNEL_CAP_BIT(KERNEL_CAP_CHOWN)));
    CHECK_EQ(kernel_cred_capset(&child, 0, 0, 0), 0);
    CHECK(!kernel_userns_capable(store, &child, id, KERNEL_CAP_SYS_ADMIN));
    CHECK_EQ(kernel_userns_create(store, &child, &grandchild), 0);
    KernelUserNamespaceId nested = grandchild.user_namespace;
    CHECK(!kernel_userns_find(store, nested)->setgroups_allowed);
    CHECK(kernel_userns_capable(store, &child, nested, KERNEL_CAP_SYS_ADMIN));
    CHECK(!kernel_userns_capable(store, &grandchild, id, KERNEL_CAP_SYS_ADMIN));
    CHECK(!kernel_userns_capable(store, &grandchild, 0, KERNEL_CAP_SYS_ADMIN));
    map = singleton(7, 0);
    CHECK_EQ(kernel_userns_write_map(store, nested, KERNEL_UID_MAP, &grandchild, &grandchild, &map), -LINUX_EPERM);
    CHECK_EQ(kernel_userns_write_map(store, nested, KERNEL_GID_MAP, &grandchild, &grandchild, &map), 0);
    CHECK_EQ(kernel_userns_to_canonical(store, nested, KERNEL_GID_MAP, 7), parent.egid);
    CHECK_EQ(kernel_userns_from_canonical(store, nested, KERNEL_GID_MAP, parent.egid), 7);
    kernel_userns_release(store, id);
    CHECK(kernel_userns_find(store, id) != NULL); // the child still pins its parent
    kernel_userns_release(store, nested);
    CHECK(kernel_userns_find(store, id) == NULL && kernel_userns_find(store, nested) == NULL);
    CHECK_EQ(kernel_userns_create(store, &parent, &child), 0);
    CHECK(child.user_namespace > nested);
    free(store);
}

static void ranges_and_delegation(void) {
    KernelUserNamespaces *store = calloc(1, sizeof(*store));
    if (!store) abort();
    KernelCredentials root = kernel_cred_make(0, 0), child, nested;
    KernelCredentials user = kernel_cred_make(1000, 1001);
    CHECK_EQ(kernel_userns_create(store, &root, &child), 0);
    KernelUserNamespaceId id = child.user_namespace;
    KernelIdMap map = {.count = 2, .extents = {{0, 0, 4}, {3, 1000, 1}}};
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &root, &root, &map), -LINUX_EINVAL);
    map.extents[1] = (KernelIdExtent){4, 3, 1};
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &root, &root, &map), -LINUX_EINVAL);
    map.extents[1] = (KernelIdExtent){UINT32_MAX - 1, 1000, 2};
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &root, &root, &map), -LINUX_EINVAL);
    map.extents[1] = (KernelIdExtent){4, 1000, 10};
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &root, &user, &map), -LINUX_EPERM);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &user, &root, &map), -LINUX_EPERM);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_UID_MAP, &root, &root, &map), 0);
    CHECK_EQ(kernel_userns_write_map(store, id, KERNEL_GID_MAP, &root, &root, &map), 0);
    CHECK(kernel_userns_may_setgroups(store, id));
    CHECK_EQ(kernel_userns_setgroups(store, id, 0), -LINUX_EPERM);
    CHECK(!kernel_userns_capable(store, &child, 0, KERNEL_CAP_SETUID));
    CHECK_EQ(kernel_userns_create(store, &child, &nested), 0);
    map = (KernelIdMap){.count = 1, .extents = {{20, 3, 2}}};
    CHECK_EQ(kernel_userns_write_map(store, nested.user_namespace, KERNEL_UID_MAP, &child, &child, &map), -LINUX_EPERM);
    map.extents[0] = (KernelIdExtent){20, 5, 2};
    CHECK_EQ(kernel_userns_write_map(store, nested.user_namespace, KERNEL_UID_MAP, &child, &child, &map), 0);
    CHECK_EQ(kernel_userns_to_canonical(store, nested.user_namespace, KERNEL_UID_MAP, 21), 1002);
    CHECK_EQ(kernel_userns_from_canonical(store, nested.user_namespace, KERNEL_UID_MAP, 1002), 21);
    free(store);
}

static void table_lifetime(void) {
    KernelPidTable *records = calloc(1, sizeof(*records));
    if (!records) abort();
    kernel_ptable_format(records);
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, 17, 0, 0, "root"), 1);
    KernelCredentials creator = kernel_cred_make(1000, 1000), child;
    CHECK_EQ(kernel_ptable_set_cred(&table, 1, &creator), 0);
    CHECK_EQ(kernel_ptable_new_user_namespace(&table, 1, &child), 0);
    KernelUserNamespaceId id = child.user_namespace;
    CHECK_EQ(kernel_userns_find(&records->user_namespaces, id)->references, 1);
    int32_t thread = kernel_ptable_add_thread(&table, 1, 0, 0);
    CHECK(thread > 0);
    CHECK_EQ(kernel_ptable_new_user_namespace(&table, 1, &child), -LINUX_EINVAL);
    CHECK_EQ(child.user_namespace, id);
    CHECK_EQ(kernel_ptable_add_process(&table, 4, 1, 17, 0, 0, "child"), 4);
    CHECK_EQ(kernel_userns_find(&records->user_namespaces, id)->references, 3);
    CHECK_EQ(kernel_ptable_exec(&table, 1, thread, "exec"), 1);
    CHECK_EQ(kernel_userns_find(&records->user_namespaces, id)->references, 2);
    kernel_ptable_discard(&table, 4);
    kernel_ptable_discard(&table, 1);
    CHECK(kernel_userns_find(&records->user_namespaces, id) == NULL);
    free(records);
}

int main(void) {
    unprivileged_maps();
    ranges_and_delegation();
    table_lifetime();
    return check_result();
}
