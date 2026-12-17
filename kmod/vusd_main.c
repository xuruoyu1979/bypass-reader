// SPDX-License-Identifier: GPL-2.0
/*
 * vusd - Virtual USB SD card device (milestone 0.1)
 *
 * /dev/vusd is the control channel; /dev/vusd0 ../dev/vusd7 are the block
 * devices.  The userspace daemon (vusdd) fetches pending block requests,
 * performs the card I/O, then completes them.
 *
 * Flow (queue_rq must not sleep):
 *   block layer -> vusd_queue_rq      -> request queued with a bounce buffer
 *   daemon      -> VUSD_IOC_FETCH     -> pops one, gets (op, sector, buf)
 *   daemon                            -> card I/O into/out of the buffer
 *   daemon      -> VUSD_IOC_COMPLETE  -> kernel ends the block request
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/wait.h>
#include <linux/idr.h>
#include <linux/mm.h>
#include <linux/highmem.h>

#include "uapi/vusd_uapi.h"

#define VUSD_NAME    "vusd"
#define DRV_VERSION  "0.1.0"

static int max_disks = VUSD_MAX_DISKS;
module_param(max_disks, int, 0444);
MODULE_PARM_DESC(max_disks, "Maximum number of card slots (1..8)");

struct vusd_req {
    struct list_head node;
    u32 cookie;
    u32 slot;
    u32 op;
    u64 sector;
    u32 nr_sectors;
    void *data;                 /* bounce buffer */
    struct request *req;        /* block request being served */
};

struct vusd_slot {
    u32 index;
    bool present;
    bool readonly;
    sector_t capacity;          /* 512-byte sectors */
    struct gendisk *disk;
    struct blk_mq_tag_set tag_set;
    atomic_t openers;
    bool unregistering;
};

struct vusd_dev {
    struct miscdevice misc;
    struct mutex lock;
    struct vusd_slot slots[VUSD_MAX_DISKS];
    struct list_head pending;
    struct idr inflight;
    wait_queue_head_t wq;
    atomic_t next_cookie;
};

static struct vusd_dev *vusd;

static int copy_bio_to_buf(struct request *req, void *buf, size_t bytes)
{
    struct bio_vec bv;
    struct req_iterator iter;
    size_t off = 0;

    /*
     * Never leave the rq_for_each_bvec() loop with 'break': that skips the
     * iterator advance done by bio_advance_iter_single(), leaving
     * req->bio->bi_iter.bi_size non-zero.  blk_mq_end_request() then thinks
     * bytes are left and the bio is never completed (dd "succeeds" with
     * all-zero data and re-reads return stale page-cache garbage).
     */
    rq_for_each_bvec(bv, req, iter) {
        void *p = kmap_local_page(bv.bv_page) + bv.bv_offset;

        if (off + bv.bv_len <= bytes)
            memcpy((u8 *)buf + off, p, bv.bv_len);
        kunmap_local(p);
        off += bv.bv_len;
    }
    return off == bytes ? 0 : -EINVAL;
}

static int copy_buf_to_bio(struct request *req, const void *buf, size_t bytes)
{
    struct bio_vec bv;
    struct req_iterator iter;
    size_t off = 0;

    rq_for_each_bvec(bv, req, iter) {
        void *p = kmap_local_page(bv.bv_page) + bv.bv_offset;

        if (off + bv.bv_len <= bytes)
            memcpy(p, (const u8 *)buf + off, bv.bv_len);
        kunmap_local(p);
        off += bv.bv_len;
    }
    return off == bytes ? 0 : -EINVAL;
}

