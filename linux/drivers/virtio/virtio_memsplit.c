#include <linux/virtio_memsplit.h>

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>
#include <linux/slab.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/ioctl.h>
#include <linux/pagewalk.h>
#include <linux/interrupt.h>
#include <linux/semaphore.h>
#include <linux/ktime.h>

#define VIRTIO_ID_MEMSPLIT 69
#define DEVICE_NAME "virtio_memsplit"
#define CLASS_NAME "memsplit"

#define MEMSPLIT_IOCTL_SEND_GPA            _IOW('x', 1, pid_t)
#define MEMSPLIT_IOCTL_GET_PAGES_PLACEMENT _IO('x', 1)

#define VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY 128
#define VIRTIO_MEMSPLIT_RECEIVE_MIGRATE_GPA_CAPACITY 128

static int major_number;
static struct class*  memsplit_class  = NULL;
static struct device* memsplit_device = NULL;

struct virtio_memsplit 
{
    struct virtio_device *vdev;
    uint64_t flags;

    struct virtqueue *send_gpa_vq;
    struct semaphore virtqueue_send_sem;
    int transfer_complete;

    struct virtqueue *receive_gpa_tier_vq;
    struct semaphore virtqueue_receive_gpa_tier_sem;
    struct workqueue_struct *request_gpa_tiers_wq;
    struct delayed_work request_gpa_tiers_work;

    spinlock_t callback_lock;
    virtio_memsplit_on_gpa_tier_received_callback_t on_gpa_tier_received;
};

struct virtio_memsplit_send_gpa_req
{
    uint64_t timestamp_ns;
    uint64_t pfn[VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY];
};

struct virtio_memsplit_gpa_layout_req
{
    uint64_t gpas[VIRTIO_MEMSPLIT_RECEIVE_MIGRATE_GPA_CAPACITY];
    uint64_t sizes[VIRTIO_MEMSPLIT_RECEIVE_MIGRATE_GPA_CAPACITY];
    int32_t nodes[VIRTIO_MEMSPLIT_RECEIVE_MIGRATE_GPA_CAPACITY];
    uint64_t pages_left_to_send;
};

static struct virtio_device_id id_table[] = 
{
    { VIRTIO_ID_MEMSPLIT, VIRTIO_DEV_ANY_ID },
    { 0 },
};

static int     dev_open(struct inode*, struct file*);
static int     dev_release(struct inode*, struct file*);
static ssize_t dev_read(struct file*, char __user*, size_t, loff_t*);
static ssize_t dev_write(struct file*, const char __user*, size_t, loff_t*);
static long    dev_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
static int     send_gpa_request(struct virtio_memsplit *ms, uint64_t *pfns, uint64_t n_pfns, uint64_t timestamp_ns);

static struct file_operations fops =
{
    .owner   = THIS_MODULE,
    .open    = dev_open,
    .read    = dev_read,
    .write   = dev_write,
    .release = dev_release,
    .unlocked_ioctl = dev_ioctl
};

// A linked-list wrapper for a physical frame number
struct pfn_element {
    unsigned long pfn;
    struct list_head pfn_list;
};

struct page_walk_data {
    unsigned long page_count;
    struct list_head *pagelist;
};

struct driver_data {
    struct virtio_memsplit *ms;
};

static struct driver_data memsplit_data;

static int on_pte_callback(pte_t *pte, unsigned long addr, unsigned long next, struct mm_walk *walk) {
    struct page_walk_data* walk_data = walk->private;
    struct list_head *pagelist = walk_data->pagelist;
    struct pfn_element *pfn_element;

    if (!walk_data) {
        return 0;
    }
    if (!pte_present(*pte)) {
        return 0;
    }

    struct page *page = pte_page(*pte);
    if (unlikely(!page)) {
        return 0;
    }

    pfn_element = kmalloc(sizeof(struct pfn_element), GFP_KERNEL);
    if (unlikely(!pfn_element)) {
        printk(KERN_ALERT "virtio_memsplit: cannot allocate memory\n");
        return 0;
    }

    pfn_element->pfn = page_to_pfn(page);
    INIT_LIST_HEAD(&pfn_element->pfn_list);
    list_add_tail(&pfn_element->pfn_list, pagelist);
    walk_data->page_count++;

    return 0;
}

static struct mm_walk_ops collect_pages_walk_ops = {
    .pte_entry = on_pte_callback
};

