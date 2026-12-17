#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

/* O_DIRECT write/read round-trip against /dev/vusd0, no page cache. */
int main(int argc, char **argv)
{
    const char *dev = argc > 1 ? argv[1] : "/dev/vusd0";
    uint8_t *w, *r;
    int fd, i, ok = 1;

    if (posix_memalign((void **)&w, 4096, 4096) ||
        posix_memalign((void **)&r, 4096, 4096)) {
        perror("posix_memalign");
        return 1;
    }
    for (i = 0; i < 4096; i++)
        w[i] = (uint8_t)(i * 13 + 7);

    fd = open(dev, O_RDWR | O_DIRECT);
    if (fd < 0) {
        perror(dev);
        return 1;
    }

    memset(w, 0, 0);
    ssize_t n = pwrite(fd, w, 4096, 0);
    printf("pwrite -> %zd (errno %d)\n", n, errno);
    if (n != 4096)
        return 1;

    memset(r, 0, 4096);
    n = pread(fd, r, 4096, 0);
    printf("pread  -> %zd (errno %d)\n", n, errno);
    if (n != 4096)
        return 1;

    if (memcmp(w, r, 4096) != 0) {
        ok = 0;
        printf("MISMATCH at first diff:\n");
        for (i = 0; i < 4096; i++)
            if (w[i] != r[i]) {
                printf("  off %d: wrote %02x read %02x\n", i, w[i], r[i]);
                break;
            }
        printf("  read[0..15]: %02x %02x %02x %02x %02x %02x %02x %02x\n",
               r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    } else {
        printf("4K-IDENTICAL\n");
    }

    /* second write to a different sector */
    for (i = 0; i < 4096; i++)
        w[i] = (uint8_t)(~(i * 7 + 3));
    n = pwrite(fd, w, 4096, 4096);
    printf("pwrite2 -> %zd (errno %d)\n", n, errno);
    memset(r, 0, 4096);
    n = pread(fd, r, 4096, 4096);
    printf("pread2  -> %zd (errno %d) %s\n", n, errno,
           memcmp(w, r, 4096) == 0 ? "4K-IDENTICAL" : "MISMATCH");
    close(fd);
    return ok ? 0 : 2;
}
