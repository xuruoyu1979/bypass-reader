#ifndef _VUSD_UAPI_H
#define _VUSD_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

/*
 * vusd userspace <-> kernel ABI, protocol v1.0
 *
 * /dev/vusd is a control node.  The block devices appear as /dev/vusd0 ..
 * /dev/vusd7.  The daemon (vusdd) owns the card reader and performs every
 * actual card transfer; the kernel module only presents the block devices
 * and passes requests through.
 *
 * Flow for one block request:
 *   queue_rq      -> request queued (bounce buffer allocated)
 *   VUSD_IOC_FETCH-> daemon gets {cookie, op, sector, nr_sectors, data}
 *   VUSD_IOC_COPY -> data moves between the bounce buffer and the daemon
 *                    READ : daemon's card bytes -> bounce buffer
 *                    WRITE: bounce buffer -> daemon's buffer
 *   VUSD_IOC_COMPLETE -> kernel completes the bio/request
 */
#define VUSD_MAX_DISKS     8
#define VUSD_PROTO_VERSION 0x00010000
#define VUSD_SECTOR_SIZE   512

#define VUSD_IOC_MAGIC 'V'

#define VUSD_OP_READ  0
#define VUSD_OP_WRITE 1

struct vusd_info {
    __u32 version;
    __u32 num_disks;
    __u8  present[VUSD_MAX_DISKS];
    __u8  readonly[VUSD_MAX_DISKS];
    __u32 block_size;
};

struct vusd_attach {
    __u32 slot;
    __u32 readonly;
    __u64 capacity;
};

struct vusd_detach {
    __u32 slot;
};

struct vusd_fetch {
    __u32 slot;
    __u32 op;                       /* VUSD_OP_* */
    __u64 sector;
    __u32 nr_sectors;
    __u32 cookie;
    __u64 data;                     /* kernel bounce buffer address */
};

struct vusd_complete {
    __u32 cookie;
    __s32 result;                   /* 0 or -errno */
};

struct vusd_copy {
    __u32 cookie;
    __u32 len;                      /* bytes, 1..nr_sectors*512 */
    __u32 rc;                       /* out: 0 or -errno */
    __u32 pad;
    __u64 buf;                      /* user buffer address */
};

/*
 * Daemon side: data buffer for a fetched request.
 *   READ : the daemon fills the buffer with the card's bytes; the kernel
 *          copies them into the bounce buffer.
 *   WRITE: the kernel copies the bounce buffer into the daemon's buffer.
 * The direction is implied by the request's op; there is no dir field.
 */
#define VUSD_IOC_VERSION    _IOR(VUSD_IOC_MAGIC, 0x01, __u32)
#define VUSD_IOC_GET_INFO   _IOR(VUSD_IOC_MAGIC, 0x02, struct vusd_info)
#define VUSD_IOC_ATTACH     _IOW(VUSD_IOC_MAGIC, 0x03, struct vusd_attach)
#define VUSD_IOC_DETACH     _IOW(VUSD_IOC_MAGIC, 0x04, struct vusd_detach)
#define VUSD_IOC_FETCH      _IOWR(VUSD_IOC_MAGIC, 0x05, struct vusd_fetch)
#define VUSD_IOC_COMPLETE   _IOW(VUSD_IOC_MAGIC, 0x06, struct vusd_complete)
#define VUSD_IOC_COPY       _IOWR(VUSD_IOC_MAGIC, 0x07, struct vusd_copy)

#endif /* _VUSD_UAPI_H */
