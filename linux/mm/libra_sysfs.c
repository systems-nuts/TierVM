#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/init.h>
#include <linux/string.h>
#include <linux/module.h>

#include "internal.h"

static struct kobject *numa_migrate_kobj;

struct numa_migrate_attr {
    struct attribute attr;
    ssize_t (*show)(struct kobject *kobj, struct attribute *attr, char *buf);
    ssize_t (*store)(struct kobject *kobj, struct attribute *attr,
                     const char *buf, size_t count);
};

static ssize_t migrate_store(struct kobject *kobj, struct attribute *attr,
                           const char *buf, size_t count)
{
    unsigned long start_pfn, nr_pages;
    int old_nid, new_nid;
    int ret;

    pr_info("migrate_store: %s\n", buf);

    ret = sscanf(buf, "%d %d %lu %lu", &old_nid, &new_nid, &start_pfn, &nr_pages);
    if (ret != 4)
        return -EINVAL;

    if (old_nid >= MAX_NUMNODES || new_nid >= MAX_NUMNODES)
        return -EINVAL;

    ret = migrate_zone_range(new_nid, start_pfn, nr_pages);
    if (ret)
        return ret;

    return count;
}

static ssize_t status_show(struct kobject *kobj, struct attribute *attr,
                          char *buf)
{
    return sprintf(buf, "NUMA Zone Migration Status:\n"
                       "Format: <old_nid> <new_nid> <start_pfn> <nr_pages>\n");
}

static struct numa_migrate_attr migrate_attr = 
    __ATTR(migrate, 0200, NULL, migrate_store);
static struct numa_migrate_attr status_attr = 
    __ATTR(status, 0444, status_show, NULL);

static struct attribute *numa_migrate_attrs[] = {
    &migrate_attr.attr,
    &status_attr.attr,
    NULL,
};

static const struct sysfs_ops numa_migrate_sysfs_ops = {
    .show = (void *)status_show,
    .store = (void *)migrate_store,
};

static struct attribute_group numa_migrate_attr_group = {
    .attrs = numa_migrate_attrs,
};

static const struct attribute_group *numa_migrate_attr_groups[] = {
    &numa_migrate_attr_group,
    NULL,
};

static struct kobj_type numa_migrate_ktype = {
    .sysfs_ops = &numa_migrate_sysfs_ops,
    .default_groups = numa_migrate_attr_groups,
};

static int __init numa_migrate_sysfs_init(void)
{
    int ret;

    numa_migrate_kobj = kzalloc(sizeof(*numa_migrate_kobj), GFP_KERNEL);
    if (!numa_migrate_kobj)
        return -ENOMEM;

    ret = kobject_init_and_add(numa_migrate_kobj, &numa_migrate_ktype,
                              kernel_kobj, "numa_migrate");
    if (ret) {
        kobject_put(numa_migrate_kobj);
        return ret;
    }

    return 0;
}

static void __exit numa_migrate_sysfs_exit(void)
{
    kobject_put(numa_migrate_kobj);
}

module_init(numa_migrate_sysfs_init);
module_exit(numa_migrate_sysfs_exit);
