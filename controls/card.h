#ifndef VUSD_CARD_H
#define VUSD_CARD_H

#include <stdint.h>
#include <stddef.h>

/*
 * Card transport abstraction.
 *
 * The daemon owns one "card" per slot.  Milestone 0.1 ships the RAM
 * backing store; milestone 0.2 plugs a USB card reader in behind the same
 * interface (the reader speaks a vendor-specific 0xff bulk protocol).
 *
 * Op codes match VUSD_OP_* in kmod/uapi/vusd_uapi.h.
 */
#define CARD_OP_READ  0
#define CARD_OP_WRITE 1

struct card_ops {
    const char *name;
    /* read/write 'nr_sectors' 512-byte sectors at 'sector'. 0 or -errno */
    int (*io)(void *ctx, int op, uint64_t sector, uint32_t nr_sectors,
              uint8_t *buf);
    /* optional: report capacity in sectors; NULL = use --size-mb */
    int (*capacity)(void *ctx, uint64_t *sectors);
    void (*destroy)(void *ctx);
    void *ctx;
};

struct card_ops *ram_card_create(unsigned long size_mb, int readonly);
struct card_ops *usb_card_create(int readonly);

#endif /* VUSD_CARD_H */
