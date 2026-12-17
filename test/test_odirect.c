#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <sys/wait.h>
#include "../kmod/uapi/vusd_uapi.h"
#define LOG(...) do{ fprintf(stderr, __VA_ARGS__); fflush(stderr);}while(0)
int main(void){
    int fd=open("/dev/vusd",O_RDWR); if(fd<0){perror("open");return 1;}
    struct vusd_attach a={.slot=0,.readonly=0,.capacity=64};
    if(ioctl(fd,VUSD_IOC_ATTACH,&a)){perror("attach");return 1;}
    int bfd=open("/dev/vusd0",O_RDWR|O_DIRECT); LOG("bfd=%d errno=%d\n",bfd,errno);
    uint8_t *buf; posix_memalign((void**)&buf, 4096, 4096); memset(buf,0xAB,4096);
    pid_t p=fork();
    if(p==0){ ssize_t n=pwrite(bfd,buf,4096,0); LOG("child write n=%zd errno=%d\n",n,errno); _exit(0);}
    struct vusd_fetch f; memset(&f,0,sizeof f);
    if(ioctl(fd,VUSD_IOC_FETCH,&f)){perror("fetch");return 1;}
    LOG("FETCH cookie=%u op=%u nr=%u\n", f.cookie, f.op, f.nr_sectors);
    uint8_t *ub=calloc(1,4096); memset(ub,0xEE,4096);
    struct vusd_copy cp={.cookie=f.cookie,.len=4096,.buf=(uint64_t)(uintptr_t)ub};
    int r=ioctl(fd,VUSD_IOC_COPY,&cp); LOG("COPY r=%d errno=%d ub0=%02x\n",r,errno,ub[0]);
    struct vusd_complete c={.cookie=f.cookie,.result=0}; r=ioctl(fd,VUSD_IOC_COMPLETE,&c); LOG("COMPLETE r=%d errno=%d\n",r,errno);
    waitpid(p,NULL,0);
    memset(buf,0,4096); LOG("pread...\n");
    ssize_t n=pread(bfd,buf,4096,0); LOG("pread n=%zd first=%02x%02x\n",n,buf[0],buf[1]);
    LOG("done\n");
    return 0;
}