static int send_gpa_virtqueue_request(struct list_head *pagelist, uint64_t timestamp_ns) {
    struct pfn_element *pos, *tmp;
    uint64_t buf[VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY];
    int buf_pos = 0;

    if (!memsplit_data.ms) {
        printk(KERN_ALERT "virtio_memsplit: Bad driver state\n");
        return -EFAULT;
    }

    list_for_each_entry_safe(pos, tmp, pagelist, pfn_list) {
        buf[buf_pos++] = pos->pfn;
        if (buf_pos == VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY) {
            if (down_interruptible(&memsplit_data.ms->virtqueue_send_sem)) {
                return -ERESTARTSYS;
            }
            send_gpa_request(memsplit_data.ms, buf, VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY, timestamp_ns);
            buf_pos = 0;
        }
    }

    if (buf_pos > 0) {
        buf[buf_pos] = 0;  // Interpretted as the end of the page list
        send_gpa_request(memsplit_data.ms, buf, VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY, timestamp_ns);
    }

    return 0;
}

static int send_gpa_request(struct virtio_memsplit *ms, uint64_t *pfns, uint64_t n_pfns, uint64_t timestamp_ns) {
    struct virtio_memsplit_send_gpa_req *req;
    struct scatterlist sg_out;
    int ret = 0;

    if (n_pfns > VIRTIO_MEMSPLIT_SEND_GPA_CAPACITY) {
        ret = -EINVAL;
        goto fail;
    }
    
    req = kzalloc(sizeof(*req), GFP_KERNEL);
    if (!req) {
        return -ENOMEM;
    }

    req->timestamp_ns = timestamp_ns;
    memcpy(req->pfn, pfns, n_pfns * sizeof(uint64_t));
    
    sg_init_one(&sg_out, req, sizeof(*req));
    
    ret = virtqueue_add_outbuf(ms->send_gpa_vq, &sg_out, 1, req, GFP_KERNEL);
    if (ret < 0) {
        printk(KERN_WARNING "virtio_memsplit: Failed to add buffers: %pe\n", ERR_PTR(ret));
        goto fail;
    }

    virtqueue_kick(ms->send_gpa_vq);

    return 0;
    
fail:
    if (req)
        kfree(req);
    return ret;
}

static int send_gpa_to_host(pid_t pid) {
    int ret = 0;
    struct mm_struct *mm = NULL;
	struct task_struct *task = NULL;
    struct vm_area_struct *vma = NULL;
    struct page_walk_data walk_data;
    struct pfn_element *pos, *tmp;
    uint64_t timestamp_ns;
    LIST_HEAD(pagelist);

    // Find mm_struct
    rcu_read_lock();
    task = pid ? find_task_by_vpid(pid) : current;
    if (!task) {
        rcu_read_unlock();
        ret = -ESRCH;
        goto out;
    }
    get_task_struct(task);

    mm = get_task_mm(task);
    put_task_struct(task);
    rcu_read_unlock();

    if (!mm) {
        ret = -EFAULT;
        goto out;
    }

    mmap_read_lock(mm);
    timestamp_ns = ktime_get_real_ns();

    vma = find_vma(mm, 0);
    if(unlikely(!vma)) {
        mmap_read_unlock(mm);
        goto out;
    }

    walk_data.page_count = 0;
    walk_data.pagelist = &pagelist;

    walk_page_range(mm, vma->vm_start, mm->task_size, &collect_pages_walk_ops, &walk_data);

    mmap_read_unlock(mm);
    mmput(mm);

    printk(KERN_INFO "virtio_memsplit: Sending %lu PFNs, timestamp = %llu\n", walk_data.page_count, timestamp_ns);
    send_gpa_virtqueue_request(&pagelist, timestamp_ns);

    // Cleanup
    list_for_each_entry_safe(pos, tmp, &pagelist, pfn_list) {
        list_del(&pos->pfn_list);
        kfree(pos);
    }

out:
    return ret;
}

static int request_migrated_gpa(struct virtio_memsplit *ms) {
    struct virtio_memsplit_gpa_layout_req *req;
    struct scatterlist sg_in;
    int ret = 0;

    pr_info("virtio_memsplit: Requesting GPA -> tier mapping\n");
    while (1) {
        if (down_interruptible(&memsplit_data.ms->virtqueue_receive_gpa_tier_sem)) {
            return -ERESTARTSYS;
        }
        if (ms->transfer_complete == 1) {
            up(&ms->virtqueue_receive_gpa_tier_sem);
            break;
        }

        req = kzalloc(sizeof(*req), GFP_KERNEL);
        if (!req) {
            up(&ms->virtqueue_receive_gpa_tier_sem);
            return -ENOMEM;
        }

        sg_init_one(&sg_in, req, sizeof(*req));

        ret = virtqueue_add_inbuf(ms->receive_gpa_tier_vq, &sg_in, 1, req, GFP_KERNEL);
        if (ret < 0) {
            up(&ms->virtqueue_receive_gpa_tier_sem);
            printk(KERN_WARNING "virtio_memsplit: Failed to add buffers: %pe\n", ERR_PTR(ret));
            goto fail;
        }

        virtqueue_kick(ms->receive_gpa_tier_vq);
    }
    pr_info("virtio_memsplit: GPA -> tier mapping received\n");
    ms->transfer_complete = 0;
    return 0;

fail:
    if (req)
        kfree(req);
    return ret;
}

