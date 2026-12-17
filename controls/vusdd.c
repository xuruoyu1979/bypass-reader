/*
 * vusdd - userspace daemon for the vusd virtual SD card block devices.
 *
 * Milestone 0.1: no USB yet.  The daemon owns the card contents in a
 * RAM backing store (one per slot) and serves block requests through
 * /dev/vusd (VUSD_IOC_FETCH / VUSD_IOC_COPY / VUSD_IOC_COMPLETE).
 * The USB transport (libusb, vendor-specific 0xff interface) will
 * replace the store.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/ioctl.h>

#include "../kmod/uapi/vusd_uapi.h"

#define SECTOR 512

struct slot_state {
    uint8_t *backing;
    uint64_t capacity;      /* sectors */
    int present;
    int readonly;
};

static struct slot_state slots[VUSD_MAX_DISKS];
static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
    (void)sig;
    stop_flag = 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [--create N] [--writable] [--size-mb N] [--dev DEVNODE]\n"
            "  --create N    create card slot N in the RAM store (default: none)\n"
            "  --writable    make the created slot writable (default: read-only)\n"
            "  --size-mb N   size of the created slot, MiB (default 16)\n",
            prog);
}

int main(int argc, char **argv)
{
    const char *devnode = "/dev/vusd";
    int create_slot = -1;
    int writable = 0;
    unsigned long size_mb = 16;
    int fd, i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--create") && i + 1 < argc) {
            create_slot = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--writable")) {
            writable = 1;
        } else if (!strcmp(argv[i], "--size-mb") && i + 1 < argc) {
            size_mb = strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
            devnode = argv[++i];
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        } else {
            devnode = argv[i];
        }
    }

    fd = open(devnode, O_RDWR);
    if (fd < 0) {
        perror("open /dev/vusd");
        return 1;
    }

    {
        uint32_t ver = 0;
        if (ioctl(fd, VUSD_IOC_VERSION, &ver) == 0)
            fprintf(stderr, "vusd protocol %#x\n", ver);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (create_slot >= 0) {
        struct vusd_attach a;
        struct slot_state *st;

        if (create_slot >= VUSD_MAX_DISKS) {
            fprintf(stderr, "invalid slot %d\n", create_slot);
            return 2;
        }
        st = &slots[create_slot];
        st->capacity = size_mb * 1024 * 1024 / SECTOR;
        st->backing = calloc(1, (size_t)st->capacity * SECTOR);
        if (!st->backing) {
            perror("calloc backing");
            return 1;
        }
        st->present = 1;
        st->readonly = !writable;

        a.slot = create_slot;
        a.readonly = st->readonly;
        a.capacity = st->capacity;
        if (ioctl(fd, VUSD_IOC_ATTACH, &a) < 0) {
            perror("VUSD_IOC_ATTACH");
            return 1;
        }
        fprintf(stderr, "attached /dev/vusd%d: %lu MiB, %s\n", create_slot,
                size_mb, st->readonly ? "read-only" : "writable");
    }

    while (!stop_flag) {
        struct vusd_fetch f;
        struct vusd_complete c;
        struct slot_state *st;
        size_t bytes;
        int rc = 0;

        memset(&f, 0, sizeof(f));
        if (ioctl(fd, VUSD_IOC_FETCH, &f) < 0) {
            if (errno == EINTR)
                continue;
            perror("VUSD_IOC_FETCH");
            break;
        }
        st = &slots[f.slot];
        bytes = (size_t)f.nr_sectors * SECTOR;

        if (!st->present || !st->backing || f.sector + f.nr_sectors > st->capacity)
            rc = -EINVAL;
        else if (f.op == VUSD_OP_WRITE && st->readonly)
            rc = -EROFS;

        if (rc == 0) {
            /*
             * The kernel bounce buffer is kernel memory; the daemon hands
             * over a user buffer and VUSD_IOC_COPY does the copy.
             *   READ : fill ubuf from the card, kernel copies ubuf -> bio
             *   WRITE: kernel copies bio -> ubuf, then the card gets ubuf
             */
            uint8_t *ubuf = calloc(1, bytes);
            struct vusd_copy cp;

            if (!ubuf)
                rc = -ENOMEM;
            else {
                memset(&cp, 0, sizeof(cp));
                cp.cookie = f.cookie;
                cp.len = (uint32_t)bytes;
                cp.buf = (uint64_t)(uintptr_t)ubuf;

                if (f.op == VUSD_OP_READ)
                    memcpy(ubuf, st->backing + (size_t)f.sector * SECTOR, bytes);

                if (ioctl(fd, VUSD_IOC_COPY, &cp) < 0)
                    rc = -EIO;
                else if (f.op == VUSD_OP_WRITE)
                    memcpy(st->backing + (size_t)f.sector * SECTOR, ubuf, bytes);
                free(ubuf);
            }
        }

        c.cookie = f.cookie;
        c.result = rc;
        if (ioctl(fd, VUSD_IOC_COMPLETE, &c) < 0) {
            perror("VUSD_IOC_COMPLETE");
            break;
        }
    }

    close(fd);
    for (i = 0; i < VUSD_MAX_DISKS; i++)
        free(slots[i].backing);
    return 0;
}