static blk_status_t vusd_queue_rq(struct blk_mq_hw_ctx *hctx,
                                  const struct blk_mq_queue_data *bd)
{
    struct request *req = bd->rq;
    struct vusd_slot *s = req->q->queuedata;
    struct vusd_req *item;
    size_t bytes;

    blk_mq_start_request(req);
    if (!s->present || blk_rq_pos(req) + blk_rq_sectors(req) > s->capacity) {
        blk_mq_end_request(req, BLK_STS_IOERR);
        return BLK_STS_OK;
    }
    if (req_op(req) == REQ_OP_WRITE && s->readonly) {
        blk_mq_end_request(req, BLK_STS_IOERR);
        return BLK_STS_OK;
    }
    if (req_op(req) != REQ_OP_READ && req_op(req) != REQ_OP_WRITE) {
        blk_mq_end_request(req, BLK_STS_OK);
        return BLK_STS_OK;
    }

    bytes = (size_t)blk_rq_sectors(req) * VUSD_SECTOR_SIZE;
    item = kzalloc(sizeof(*item), GFP_ATOMIC);
    if (!item) {
        return BLK_STS_RESOURCE;
    }

    item->slot = s->index;
    item->op = (req_op(req) == REQ_OP_WRITE) ? VUSD_OP_WRITE : VUSD_OP_READ;
    item->sector = blk_rq_pos(req);
    item->nr_sectors = blk_rq_sectors(req);
    item->req = req;
    item->data = kmalloc(bytes, GFP_ATOMIC);
    if (!item->data) {
        kfree(item);
        return BLK_STS_RESOURCE;
    }

    if (item->op == VUSD_OP_WRITE &&
        copy_bio_to_buf(req, item->data, bytes)) {
        kfree(item->data);
        kfree(item);
        blk_mq_end_request(req, BLK_STS_IOERR);
        return BLK_STS_OK;
    }


    mutex_lock(&vusd->lock);
    if (unlikely(!s->present)) {
        mutex_unlock(&vusd->lock);
        kfree(item->data);
        kfree(item);
        blk_mq_end_request(req, BLK_STS_IOERR);
        return BLK_STS_OK;
    }

    item->cookie = atomic_inc_return(&vusd->next_cookie);
    list_add_tail(&item->node, &vusd->pending);
    mutex_unlock(&vusd->lock);
    wake_up_interruptible(&vusd->wq);
    return BLK_STS_OK;
}

static const struct blk_mq_ops vusd_mq_ops = {
    .queue_rq = vusd_queue_rq,
};

static const struct block_device_operations vusd_fops_block = {
    .owner = THIS_MODULE,
};

static int vusd_disk_add(struct vusd_slot *s)
{
    int rc;

    s->tag_set.ops = &vusd_mq_ops;
    s->tag_set.nr_hw_queues = 1;
    s->tag_set.queue_depth = 16;
    s->tag_set.numa_node = NUMA_NO_NODE;
    s->tag_set.flags = 0;
    s->tag_set.driver_data = s;
    rc = blk_mq_alloc_tag_set(&s->tag_set);
    if (rc)
        return rc;

    s->disk = blk_mq_alloc_disk(&s->tag_set, NULL, s);
    if (IS_ERR(s->disk)) {
        rc = PTR_ERR(s->disk);
        s->disk = NULL;
        blk_mq_free_tag_set(&s->tag_set);
        return rc;
    }

    s->disk->fops = &vusd_fops_block;
    /*
     * No partition scanning: add_disk() would otherwise block on the first
     * READ before we ever return to userspace, and the only process that
     * can answer it is the caller of VUSD_IOC_ATTACH itself (deadlock).
     * Filesystems on the whole device work; parted/blkid just see no table.
     */
    s->disk->flags |= GENHD_FL_NO_PART;
    snprintf(s->disk->disk_name, DISK_NAME_LEN, "vusd%u", s->index);
    set_capacity(s->disk, s->capacity ? s->capacity : 1);
    if (s->readonly)
        set_disk_ro(s->disk, 1);
    atomic_set(&s->openers, 0);
    s->unregistering = false;

    rc = add_disk(s->disk);
    if (rc) {
        put_disk(s->disk);
        s->disk = NULL;
        blk_mq_free_tag_set(&s->tag_set);
    }
    return rc;
}

static void vusd_disk_del(struct vusd_slot *s)
{
    struct gendisk *disk;

    if (!s->disk)
        return;
    s->unregistering = true;
    disk = s->disk;
    s->disk = NULL;
    /*
     * Mark dead before del_gendisk: queued and in-flight I/O fails and the
     * queue drains immediately, even if the userspace daemon is dead or
     * wedged.  (Learned the hard way: a pending request that nobody will
     * complete hangs rmmod forever.)
     */
    blk_mark_disk_dead(disk);
    del_gendisk(disk);
    put_disk(disk);
    blk_mq_free_tag_set(&s->tag_set);
}

static void vusd_fail_pending(struct vusd_slot *s)
{
    struct vusd_req *r, *tmp;

    mutex_lock(&vusd->lock);
    list_for_each_entry_safe(r, tmp, &vusd->pending, node) {
        if (r->slot != s->index)
            continue;
        list_del_init(&r->node);
        blk_mq_end_request(r->req, BLK_STS_IOERR);
        kfree(r->data);
        kfree(r);
    }
    mutex_unlock(&vusd->lock);
}