static void virtio_send_gpa_callback(struct virtqueue *vq) {
    unsigned int len;
    struct virtio_memsplit_send_gpa_req *req;
    struct virtio_memsplit *ms = vq->vdev->priv;
    dev_notice(&vq->vdev->dev, "virtio_memsplit send gpa vq callback");

    while ((req = virtqueue_get_buf(vq, &len)) != NULL) {
        kfree(req);
    }
    up(&ms->virtqueue_send_sem);
}

static void virtio_receive_gpa_tier_callback(struct virtqueue *vq) {
    unsigned int len;
    int i = 0;
    struct virtio_memsplit_gpa_layout_req *req;
    struct virtio_memsplit *ms = vq->vdev->priv;
    virtio_memsplit_on_gpa_tier_received_callback_t f;

    spin_lock(&ms->callback_lock);
    f = ms->on_gpa_tier_received;
    spin_unlock(&ms->callback_lock);
    dev_notice(&vq->vdev->dev, "receive migration callback\n");

    while ((req = virtqueue_get_buf(vq, &len)) != NULL) {
        if (req->pages_left_to_send == 0)
            ms->transfer_complete = 1;
        for (i = 0; i < VIRTIO_MEMSPLIT_RECEIVE_MIGRATE_GPA_CAPACITY && req->nodes[i] >= 0; i++) {
            if (f)
                f(req->gpas[i], req->sizes[i], req->nodes[i]);
        }
        kfree(req);
    }
    up(&ms->virtqueue_receive_gpa_tier_sem);
}

static void virtio_memsplit_config_changed(struct virtio_device *vdev)
{
	dev_notice(&vdev->dev, "Virtio memsplit config changed callback");
}

static void virtio_memsplit_request_gpa_tier(struct work_struct *work)
{
    struct delayed_work *dw;
    struct virtio_memsplit *ms;

    dw = container_of(work, struct delayed_work, work);
    ms = container_of(dw, struct virtio_memsplit, request_gpa_tiers_work);

    request_migrated_gpa(ms);

    queue_delayed_work(ms->request_gpa_tiers_wq, &ms->request_gpa_tiers_work, msecs_to_jiffies(1000));
}

static int virtio_memsplit_probe(struct virtio_device *vdev)
{
    struct virtio_memsplit *ms;
    struct virtqueue **vqs;
    struct virtqueue_info *vqs_info;
    int ret;
    int i;
    uint64_t test_pfns[128];
    for (i = 0; i < 128; i++) {
        test_pfns[i] = i + 1;
    }

    printk(KERN_INFO "virtio_memsplit probe called\n");
    
    ms = kzalloc(sizeof(*ms), GFP_KERNEL);
    if (!ms)
        return -ENOMEM;

    ms->vdev = vdev;
    vdev->priv = ms;
    sema_init(&ms->virtqueue_send_sem, 1);
    sema_init(&ms->virtqueue_receive_gpa_tier_sem, 1);
    ms->transfer_complete = 0;

    vqs_info = kcalloc(2, sizeof(*vqs_info), GFP_KERNEL);
	vqs = kmalloc_array(2, sizeof(*vqs), GFP_KERNEL);
	if (!vqs_info || !vqs) {
		ret = -ENOMEM;
		goto free_ms;
	}

    vqs_info[0].name = "send_gpa_vq";
    vqs_info[0].callback = virtio_send_gpa_callback;
    vqs_info[1].name = "receive_gpa_tier_vq";
    vqs_info[1].callback = virtio_receive_gpa_tier_callback;

    ret = virtio_find_vqs(vdev, 2, vqs, vqs_info, NULL);
    if (ret) {
        kfree(vqs_info);
        kfree(vqs);
        goto free_ms;
    }

    ms->send_gpa_vq = vqs[0];
    ms->receive_gpa_tier_vq = vqs[1];

    spin_lock_init(&ms->callback_lock);

    ms->request_gpa_tiers_wq = create_workqueue("request_gpa_tiers_wq");
    if (!ms->request_gpa_tiers_wq) {
        kfree(vqs_info);
        kfree(vqs);
        ret = -ENOMEM;
        goto free_ms;
    }

    INIT_DELAYED_WORK(&ms->request_gpa_tiers_work, virtio_memsplit_request_gpa_tier);
    queue_delayed_work(ms->request_gpa_tiers_wq, &ms->request_gpa_tiers_work, msecs_to_jiffies(1000));

    memsplit_data.ms = ms;

    send_gpa_request(ms, test_pfns, 128, 0);

    dev_info(&vdev->dev, "virtio_memsplit device probed\n");
    return 0;

free_ms:
    dev_err(&vdev->dev, "virtio_memsplit probe failed");
    kfree(ms);
    return ret;
}

