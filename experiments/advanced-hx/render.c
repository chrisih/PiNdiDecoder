#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include "hdmi_output.h"
#include "drm_osd.h"

enum { width=1920, height=1080, buffers=3 };
struct buffer {
    struct drm_mode_create_dumb storage;
    uint32_t fb;
    unsigned char *data;
};
static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static void wait_until(uint64_t ns) {
    struct timespec t={ns/1000000000,ns%1000000000};
    while(clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&t,NULL)==EINTR) {}
}
static int allocate(int fd, struct buffer *b, uint32_t format) {
    b->storage.width=width;
    b->storage.height=height*3/2;
    b->storage.bpp=8;
    if(ioctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&b->storage)<0) return -1;
    struct drm_mode_map_dumb map={.handle=b->storage.handle};
    if(ioctl(fd,DRM_IOCTL_MODE_MAP_DUMB,&map)<0) return -1;
    b->data=mmap(NULL,b->storage.size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,map.offset);
    if(b->data==MAP_FAILED) return -1;
    uint32_t pitch=b->storage.pitch, handle=b->storage.handle;
    uint32_t handles[4]={handle,handle,0,0};
    uint32_t pitches[4]={pitch,pitch,0,0};
    uint32_t offsets[4]={0,pitch*height,0,0};
    if(format==DRM_FORMAT_YUV420) {
        handles[2]=handle;
        pitches[1]=pitches[2]=pitch/2;
        offsets[2]=offsets[1]+pitches[1]*height/2;
    }
    return drmModeAddFB2(fd,width,height,format,handles,pitches,offsets,&b->fb,0);
}
static void copy_wc_64b(unsigned char *dst, const unsigned char *src, size_t bytes) {
#if defined(__aarch64__)
    if((((uintptr_t)dst|(uintptr_t)src)&15u)==0 && bytes>=64) {
        size_t bulk=bytes&~(size_t)63;
        const unsigned char *s=src;
        unsigned char *d=dst;
        size_t rem=bulk;
        __asm__ volatile(
            "1:\n\t"
            "prfm pldl1strm, [%[s], #384]\n\t"
            "ldp q0, q1, [%[s]]\n\t"
            "ldp q2, q3, [%[s], #32]\n\t"
            "add %[s], %[s], #64\n\t"
            "stp q0, q1, [%[d]]\n\t"
            "stp q2, q3, [%[d], #32]\n\t"
            "add %[d], %[d], #64\n\t"
            "subs %[rem], %[rem], #64\n\t"
            "b.ne 1b\n\t"
            : [s] "+r"(s), [d] "+r"(d), [rem] "+r"(rem)
            :
            : "v0", "v1", "v2", "v3", "memory", "cc");
        if(bytes>bulk) memcpy(dst+bulk,src+bulk,bytes-bulk);
        return;
    }
#endif
    memcpy(dst,src,bytes);
}
static int upload(const unsigned char *source, struct buffer *b, uint32_t format) {
    unsigned pitch=b->storage.pitch;
    unsigned planes=format==DRM_FORMAT_NV12?2:3;
    unsigned char *dest=b->data;
    for(unsigned plane=0;plane<planes;++plane) {
        unsigned rows=plane?height/2:height;
        unsigned row_width=(plane && planes==3)?width/2:width;
        unsigned stride=(plane && planes==3)?pitch/2:pitch;
        if(stride==row_width) {
            size_t total=(size_t)row_width*rows;
            copy_wc_64b(dest,source,total);
            dest+=total;
            source+=total;
        } else {
            for(unsigned row=0;row<rows;++row) {
                copy_wc_64b(dest,source,row_width);
                dest+=stride;
                source+=row_width;
            }
        }
    }
    return 0;
}
int main(int argc,char **argv) {
    if(argc!=6 || (strcmp(argv[1],"nv12") && strcmp(argv[1],"yu12"))) {
        fputs("Usage: planar nv12|yu12 CRTC PLANE FPS_NUM FPS_DEN\n",stderr);
        return 2;
    }
    uint32_t crtc_id=strtoul(argv[2],NULL,10), plane_id=strtoul(argv[3],NULL,10);
    unsigned rate_n=strtoul(argv[4],NULL,10), rate_d=strtoul(argv[5],NULL,10);
    if(!rate_n || rate_n>120000 || !rate_d || rate_d>1001 ||
       rate_n<rate_d || rate_n>120*rate_d) {
        fputs("Invalid frame rate\n",stderr);
        return 2;
    }
    uint32_t format=!strcmp(argv[1],"nv12")?DRM_FORMAT_NV12:DRM_FORMAT_YUV420;
    struct buffer fb[buffers]={0};
    const size_t frame_size=width*height*3/2;
    unsigned char *frame=malloc(frame_size);
    PindiOsd osd={.fd=-1,.map=MAP_FAILED};
    int top=0;
    int fd=open_hdmi_output(format,&crtc_id,&plane_id,&top);
    int result=1;
    if(fd<0) {
        fputs("No compatible active HDMI output and overlay found\n",stderr);
        goto cleanup;
    }
    if(drmSetMaster(fd)!=0) { perror("acquire DRM master"); goto cleanup; }
    if(!frame) { perror("allocate input"); goto cleanup; }
    if(getenv("PINDI_HX_SERVICE")) setvbuf(stdout,NULL,_IOLBF,0);
    drmModeCrtcPtr crtc=drmModeGetCrtc(fd,crtc_id);
    if(!crtc || !crtc->mode_valid || crtc->width!=width || crtc->height!=height+2u*top ||
       (crtc->mode.flags&DRM_MODE_FLAG_INTERLACE)) {
        fputs("Active HDMI mode changed during setup\n",stderr);
        if(crtc) drmModeFreeCrtc(crtc);
        goto cleanup;
    }
    fprintf(stderr,"KMS mode clock=%u kHz, totals=%ux%u, refresh=%.3f Hz\n",crtc->mode.clock,crtc->mode.htotal,crtc->mode.vtotal,
            crtc->mode.htotal && crtc->mode.vtotal ? 1000.0*crtc->mode.clock/crtc->mode.htotal/crtc->mode.vtotal : (double)crtc->mode.vrefresh);
    pindi_osd_init(&osd,fd,crtc_id,plane_id,crtc->width,crtc->height,getenv("PINDI_OSD_SOURCE"));
    drmModeFreeCrtc(crtc);
    for(unsigned i=0;i<buffers;++i) {
        if(allocate(fd,&fb[i],format)<0) { perror("allocate KMS framebuffer"); goto cleanup; }
    }
    const uint64_t frame_ns=(uint64_t)rate_d*1000000000ULL/rate_n;
    uint64_t origin=0, previous=0;
    uint64_t frames=0, paced_frames=0;
    for(;;) {
        struct buffer *b=&fb[frames%buffers];
        const int contiguous=b->storage.pitch==width;
        unsigned char *target=contiguous?b->data:frame;
        size_t bytes=fread(target,1,frame_size,stdin);
        if(bytes!=frame_size) {
            result=bytes || ferror(stdin) || !frames;
            break;
        }
        if(!contiguous) upload(frame,b,format);
        uint64_t now=now_ns();
        if(!origin) origin=now;
        const uint64_t ticks=paced_frames++*rate_d;
        uint64_t target_ns=origin+ticks/rate_n*1000000000ULL+(ticks%rate_n)*1000000000ULL/rate_n;
        if(now>target_ns+frame_ns || target_ns>now+2*frame_ns) {
            origin=now;
            paced_frames=1;
            target_ns=now;
        }
        if(target_ns>now) wait_until(target_ns);
        uint64_t start=now_ns();
        if(drmModeSetPlane(fd,plane_id,crtc_id,b->fb,0,0,top,width,height,
                           0,0,width<<16,height<<16)<0) {
            perror("update KMS plane");
            goto cleanup;
        }
        uint64_t end=now_ns();
        pindi_osd_tick(&osd);
        printf("%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",++frames,previous?end-previous:0,end-start);
        previous=end;
    }
    fprintf(stderr,"successful_plane_updates=%" PRIu64 "\n",frames);
    drmModeSetPlane(fd,plane_id,crtc_id,0,0,0,0,0,0,0,0,0,0);
cleanup:
    if(fd>=0) {
        pindi_osd_close(&osd);
        for(unsigned i=0;i<buffers;++i) {
            if(fb[i].fb) drmModeRmFB(fd,fb[i].fb);
            if(fb[i].data && fb[i].data!=MAP_FAILED) munmap(fb[i].data,fb[i].storage.size);
            if(fb[i].storage.handle) {
                struct drm_mode_destroy_dumb destroy={.handle=fb[i].storage.handle};
                ioctl(fd,DRM_IOCTL_MODE_DESTROY_DUMB,&destroy);
            }
        }
        close(fd);
    }
    free(frame);
    return result;
}
