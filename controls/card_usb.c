/*
 * card_usb.c - card backend that speaks the bypass-reader USB protocol
 * (vendor-specific 0xFF interface, bulk IN/OUT) to a device such as a
 * Cardputer ADV running our firmware.
 *
 * The device is opened by VID/PID (defaults below can be overridden by
 * environment variables VUSD_USB_VID / VUSD_USB_PID), interface 0 is
 * claimed and the two bulk endpoints are discovered from the descriptor.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <unistd.h>

#include <libusb-1.0/libusb.h>

#include "card.h"
#include "vusb_proto.h"

#define DEFAULT_VID 0x303a        /* Espressif (dev board VID) */
#define DEFAULT_PID 0x8000

#define XFER_TIMEOUT_MS 5000

struct usb_card {
    struct card_ops ops;
    libusb_device_handle *h;
    uint8_t ep_in;
    uint8_t ep_out;
    uint32_t next_tag;
    uint64_t capacity;          /* sectors, from GET_INFO */
    uint32_t timeout_ms;
    int readonly;
};

/* read/write helpers over the bulk endpoints */
static int bulk_out(struct usb_card *c, const void *data, int len)
{
    int xfer = 0;
    int r = libusb_bulk_transfer(c->h, c->ep_out, (unsigned char *)data, len,
                                 &xfer, c->timeout_ms);
    if (r != 0)
        return -EIO;
    if (xfer != len)
        return -EIO;
    return 0;
}

static int bulk_in(struct usb_card *c, void *data, int len)
{
    int xfer = 0;
    int r = libusb_bulk_transfer(c->h, c->ep_in, (unsigned char *)data, len,
                                 &xfer, c->timeout_ms);
    if (r != 0)
        return -EIO;
    return xfer;
}

static int recv_header(struct usb_card *c, struct vusb_rsp *rsp)
{
    uint8_t buf[sizeof(*rsp)];
    int got = 0;

    while (got < (int)sizeof(buf)) {
        int r = bulk_in(c, buf + got, (int)sizeof(buf) - got);

        if (r < 0)
            return r;
        got += r;
    }
    memcpy(rsp, buf, sizeof(*rsp));
    return 0;
}

/* wait for a reply to 'tag'; returns 0 or the device's status */
static int wait_rsp(struct usb_card *c, uint32_t tag, struct vusb_rsp *rsp)
{
    int r = recv_header(c, rsp);

    if (r < 0)
        return r;
    if (rsp->tag != tag)
        return -EIO;
    return rsp->status ? -(int)rsp->status : 0;
}

static int usb_get_info(struct usb_card *c, struct vusb_info *info)
{
    struct vusb_req req;
    struct vusb_rsp rsp;
    uint8_t data[sizeof(*info)];
    int r, got = 0;

    memset(&req, 0, sizeof(req));
    req.op = VUSB_OP_GET_INFO;
    req.tag = ++c->next_tag;
    r = bulk_out(c, &req, sizeof(req));
    if (r < 0)
        return r;
    r = wait_rsp(c, req.tag, &rsp);
    if (r < 0)
        return r;
    if (rsp.len < sizeof(*info))
        return -EIO;
    while (got < (int)sizeof(*info)) {
        int n = bulk_in(c, data + got, (int)sizeof(*info) - got);

        if (n <= 0)
            return -EIO;
        got += n;
    }
    memcpy(info, data, sizeof(*info));
    return 0;
}

static int usb_io(void *ctx, int op, uint64_t sector, uint32_t nr_sectors,
                  uint8_t *buf)
{
    struct usb_card *c = ctx;
    size_t bytes = (size_t)nr_sectors * VUSB_SECTOR_SIZE;
    struct vusb_req req;
    struct vusb_rsp rsp;
    int r;

    if (nr_sectors == 0 || nr_sectors > VUSB_MAX_XFER_SECTORS)
        return -EINVAL;
    if (sector + nr_sectors > c->capacity)
        return -EINVAL;
    if (op == CARD_OP_WRITE && c->readonly)
        return -EROFS;

    memset(&req, 0, sizeof(req));
    req.op = (op == CARD_OP_READ) ? VUSB_OP_READ_SECTORS : VUSB_OP_WRITE_SECTORS;
    req.sector = (uint32_t)sector;
    req.nr_sectors = nr_sectors;
    req.tag = ++c->next_tag;

    if (op == CARD_OP_WRITE) {
        /* request header followed by the data, one bulk OUT transfer */
        uint8_t *msg = malloc(sizeof(req) + bytes);

        if (!msg)
            return -ENOMEM;
        memcpy(msg, &req, sizeof(req));
        memcpy(msg + sizeof(req), buf, bytes);
        r = bulk_out(c, msg, (int)(sizeof(req) + bytes));
        free(msg);
        if (r < 0)
            return r;
    } else {
        r = bulk_out(c, &req, sizeof(req));
        if (r < 0)
            return r;
    }

    r = wait_rsp(c, req.tag, &rsp);
    if (r < 0)
        return r;
    if (op != CARD_OP_READ)
        return 0;

    if (rsp.len != bytes)
        return -EIO;
    {
        size_t got = 0;

        while (got < bytes) {
            int n = bulk_in(c, buf + got, (int)(bytes - got));

            if (n <= 0)
                return -EIO;
            got += (size_t)n;
        }
    }
    return 0;
}

