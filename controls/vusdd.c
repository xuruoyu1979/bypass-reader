/*
 * vusdd - userspace daemon for the vusd virtual SD card block devices.
 *
 * The daemon owns one card backend per slot and serves block requests on
 * /dev/vusd:
 *   VUSD_IOC_FETCH    -> get one pending request
 *   card->io(...)     -> the backend reads/writes the card (RAM now, USB
 *                        card reader once the transport is plugged in)
 *   VUSD_IOC_COPY     -> data between the kernel bounce buffer and a user
 *                        buffer: READ = user->kernel, WRITE = kernel->user
 *   VUSD_IOC_COMPLETE -> kernel ends the request
 *
 * Milestone 0.1 uses controls/card_ram.c (RAM store).  A USB backend plugs
 * in behind the same struct card_ops.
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
#include "card.h"

static struct card_ops *slot_cards[VUSD_MAX_DISKS];
static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
    (void)sig;
    stop_flag = 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s [--card ram|usb] [--create N] [--writable] [--size-mb N] [--dev DEVNODE]\n"
            "  --card NAME   card backend: ram (default) or usb (bypass-reader firmware)\n"
            "  --create N    create card slot N in the RAM store (default: none)\n"
            "  --writable    make the created slot writable (default: read-only)\n"
            "  --size-mb N   size of the created slot, MiB (default 16; ram only)\n",
            prog);
}

int main(int argc, char **argv)
{
    const char *devnode = "/dev/vusd";
    const char *card_name = "ram";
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
        } else if (!strcmp(argv[i], "--card") && i + 1 < argc) {
            card_name = argv[++i];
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
        struct card_ops *card;

        if (create_slot >= VUSD_MAX_DISKS) {
            fprintf(stderr, "invalid slot %d\n", create_slot);
            return 2;
        }
        if (!strcmp(card_name, "usb"))
            card = usb_card_create(!writable);
        else
            card = ram_card_create(size_mb, !writable);
        if (!card) {
            fprintf(stderr, "card backend '%s' create failed\n", card_name);
            return 1;
        }
        {
            uint64_t cap_sectors = 0;
            if (card->capacity(card->ctx, &cap_sectors) < 0) {
                card->destroy(card->ctx);
                return 1;
            }
            a.capacity = cap_sectors;
        }
        slot_cards[create_slot] = card;
        a.slot = create_slot;
        a.readonly = !writable;
        if (ioctl(fd, VUSD_IOC_ATTACH, &a) < 0) {
            perror("VUSD_IOC_ATTACH");
            card->destroy(card->ctx);
            slot_cards[create_slot] = NULL;
            return 1;
        }
        fprintf(stderr, "attached /dev/vusd%d: %llu MiB, %s, card=%s\n", create_slot,
                (unsigned long long)a.capacity * 512 / (1024 * 1024),
                writable ? "writable" : "read-only", card->name);
    }

    while (!stop_flag) {
        struct vusd_fetch f;
        struct vusd_complete c;
        struct card_ops *card;
        uint8_t *ubuf;
        struct vusd_copy cp;
        size_t bytes;
        int rc = 0;

        memset(&f, 0, sizeof(f));
        if (ioctl(fd, VUSD_IOC_FETCH, &f) < 0) {
            if (errno == EINTR)
                continue;
            perror("VUSD_IOC_FETCH");
            break;
        }
        if (f.slot >= VUSD_MAX_DISKS || !(card = slot_cards[f.slot])) {
            rc = -EINVAL;
            goto complete;
        }
        bytes = (size_t)f.nr_sectors * VUSD_SECTOR_SIZE;
        ubuf = calloc(1, bytes);
        if (!ubuf) {
            rc = -ENOMEM;
            goto complete;
        }
        memset(&cp, 0, sizeof(cp));
        cp.cookie = f.cookie;
        cp.len = (uint32_t)bytes;
        cp.buf = (uint64_t)(uintptr_t)ubuf;

        if (f.op == VUSD_OP_READ) {
            rc = card->io(card->ctx, CARD_OP_READ, f.sector, f.nr_sectors, ubuf);
            if (rc == 0 && ioctl(fd, VUSD_IOC_COPY, &cp) < 0)
                rc = -EIO;
        } else {
            if (ioctl(fd, VUSD_IOC_COPY, &cp) < 0)
                rc = -EIO;
            else
                rc = card->io(card->ctx, CARD_OP_WRITE, f.sector, f.nr_sectors, ubuf);
        }
        free(ubuf);

complete:
        c.cookie = f.cookie;
        c.result = rc;
        if (ioctl(fd, VUSD_IOC_COMPLETE, &c) < 0) {
            perror("VUSD_IOC_COMPLETE");
            break;
        }
    }

    close(fd);
    for (i = 0; i < VUSD_MAX_DISKS; i++)
        if (slot_cards[i])
            slot_cards[i]->destroy(slot_cards[i]->ctx);
    return 0;
}
