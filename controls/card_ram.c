/* RAM backing store for a card slot (milestone 0.1). */
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "card.h"

#define SECTOR 512

struct ram_card {
    uint8_t *mem;
    uint64_t capacity;      /* sectors */
    int readonly;
    struct card_ops ops;
};

static int ram_io(void *ctx, int op, uint64_t sector, uint32_t nr_sectors,
                  uint8_t *buf)
{
    struct ram_card *c = ctx;
    size_t len = (size_t)nr_sectors * SECTOR;

    if (sector + nr_sectors > c->capacity)
        return -22;     /* -EINVAL */
    if (op == CARD_OP_WRITE) {
        if (c->readonly)
            return -30; /* -EROFS */
        memcpy(c->mem + sector * SECTOR, buf, len);
    } else {
        memcpy(buf, c->mem + sector * SECTOR, len);
    }
    return 0;
}

static int ram_capacity(void *ctx, uint64_t *sectors)
{
    struct ram_card *c = ctx;
    *sectors = c->capacity;
    return 0;
}

static void ram_destroy(void *ctx)
{
    struct ram_card *c = ctx;

    free(c->mem);
    free(c);
}

/* create a RAM card of 'size_mb' MiB; returns ops (with ctx) or NULL */
struct card_ops *ram_card_create(unsigned long size_mb, int readonly)
{
    struct ram_card *c = calloc(1, sizeof(*c));

    if (!c)
        return NULL;
    c->capacity = (uint64_t)size_mb * 1024 * 1024 / SECTOR;
    c->mem = calloc(1, (size_t)c->capacity * SECTOR);
    c->readonly = readonly;
    if (!c->mem) {
        free(c);
        return NULL;
    }
    c->ops.name = "ram";
    c->ops.io = ram_io;
    c->ops.capacity = ram_capacity;
    c->ops.destroy = ram_destroy;
    c->ops.ctx = c;
    return &c->ops;
}