static void virtio_memsplit_remove(struct virtio_device *vdev)
{
    struct virtio_memsplit *ms = vdev->priv;

    // Free resources
    virtio_reset_device(vdev);
    kfree(ms);
    dev_info(&vdev->dev, "Virtio MemSplit device removed\n");
}

void register_on_gpa_tier_received(virtio_memsplit_on_gpa_tier_received_callback_t f)
{
    if (!memsplit_data.ms) return;
    spin_lock(&memsplit_data.ms->callback_lock);
    memsplit_data.ms->on_gpa_tier_received = f;
    spin_unlock(&memsplit_data.ms->callback_lock);
}

void unregister_on_gpa_tier_received(void)
{
    if (!memsplit_data.ms) return;
    spin_lock(&memsplit_data.ms->callback_lock);
    memsplit_data.ms->on_gpa_tier_received = NULL;
    spin_unlock(&memsplit_data.ms->callback_lock);
}

static struct virtio_driver virtio_memsplit_driver = {
    .feature_table      = NULL,  // Add features if you have any
    .feature_table_size = 0,
    .driver.name        = KBUILD_MODNAME,
    .driver.owner       = THIS_MODULE,
    .id_table           = id_table,
    .probe              = virtio_memsplit_probe,
    .remove             = virtio_memsplit_remove,
    .config_changed     = virtio_memsplit_config_changed,
};

static int     dev_open(struct inode*, struct file*) {
    return 0;
}

static int     dev_release(struct inode*, struct file*) {
    return 0;
}

static ssize_t dev_read(struct file*, char __user*, size_t, loff_t*) {
    return -EPERM;
}

static ssize_t dev_write(struct file* file, const char __user* buffer, size_t length, loff_t* offset) {
    return -EPERM;
}

static long dev_ioctl(struct file *file, unsigned int cmd, unsigned long arg) {
    pid_t pid;

    switch (cmd)
    {
        case MEMSPLIT_IOCTL_SEND_GPA: {
            pid = (pid_t)arg;
            printk(KERN_INFO "virtio_memsplit: Received pid = %u\n", pid);
            if (send_gpa_to_host(pid) < 0) {
                return -EINVAL;
            }
            break;
        }

        case MEMSPLIT_IOCTL_GET_PAGES_PLACEMENT:
            request_migrated_gpa(memsplit_data.ms);
            break;
        
        default:
            printk(KERN_ALERT "virtio_memsplit: Invalid ioctl cmd: %d\n", cmd);
            return -ENOTTY;
    }
    return 0;
}

static int __init virtio_memsplit_init(void)
{
    int ret;

    pr_info("virtio_memsplit: %d\n", MEMSPLIT_IOCTL_GET_PAGES_PLACEMENT);

    ret = register_virtio_driver(&virtio_memsplit_driver);
    if (ret) {
        printk(KERN_ALERT "virtio_memsplit: Failed to register virtio device\n");
        goto err;
    }

    major_number = register_chrdev(0, DEVICE_NAME, &fops);
    if (major_number < 0){
        printk(KERN_ALERT "virtio_memsplit: Failed to register a major number\n");
        ret = major_number;
        goto err;
    }

    memsplit_class = class_create(CLASS_NAME);
    if (IS_ERR(memsplit_class)){
        printk(KERN_ALERT "virtio_memsplit: Failed to register device class\n");
        ret = PTR_ERR(memsplit_class);
        goto err;
    }

    memsplit_device = device_create(memsplit_class, NULL, MKDEV(major_number, 0), NULL, DEVICE_NAME);
    if (IS_ERR(memsplit_device)){
        printk(KERN_ALERT "virtio_memsplit: Failed to create the device\n");
        ret = PTR_ERR(memsplit_device);
        goto err;
    }

out:
    return ret;

err:
    unregister_virtio_driver(&virtio_memsplit_driver);
    unregister_chrdev(major_number, DEVICE_NAME);
    if (memsplit_class != NULL)
        class_destroy(memsplit_class);
    goto out;
}

static void __exit virtio_memsplit_exit(void)
{
    unregister_virtio_driver(&virtio_memsplit_driver);
}

module_init(virtio_memsplit_init);
module_exit(virtio_memsplit_exit);

MODULE_DEVICE_TABLE(virtio, id_table);
MODULE_DESCRIPTION("Virtio memsplit driver");
MODULE_LICENSE("GPL");