static long vusd_do_fetch(struct vusd_dev *d, struct vusd_fetch __user *u)
{
    struct vusd_fetch f;
    struct vusd_req *r;

    /* input is ignored; the reply is what matters */
    if (wait_event_interruptible(d->wq, !list_empty(&d->pending)))
        return -ERESTARTSYS;

    mutex_lock(&d->lock);
    if (list_empty(&d->pending)) {
        mutex_unlock(&d->lock);
        return -EAGAIN;
    }
    r = list_first_entry(&d->pending, struct vusd_req, node);
    list_del_init(&r->node);
    f.slot = r->slot;
    f.op = r->op;
    f.sector = r->sector;
    f.nr_sectors = r->nr_sectors;
    f.cookie = r->cookie;
    f.data = (u64)(unsigned long)r->data;
    if (idr_alloc(&d->inflight, r, r->cookie, r->cookie + 1, GFP_KERNEL) < 0) {
        /* can't track the cookie: fail the block request rather than hang */
        blk_mq_end_request(r->req, BLK_STS_IOERR);
        kfree(r->data);
        kfree(r);
        mutex_unlock(&d->lock);
        return -ENOMEM;
    }
    mutex_unlock(&d->lock);

    if (!copy_to_user(u, &f, sizeof(f)))
        return 0;
    /* fetch reply lost: complete the request as failed so nothing hangs */
    mutex_lock(&d->lock);
    idr_remove(&d->inflight, r->cookie);
    mutex_unlock(&d->lock);
    blk_mq_end_request(r->req, BLK_STS_IOERR);
    kfree(r->data);
    kfree(r);
    return -EFAULT;
}

static long vusd_do_complete(struct vusd_dev *d, struct vusd_complete __user *u)
{
    struct vusd_complete c;
    struct vusd_req *r;
    struct request *req;
    int rc;

    if (copy_from_user(&c, u, sizeof(c)))
        return -EFAULT;
    mutex_lock(&d->lock);
    r = idr_find(&d->inflight, c.cookie);
    if (r)
        idr_remove(&d->inflight, c.cookie);
    mutex_unlock(&d->lock);
    if (!r) {
            return -ENOENT;
    }

    req = r->req;
    rc = c.result;
    if (rc == 0 && r->op == VUSD_OP_READ && r->data)
        rc = copy_buf_to_bio(req, r->data, (size_t)r->nr_sectors * VUSD_SECTOR_SIZE);
    blk_mq_end_request(req, rc ? BLK_STS_IOERR : BLK_STS_OK);
    kfree(r->data);
    kfree(r);
    return 0;
}

static long vusd_do_copy(struct vusd_dev *d, struct vusd_copy __user *u)
{
    struct vusd_copy c;
    struct vusd_req *r;
    size_t n;

    if (copy_from_user(&c, u, sizeof(c)))
        return -EFAULT;
    if (c.len == 0)
        return -EINVAL;

    mutex_lock(&d->lock);
    r = idr_find(&d->inflight, c.cookie);
    mutex_unlock(&d->lock);
    if (!r)
        return -ENOENT;

    n = (size_t)r->nr_sectors * VUSD_SECTOR_SIZE;
    if (c.len > n)
        return -EINVAL;

    /*
     * r->data is the bounce buffer the block layer owns: it holds what the
     * host wrote (WRITE) or what must be returned to the host (READ).
     * So READ pulls the card bytes from the user buffer INTO r->data, and
     * WRITE pushes r->data OUT to the user buffer.  (This was reversed
     * before; the "garbage" reads were the old bounce-buffer contents.)
     */
    if (r->op == VUSD_OP_READ) {
        u8 *tmp = kmalloc(c.len, GFP_KERNEL);

        if (!tmp)
            return -ENOMEM;
        if (copy_from_user(tmp, (void __user *)(uintptr_t)c.buf, c.len)) {
            kfree(tmp);
            return -EFAULT;
        }
        memcpy(r->data, tmp, c.len);
        kfree(tmp);
    } else {
        if (copy_to_user((void __user *)(uintptr_t)c.buf, r->data, c.len))
            return -EFAULT;
    }
    c.rc = (__u32)c.len;
    return copy_to_user(u, &c, sizeof(c)) ? -EFAULT : 0;
}

