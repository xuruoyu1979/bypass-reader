#ifndef VUSB_PROTO_H
#define VUSB_PROTO_H

/*
 * bypass-reader USB protocol v1 (shared by host vusdd and the device
 * firmware).  Little-endian, packed: these structs go on the wire as-is.
 */
#include <stdint.h>

#define VUSB_MAX_XFER_SECTORS 128       /* 64 KiB per request */
#define VUSB_SECTOR_SIZE      512

#define VUSB_OP_GET_INFO      0x01
#define VUSB_OP_READ_SECTORS  0x02
#define VUSB_OP_WRITE_SECTORS 0x03
#define VUSB_OP_FLUSH         0x04

/* 16-byte request header (host -> device, bulk OUT) */
struct vusb_req {
    uint8_t  op;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t sector;
    uint32_t nr_sectors;
    uint32_t tag;
} __attribute__((packed));

/* 12-byte response header (device -> host, bulk IN); data follows */
struct vusb_rsp {
    uint16_t status;        /* 0 or -errno (magnitude) */
    uint16_t reserved;
    uint32_t tag;
    uint32_t len;           /* bytes following this header */
} __attribute__((packed));

/* payload of GET_INFO */
struct vusb_info {
    uint64_t capacity_sectors;
    uint32_t sector_size;   /* 512 */
    uint32_t flags;         /* 0 */
} __attribute__((packed));

#define VUSB_STATUS_OK     0
#define VUSB_STATUS_EIO    5
#define VUSB_STATUS_EINVAL 22
#define VUSB_STATUS_EROFS  30

#endif /* VUSB_PROTO_H */
