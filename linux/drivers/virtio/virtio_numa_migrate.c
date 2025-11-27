#define pr_fmt(fmt) "virtio_numa_migrate: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/memory_hotplug.h>
#include <linux/numa.h>

/* NUMA migration notification structure - should match QEMU definition */
struct virtio_numa_notify {
    __u64 gpa_start;        /* Starting GPA of migrated range */
    __u64 size;             /* Size of the migrated range */
    __s32 target_node;      /* Target NUMA node */
    __s32 status;           /* Migration status */
};

/* Driver state */
struct virtio_numa_migrate {
    struct virtio_device *vdev;
    struct virtqueue *notify_vq;
    struct virtio_numa_notify *notify_buffer;
    struct work_struct notify_work;
    struct mutex notify_lock;
};

/* Status code strings */
static const char *status_str[] = {
    "idle",
    "in-progress",
    "complete",
    "failed"
};

static void virtio_numa_migrate_notify_work(struct work_struct *work)
{
    struct virtio_numa_migrate *nm = container_of(work, 
                                    struct virtio_numa_migrate, 
                                    notify_work);
    struct virtio_numa_notify *notify = nm->notify_buffer;
    struct scatterlist sg;
    
    mutex_lock(&nm->notify_lock);
    
    /* Process the notification from QEMU */
    pr_info("NUMA migration: GPA range 0x%llx - 0x%llx migrated to node %d (status: %s)\n",
            notify->gpa_start, 
            notify->gpa_start + notify->size - 1,
            notify->target_node,
            status_str[notify->status]);

    migrate_zone_range(notify->target_node, notify->gpa_start >> PAGE_SHIFT, notify->size >> PAGE_SHIFT);
    
    /* Re-add the buffer to the virtqueue for the next notification */
    sg_init_one(&sg, nm->notify_buffer, sizeof(struct virtio_numa_notify));
    
    if (virtqueue_add_inbuf(nm->notify_vq, &sg, 1, nm, GFP_ATOMIC)) {
        pr_err("Failed to add buffer to virtqueue\n");
    } else {
        virtqueue_kick(nm->notify_vq);
    }
    
    mutex_unlock(&nm->notify_lock);
}

static void virtio_numa_migrate_callback(struct virtqueue *vq)
{
    struct virtio_numa_migrate *nm = vq->vdev->priv;
    unsigned int len;
    
    /* Just schedule work to process notification later */
    virtqueue_get_buf(vq, &len);
    schedule_work(&nm->notify_work);
}

static int init_notify_buffer(struct virtio_numa_migrate *nm)
{
    struct scatterlist sg;
    int err;
    
    /* Allocate notification buffer */
    nm->notify_buffer = kzalloc(sizeof(struct virtio_numa_notify), GFP_KERNEL);
    if (!nm->notify_buffer)
        return -ENOMEM;
    
    /* Add notification buffer to the virtqueue */
    sg_init_one(&sg, nm->notify_buffer, sizeof(struct virtio_numa_notify));
    
    /* Use the proper virtqueue_add_inbuf API for modern kernels */
    err = virtqueue_add_inbuf(nm->notify_vq, &sg, 1, nm, GFP_KERNEL);
    if (!err)
        virtqueue_kick(nm->notify_vq);
    
    return err;
}

static int virtio_numa_migrate_probe(struct virtio_device *vdev)
{
    struct virtio_numa_migrate *nm;
    int err;

    pr_info("probing device %s\n", dev_name(&vdev->dev));
    
    /* Allocate driver state */
    nm = kzalloc(sizeof(*nm), GFP_KERNEL);
    if (!nm)
        return -ENOMEM;
    
    nm->vdev = vdev;
    vdev->priv = nm;
    
    /* Initialize mutex and work */
    mutex_init(&nm->notify_lock);
    INIT_WORK(&nm->notify_work, virtio_numa_migrate_notify_work);
    
    /* Find virtqueues */
    nm->notify_vq = virtio_find_single_vq(vdev, &virtio_numa_migrate_callback, "notify");
    if (IS_ERR(nm->notify_vq)) {
        pr_err("failed to find virtqueue\n");
        goto fail_find_vqs;
    }

    err = init_notify_buffer(nm);
    if (err) {
        pr_err("failed to initialize notification buffer\n");
        goto fail_init_buffer;
    }
    
    /* Set device live */
    virtio_device_ready(vdev);
    
    pr_info("virtio-numa-migrate device initialized\n");
    return 0;

fail_init_buffer:
    vdev->config->del_vqs(vdev);
fail_find_vqs:
    kfree(nm);
    return err;
}

static void virtio_numa_migrate_remove(struct virtio_device *vdev)
{
    struct virtio_numa_migrate *nm = vdev->priv;
    
    /* Stop the device */
    vdev->config->reset(vdev);
    
    /* Cancel any pending work */
    cancel_work_sync(&nm->notify_work);
    
    /* Free resources */
    vdev->config->del_vqs(vdev);
    kfree(nm->notify_buffer);
    kfree(nm);
    
    pr_info("virtio-numa-migrate device removed\n");
}

static void virtio_numa_migrate_config_changed(struct virtio_device *vdev)
{
    /* none */
}

static const unsigned int features[] = {
	/* none */
};

static struct virtio_device_id id_table[] = {
    { VIRTIO_ID_NUMA_MIGRATE, VIRTIO_DEV_ANY_ID },
    { 0 },
};

static struct virtio_driver virtio_numa_migrate_driver = {
    .driver.name = KBUILD_MODNAME,
	.feature_table       = features,
	.feature_table_size  = ARRAY_SIZE(features),
    .id_table = id_table,
    .probe = virtio_numa_migrate_probe,
    .remove = virtio_numa_migrate_remove,
    .config_changed = virtio_numa_migrate_config_changed,
};

module_virtio_driver(virtio_numa_migrate_driver);
MODULE_DEVICE_TABLE(virtio, id_table);

MODULE_DESCRIPTION("Virtio NUMA migration notification driver");
MODULE_LICENSE("GPL");
