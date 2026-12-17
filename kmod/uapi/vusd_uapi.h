#ifndef _VUSD_UAPI_H
#define _VUSD_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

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

/*
 * Completion model: the daemon never blocks inside the kernel for data.
 * It pulls a pending block request with FETCH, gets the kernel bounce
 * buffer address, performs the card I/O itself (memcpy on the shared
 * kernel buffer -- same machine, direct access), then COMPLETEs.  The
 * kernel finishes the bio (copying the buffer back for READ) and ends
 * the request.  No sleeping in queue_rq, no wait_for_completion.
 */
struct vusd_fetch {
    __u32 slot;
    __u32 op;
    __u64 sector;
    __u32 nr_sectors;
    __u32 cookie;
    __u64 data;                     /* kernel bounce buffer address */
};

struct vusd_complete {
    __u32 cookie;
    __s32 result;
};

#define VUSD_IOC_VERSION    _IOR(VUSD_IOC_MAGIC, 0x01, __u32)
#define VUSD_IOC_GET_INFO   _IOR(VUSD_IOC_MAGIC, 0x02, struct vusd_info)
#define VUSD_IOC_ATTACH     _IOW(VUSD_IOC_MAGIC, 0x03, struct vusd_attach)
#define VUSD_IOC_DETACH     _IOW(VUSD_IOC_MAGIC, 0x04, struct vusd_detach)
#define VUSD_IOC_FETCH      _IOWR(VUSD_IOC_MAGIC, 0x05, struct vusd_fetch)
#define VUSD_IOC_COMPLETE   _IOW(VUSD_IOC_MAGIC, 0x06, struct vusd_complete)
/*
 * Daemon data copy.  The bounce buffer lives in kernel memory, so the
 * daemon cannot touch it with plain pointers; it hands over a user buffer
 * and the kernel does the copy.  Used for both directions:
 *   READ:  kernel -> user (buf OUT of the card buffer)
 *   WRITE: user -> kernel (buf INTO the card buffer)
 *   FLUSH: no data, just completes the request with rc=0.
 */
struct vusd_copy {
    __u32 cookie;
    __u32 dir;      /* 0 = kernel reads from user (request op decides) */
    __u32 len;
    __u32 rc;       /* out: bytes copied or -errno */
    __u64 buf;      /* user buffer address */
};
#define VUSD_IOC_COPY       _IOWR(VUSD_IOC_MAGIC, 0x07, struct vusd_copy)

#endif /* _VUSD_UAPI_H */