static long vusd_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct vusd_dev *d = filp->private_data;

    switch (cmd) {
    case VUSD_IOC_VERSION: {
        u32 v = VUSD_PROTO_VERSION;
        return copy_to_user((void __user *)arg, &v, sizeof(v)) ? -EFAULT : 0;
    }
    case VUSD_IOC_GET_INFO: {
        struct vusd_info info;
        int i;

        memset(&info, 0, sizeof(info));
        info.version = VUSD_PROTO_VERSION;
        info.block_size = VUSD_SECTOR_SIZE;
        for (i = 0; i < max_disks; i++) {
            info.present[i] = d->slots[i].present;
            info.readonly[i] = d->slots[i].readonly;
            if (d->slots[i].present)
                info.num_disks++;
        }
        return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
    }
    case VUSD_IOC_ATTACH: {
        struct vusd_attach a;
        struct vusd_slot *s;
        int rc;

        if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
            return -EFAULT;
        if (a.slot >= max_disks)
            return -EINVAL;
        mutex_lock(&d->lock);
        s = &d->slots[a.slot];
        if (s->present) {
            mutex_unlock(&d->lock);
            return -EBUSY;
        }
        s->readonly = !!a.readonly;
        s->capacity = a.capacity;
        s->present = true;
        mutex_unlock(&d->lock);

        rc = vusd_disk_add(s);
        if (rc) {
            mutex_lock(&d->lock);
            s->present = false;
            mutex_unlock(&d->lock);
        }
        return rc;
    }
    case VUSD_IOC_DETACH: {
        struct vusd_detach a;
        struct vusd_slot *s;

        if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
            return -EFAULT;
        if (a.slot >= max_disks)
            return -EINVAL;
        mutex_lock(&d->lock);
        s = &d->slots[a.slot];
        if (!s->present) {
            mutex_unlock(&d->lock);
            return -ENODEV;
        }
        s->present = false;
        mutex_unlock(&d->lock);
        vusd_fail_pending(s);
        vusd_disk_del(s);
        return 0;
    }
    case VUSD_IOC_FETCH:
        return vusd_do_fetch(d, (struct vusd_fetch __user *)arg);
    case VUSD_IOC_COMPLETE:
        return vusd_do_complete(d, (struct vusd_complete __user *)arg);
    case VUSD_IOC_COPY:
        return vusd_do_copy(d, (struct vusd_copy __user *)arg);
    default:
        return -ENOTTY;
    }
}

static int vusd_open(struct inode *inode, struct file *filp)
{
    filp->private_data = vusd;
    return 0;
}

/* Daemon exited: fail all requests it will never answer, then wake waiters. */
static int vusd_release(struct inode *inode, struct file *filp)
{
    struct vusd_dev *d = filp->private_data;
    struct vusd_req *r, *tmp;

    mutex_lock(&d->lock);
    list_for_each_entry_safe(r, tmp, &d->pending, node) {
        list_del_init(&r->node);
        blk_mq_end_request(r->req, BLK_STS_IOERR);
        kfree(r->data);
        kfree(r);
    }
    /* fetched-but-not-completed requests: fail them too */
    while (1) {
        unsigned int id = 0;

        r = idr_get_next(&d->inflight, &id);
        if (!r)
            break;
        idr_remove(&d->inflight, id);
        blk_mq_end_request(r->req, BLK_STS_IOERR);
        kfree(r->data);
        kfree(r);
    }
    mutex_unlock(&d->lock);

    /*
     * Do NOT tear the disks down here.  /dev/vusd is ours, but a dying
     * daemon means "device gone" to the block layer only after the queue
     * is drained; del_gendisk() itself waits for that, and inotify/udev
     * still poke the disk.  vusdd's exit is the user's cue to rmmod, and
     * the module knows how to mark disks dead.
     */
    return 0;
}

static const struct file_operations vusd_fops = {
    .owner = THIS_MODULE,
    .open = vusd_open,
    .release = vusd_release,
    .unlocked_ioctl = vusd_ioctl,
    .llseek = noop_llseek,
};

static int __init vusd_init(void)
{
    int i, rc;

    vusd = kzalloc(sizeof(*vusd), GFP_KERNEL);
    if (!vusd)
        return -ENOMEM;
    mutex_init(&vusd->lock);
    INIT_LIST_HEAD(&vusd->pending);
    idr_init(&vusd->inflight);
    init_waitqueue_head(&vusd->wq);
    atomic_set(&vusd->next_cookie, 0);
    for (i = 0; i < VUSD_MAX_DISKS; i++)
        vusd->slots[i].index = i;

    vusd->misc.minor = MISC_DYNAMIC_MINOR;
    vusd->misc.name = VUSD_NAME;
    vusd->misc.fops = &vusd_fops;
    vusd->misc.mode = 0600;
    rc = misc_register(&vusd->misc);
    if (rc) {
        kfree(vusd);
        vusd = NULL;
        return rc;
    }
    pr_info(VUSD_NAME ": v" DRV_VERSION " loaded (max_disks=%d)\n", max_disks);
    return 0;
}

static void __exit vusd_exit(void)
{
    int i;

    if (!vusd)
        return;
    for (i = 0; i < max_disks; i++) {
        if (vusd->slots[i].present) {
            vusd_disk_del(&vusd->slots[i]);
            vusd->slots[i].present = false;
        }
    }
    misc_deregister(&vusd->misc);
    idr_destroy(&vusd->inflight);
    kfree(vusd);
    vusd = NULL;
    pr_info(VUSD_NAME ": unloaded\n");
}

module_init(vusd_init);
module_exit(vusd_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("vusd");
MODULE_DESCRIPTION("Virtual SD card block devices over a vendor-specific USB card reader");
MODULE_VERSION(DRV_VERSION);
