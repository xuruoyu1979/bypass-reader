#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <errno.h>
#include <pthread.h>
#include "../kmod/uapi/vusd_uapi.h"
static int bfd; static uint8_t wbuf[4096];
static void *writer(void *arg){ (void)arg; ssize_t n = pwrite(bfd, wbuf, sizeof wbuf, 0);
    fprintf(stderr, "writer: pwrite n=%zd errno=%d\n", n, errno); return NULL; }
int main(int argc, char **argv){
    int is_read = (argc > 1 && !strcmp(argv[1], "read"));
    int fd, r; struct vusd_attach a; struct vusd_fetch f; struct vusd_copy cp; struct vusd_complete c;
    fd = open("/dev/vusd", O_RDWR); fprintf(stderr, "open ctl -> %d (errno %d)\n", fd, errno);
    if (fd < 0) return 1;
    memset(&a, 0, sizeof a); a.slot = 0; a.readonly = 0; a.capacity = 64;
    r = ioctl(fd, VUSD_IOC_ATTACH, &a); fprintf(stderr, "ATTACH r=%d errno=%d\n", r, errno);
    if (r) return 1;
    bfd = open("/dev/vusd0", O_RDWR); fprintf(stderr, "open vusd0 -> %d (errno %d)\n", bfd, errno);
    if (bfd < 0) return 1;
    memset(wbuf, 0xAB, sizeof wbuf);
    if (is_read) {
        uint8_t *ub = calloc(1, 4096);
        pid_t pid = fork();
        if (pid == 0) { uint8_t rb[4096]; ssize_t n = pread(bfd, rb, sizeof rb, 0);
            fprintf(stderr, "reader: pread n=%zd errno=%d first=%02x%02x\n", n, errno, rb[0], rb[1]); _exit(0); }
        memset(&f, 0, sizeof f); r = ioctl(fd, VUSD_IOC_FETCH, &f);
        fprintf(stderr, "FETCH r=%d cookie=%u op=%u nr=%u\n", r, f.cookie, f.op, f.nr_sectors);
        memset(&cp, 0, sizeof cp); cp.cookie = f.cookie; cp.len = 4096; cp.buf = (uint64_t)(uintptr_t)ub;
        memset(ub, 0x5A, 4096); r = ioctl(fd, VUSD_IOC_COPY, &cp); fprintf(stderr, "COPY r=%d errno=%d\n", r, errno);
        memset(&c, 0, sizeof c); c.cookie = f.cookie; c.result = 0; r = ioctl(fd, VUSD_IOC_COMPLETE, &c);
        fprintf(stderr, "COMPLETE r=%d errno=%d\n", r, errno); waitpid(pid, NULL, 0);
    } else {
        pthread_t th; pthread_create(&th, NULL, writer, NULL);
        memset(&f, 0, sizeof f); r = ioctl(fd, VUSD_IOC_FETCH, &f);
        fprintf(stderr, "FETCH r=%d cookie=%u op=%u nr=%u\n", r, f.cookie, f.op, f.nr_sectors);
        { uint8_t *ub = calloc(1, 4096); memset(ub, 0xEE, 4096);
          memset(&cp, 0, sizeof cp); cp.cookie = f.cookie; cp.len = 4096; cp.buf = (uint64_t)(uintptr_t)ub;
          r = ioctl(fd, VUSD_IOC_COPY, &cp); fprintf(stderr, "COPY r=%d errno=%d ub[0]=%02x\n", r, errno, ub[0]); }
        memset(&c, 0, sizeof c); c.cookie = f.cookie; c.result = 0; r = ioctl(fd, VUSD_IOC_COMPLETE, &c);
        fprintf(stderr, "COMPLETE r=%d errno=%d\n", r, errno); pthread_join(th, NULL);
    }
    close(bfd); close(fd); return 0;
}