static int usb_capacity(void *ctx, uint64_t *sectors)
{
    struct usb_card *c = ctx;

    *sectors = c->capacity;
    return 0;
}

static void usb_destroy(void *ctx)
{
    struct usb_card *c = ctx;

    if (c->h) {
        libusb_release_interface(c->h, 0);
        libusb_close(c->h);
    }
    libusb_exit(NULL);
    free(c);
}

/* probe interface 0 for the bulk endpoints; returns 0 on success */
static int find_endpoints(libusb_device_handle *h, uint8_t *ep_in,
                          uint8_t *ep_out)
{
    struct libusb_config_descriptor *cfg = NULL;
    const struct libusb_interface *itf;
    const struct libusb_interface_descriptor *alt;
    int i, j, r;

    r = libusb_get_active_config_descriptor(libusb_get_device(h), &cfg);
    if (r != 0)
        return -EIO;
    if (cfg->bNumInterfaces < 1) {
        libusb_free_config_descriptor(cfg);
        return -ENODEV;
    }
    itf = &cfg->interface[0];
    if (itf->num_altsetting < 1) {
        libusb_free_config_descriptor(cfg);
        return -ENODEV;
    }
    alt = &itf->altsetting[0];
    if (alt->bInterfaceClass != 0xff) {
        libusb_free_config_descriptor(cfg);
        return -ENODEV;
    }
    for (j = 0; j < alt->bNumEndpoints; j++) {
        const struct libusb_endpoint_descriptor *ep = &alt->endpoint[j];

        if ((ep->bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_BULK)
            continue;
        if (ep->bEndpointAddress & 0x80)
            *ep_in = ep->bEndpointAddress;
        else
            *ep_out = ep->bEndpointAddress;
    }
    libusb_free_config_descriptor(cfg);
    (void)i;
    if (!*ep_in || !*ep_out)
        return -ENODEV;
    return 0;
}

static int parse_env_int(const char *name, int dflt)
{
    const char *v = getenv(name);

    if (!v || !*v)
        return dflt;
    return (int)strtol(v, NULL, 0);
}

struct card_ops *usb_card_create(int readonly)
{
    struct usb_card *c = calloc(1, sizeof(*c));
    struct libusb_device **list = NULL;
    ssize_t n, i;
    int vid = parse_env_int("VUSD_USB_VID", DEFAULT_VID);
    int pid = parse_env_int("VUSD_USB_PID", DEFAULT_PID);
    int found = 0;

    if (!c)
        return NULL;
    c->readonly = readonly;
    c->timeout_ms = XFER_TIMEOUT_MS;
    c->next_tag = 0;

    if (libusb_init(NULL) != 0) {
        free(c);
        return NULL;
    }

    /* Enumerate: the device must expose a 0xFF interface with bulk eps. */
    n = libusb_get_device_list(NULL, &list);
    for (i = 0; i < n; i++) {
        struct libusb_device_descriptor d;

        if (libusb_get_device_descriptor(list[i], &d) != 0)
            continue;
        if ((vid && d.idVendor != vid) || (pid && d.idProduct != pid))
            continue;
        if (libusb_open(list[i], &c->h) != 0 || !c->h)
            continue;
        if (find_endpoints(c->h, &c->ep_in, &c->ep_out) == 0) {
            found = 1;
            break;
        }
        libusb_close(c->h);
        c->h = NULL;
    }
    libusb_free_device_list(list, 1);

    if (!found) {
        libusb_exit(NULL);
        free(c);
        return NULL;
    }
    if (libusb_claim_interface(c->h, 0) != 0) {
        libusb_close(c->h);
        libusb_exit(NULL);
        free(c);
        return NULL;
    }
    {
        /* the device may need a moment after enumeration */
        struct vusb_info info;
        int tries;

        for (tries = 0; tries < 3; tries++) {
            if (usb_get_info(c, &info) == 0) {
                c->capacity = info.capacity_sectors;
                break;
            }
            usleep(100000);
        }
        if (!c->capacity)
            c->capacity = 0;    /* let the caller fail with a clear error */
    }

    c->ops.name = "usb";
    c->ops.io = usb_io;
    c->ops.capacity = usb_capacity;
    c->ops.destroy = usb_destroy;
    c->ops.ctx = c;
    return &c->ops;
}
