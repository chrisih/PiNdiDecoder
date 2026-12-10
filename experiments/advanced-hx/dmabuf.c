#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "rt_priority.h"

enum { width=1920, height=1080 };
static uint32_t plane_id, crtc_id;
static unsigned rate_n, rate_d;
static int (*system_ioctl)(int,unsigned long,...);
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t present_cv=PTHREAD_COND_INITIALIZER;
static pthread_once_t resolve_once=PTHREAD_ONCE_INIT;
static pthread_t presenter_thread;
static int presenter_running, presenter_stop;
static int drm=-1, decoder=-1, active=-1, queued_slot=-1;
static unsigned crtc_index, imported_count;
static uint64_t frames, segment_frames, dropped_stale;
static uint64_t origin, last_update;
static struct {
    uint32_t handle, fb;
    int dmabuf_refs;
    int ffmpeg_released;
    struct v4l2_buffer saved_buf;
    struct v4l2_plane saved_planes[VIDEO_MAX_PLANES];
} slots[VIDEO_MAX_FRAME];
static struct v4l2_pix_format_mplane layout;

static void fail(const char *where) {
    perror(where);
    _Exit(3);
}
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec*1000000000+ts.tv_nsec;
}
static void wait_until(uint64_t ns) {
    struct timespec ts={ns/1000000000,ns%1000000000};
    while(clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&ts,NULL)==EINTR) {}
}
static void wait_vblank(void) {
    drmVBlank vb={0};
    vb.request.type=(drmVBlankSeqType)(DRM_VBLANK_RELATIVE |
                           (crtc_index<<DRM_VBLANK_HIGH_CRTC_SHIFT));
    vb.request.sequence=1;
    int rc;
    do { rc=drmWaitVBlank(drm,&vb); } while(rc && errno==EINTR);
    if(rc) fail("wait for CRTC vblank");
}
static int find_output(int fd, uint32_t format, uint32_t *crtc_id,
                       uint32_t *plane_id) {
    drmModeRes *resources=drmModeGetResources(fd);
    if(!resources) return -1;
    unsigned index=0;
    for(int i=0;i<resources->count_connectors && !*crtc_id;++i) {
        drmModeConnector *connector=drmModeGetConnectorCurrent(fd,resources->connectors[i]);
        if(!connector) continue;
        if(connector->connector_type==DRM_MODE_CONNECTOR_HDMIA &&
           connector->connection==DRM_MODE_CONNECTED && connector->encoder_id) {
            drmModeEncoder *encoder=drmModeGetEncoder(fd,connector->encoder_id);
            if(encoder) {
                for(int j=0;j<resources->count_crtcs && j<32;++j) {
                    if(resources->crtcs[j]==encoder->crtc_id) {
                        *crtc_id=encoder->crtc_id;
                        index=(unsigned)j;
                        break;
                    }
                }
                drmModeFreeEncoder(encoder);
            }
        }
        drmModeFreeConnector(connector);
    }
    drmModeFreeResources(resources);
    if(!*crtc_id) return -1;
    drmModePlaneRes *planes=drmModeGetPlaneResources(fd);
    if(!planes) return -1;
    for(uint32_t i=0;i<planes->count_planes && !*plane_id;++i) {
        drmModePlane *plane=drmModeGetPlane(fd,planes->planes[i]);
        if(!plane) continue;
        if(plane->possible_crtcs&(1u<<index)) {
            for(uint32_t j=0;j<plane->count_formats;++j) {
                if(plane->formats[j]==format) {
                    *plane_id=plane->plane_id;
                    break;
                }
            }
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(planes);
    return *plane_id?0:-1;
}

static int atomic_enabled;
static uint32_t fb_property, crtc_property, fence_property;
static uint32_t geometry_properties[8];
static const char *geometry_names[]={"CRTC_X","CRTC_Y","CRTC_W","CRTC_H","SRC_X","SRC_Y","SRC_W","SRC_H"};
static const uint32_t geometry_values[]={0,0,width,height,0,0,width<<16,height<<16};

static uint32_t property_id(int fd,uint32_t object,uint32_t type,const char *name) {
    drmModeObjectPropertiesPtr props=drmModeObjectGetProperties(fd,object,type);
    if(!props) return 0;
    uint32_t id=0;
    for(uint32_t i=0;i<props->count_props && !id;++i) {
        drmModePropertyPtr p=drmModeGetProperty(fd,props->props[i]);
        if(p) {
            if(strcmp(p->name,name)==0) id=p->prop_id;
            drmModeFreeProperty(p);
        }
    }
    drmModeFreeObjectProperties(props);
    return id;
}

static int atomic_setup(void) {
    if(drmSetClientCap(drm,DRM_CLIENT_CAP_ATOMIC,1)<0) return 0;
    fb_property=property_id(drm,plane_id,DRM_MODE_OBJECT_PLANE,"FB_ID");
    crtc_property=property_id(drm,plane_id,DRM_MODE_OBJECT_PLANE,"CRTC_ID");
    fence_property=property_id(drm,crtc_id,DRM_MODE_OBJECT_CRTC,"OUT_FENCE_PTR");
    if(!fb_property || !crtc_property || !fence_property) return 0;
    for(unsigned i=0;i<8;++i) {
        geometry_properties[i]=property_id(drm,plane_id,DRM_MODE_OBJECT_PLANE,geometry_names[i]);
        if(!geometry_properties[i]) return 0;
    }
    return 1;
}
static void prop(drmModeAtomicReqPtr req,uint32_t object,uint32_t id,uint64_t value) {
    if(drmModeAtomicAddProperty(req,object,id,value)<0) fail("add DRM atomic property");
}
static void atomic_present(uint32_t fb) {
    drmModeAtomicReqPtr req=drmModeAtomicAlloc();
    if(!req) fail("allocate KMS request");
    int fence=-1;
    prop(req,plane_id,fb_property,fb);
    prop(req,plane_id,crtc_property,crtc_id);
    for(unsigned i=0;i<8;++i) prop(req,plane_id,geometry_properties[i],geometry_values[i]);
    prop(req,crtc_id,fence_property,(uintptr_t)&fence);
    if(drmModeAtomicCommit(drm,req,DRM_MODE_ATOMIC_NONBLOCK,NULL)<0) fail("commit frame with fence");
    drmModeAtomicFree(req);
    if(fence<0) { errno=EIO; fail("DRM did not return an out-fence"); }
    struct pollfd fd={.fd=fence,.events=POLLIN};
    int ready;
    do { ready=poll(&fd,1,1000); } while(ready<0 && errno==EINTR);
    if(ready<=0 || !(fd.revents&POLLIN)) {
        if(ready==0) errno=ETIMEDOUT;
        if(ready>0) errno=EIO;
        fail("wait for scanout fence");
    }
    close(fence);
}

static void *presenter_loop(void *unused);

static void initialize(int fd,const struct v4l2_buffer *b) {
    const char *num=getenv("PINDI_DMABUF_RATE_NUM"), *den=getenv("PINDI_DMABUF_RATE_DEN");
    rate_n=num?strtoul(num,NULL,10):0;
    rate_d=den?strtoul(den,NULL,10):0;
    if(!rate_n || rate_n>120000 || !rate_d || rate_d>1001 ||
       rate_n<rate_d || rate_n>120*rate_d) {
        errno=EINVAL;
        fail("invalid DMA-BUF cadence");
    }
    struct v4l2_format f={.type=b->type};
    if(system_ioctl(fd,VIDIOC_G_FMT,&f)<0) fail("query decoder format");
    layout=f.fmt.pix_mp;
    if(layout.pixelformat!=V4L2_PIX_FMT_NV12 || layout.num_planes!=1 ||
       layout.width<width || layout.height<height ||
       layout.plane_fmt[0].bytesperline<layout.width) {
        errno=EINVAL;
        fail("unsupported decoder buffer layout");
    }
    struct v4l2_selection crop={.type=V4L2_BUF_TYPE_VIDEO_CAPTURE,.target=V4L2_SEL_TGT_COMPOSE};
    if(system_ioctl(fd,VIDIOC_G_SELECTION,&crop)<0) fail("query decoder crop");
    if(crop.r.left || crop.r.top || crop.r.width!=width || crop.r.height!=height) {
        errno=EINVAL;
        fail("unsupported decoder crop");
    }
    drm=open("/dev/dri/card0",O_RDWR|O_CLOEXEC);
    if(drm<0) fail("open KMS");
    crtc_id=plane_id=0;
    if(find_output(drm,DRM_FORMAT_NV12,&crtc_id,&plane_id)<0) {
        errno=ENODEV;
        fail("find active HDMI NV12 plane");
    }
    drmModeCrtcPtr crtc=drmModeGetCrtc(drm,crtc_id);
    if(!crtc || !crtc->mode_valid || crtc->width!=width || crtc->height!=height ||
       (crtc->mode.flags&DRM_MODE_FLAG_INTERLACE)) {
        errno=ENODEV;
        fail("active HDMI is not progressive 1080p");
    }
    fprintf(stderr,"DMABUF HDMI mode %ux%u %.3f Hz\n",crtc->width,crtc->height,
            crtc->mode.htotal && crtc->mode.vtotal ?
            1000.0*crtc->mode.clock/crtc->mode.htotal/crtc->mode.vtotal : (double)crtc->mode.vrefresh);
    drmModeFreeCrtc(crtc);
    drmModeRes *resources=drmModeGetResources(drm);
    if(!resources) fail("get KMS resources");
    int i=0;
    while(i<resources->count_crtcs && resources->crtcs[i]!=crtc_id) ++i;
    if(i==resources->count_crtcs || i>=32) { errno=ENODEV; fail("find KMS CRTC"); }
    crtc_index=(unsigned)i;
    drmModeFreeResources(resources);
    const char *atomic_setting=getenv("PINDI_DMABUF_ATOMIC");
    atomic_enabled=(!atomic_setting || strcmp(atomic_setting,"0")!=0) && atomic_setup();
    fprintf(stderr,"DMABUF presentation=%s (async mailbox)\n",atomic_enabled?"atomic fence":"legacy vblank");
    decoder=fd;
    presenter_stop=0;
    if(pthread_create(&presenter_thread,NULL,presenter_loop,NULL)!=0) fail("start presenter thread");
    presenter_running=1;
    fprintf(stderr,"DMABUF mode NV12 %ux%u stride=%u\n",layout.width,layout.height,
            layout.plane_fmt[0].bytesperline);
}
static void import_frame(int fd,const struct v4l2_buffer *b) {
    unsigned i=b->index;
    uint32_t pitch=layout.plane_fmt[0].bytesperline;
    uint32_t offset=b->m.planes[0].data_offset;
    uint64_t uv=(uint64_t)offset+(uint64_t)pitch*layout.height;
    if(uv>UINT32_MAX || uv+(uint64_t)pitch*(layout.height/2)>b->m.planes[0].length) {
        errno=EINVAL;
        fail("invalid NV12 offsets");
    }
    struct v4l2_exportbuffer exp={.type=b->type,.index=i,.plane=0,.flags=O_CLOEXEC};
    if(system_ioctl(fd,VIDIOC_EXPBUF,&exp)<0) fail("export capture DMA-BUF");
    if(drmPrimeFDToHandle(drm,exp.fd,&slots[i].handle)<0) fail("import capture DMA-BUF");
    close(exp.fd);
    uint32_t handles[4]={slots[i].handle,slots[i].handle};
    uint32_t pitches[4]={pitch,pitch};
    uint32_t offsets[4]={offset,(uint32_t)uv};
    if(drmModeAddFB2(drm,layout.width,layout.height,DRM_FORMAT_NV12,handles,pitches,offsets,&slots[i].fb,0)<0)
        fail("create imported framebuffer");
    ++imported_count;
}
static void release_slot_locked(int idx) {
    if(idx<0 || idx>=VIDEO_MAX_FRAME) return;
    slots[idx].dmabuf_refs=0;
    if(slots[idx].ffmpeg_released) {
        slots[idx].ffmpeg_released=0;
        if(decoder>=0 && system_ioctl(decoder,VIDIOC_QBUF,&slots[idx].saved_buf)<0)
            fail("return retired capture buffer");
    }
}
static void *presenter_loop(void *unused) {
    (void)unused;
    pindi_rt_presentation_thread("[dmabuf]");
    const uint64_t frame_ns=(uint64_t)rate_d*1000000000ULL/rate_n;
    pthread_mutex_lock(&lock);
    for(;;) {
        while(queued_slot<0 && !presenter_stop)
            pthread_cond_wait(&present_cv,&lock);
        if(presenter_stop) break;
        int next=queued_slot;
        queued_slot=-1;
        uint32_t fb=slots[next].fb;
        pthread_mutex_unlock(&lock);

        uint64_t start;
        if(atomic_enabled) {
            start=now_ns();
            atomic_present(fb);
        } else {
            uint64_t now=now_ns();
            if(!origin) origin=now;
            uint64_t ticks=segment_frames++*rate_d;
            uint64_t target=origin+ticks/rate_n*1000000000ULL+(ticks%rate_n)*1000000000ULL/rate_n;
            if(now>target+frame_ns || target>now+2*frame_ns) {
                origin=now;
                segment_frames=1;
                target=now;
            }
            if(target>now) wait_until(target);
            start=now_ns();
            if(drmModeSetPlane(drm,plane_id,crtc_id,fb,0,0,0,width,height,
                               0,0,width<<16,height<<16)<0) fail("update imported plane");
            wait_vblank();
        }
        uint64_t end=now_ns();

        pthread_mutex_lock(&lock);
        if(active>=0) release_slot_locked(active);
        active=next;
        fprintf(stderr,"DMABUF,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",++frames,
                last_update?end-last_update:0,end-start);
        last_update=end;
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}
static void enqueue_present(int fd,const struct v4l2_buffer *b) {
    if(decoder==-1) initialize(fd,b);
    if(decoder!=fd) return;
    if(b->index>=VIDEO_MAX_FRAME || !b->m.planes || !b->length || slots[b->index].dmabuf_refs) {
        errno=EINVAL;
        fail("invalid or still-presented buffer returned by decoder");
    }
    if(!slots[b->index].fb) import_frame(fd,b);
    slots[b->index].dmabuf_refs=1;
    slots[b->index].ffmpeg_released=0;
    if(queued_slot>=0) {
        release_slot_locked(queued_slot);
        ++dropped_stale;
    }
    queued_slot=(int)b->index;
    pthread_cond_signal(&present_cv);
}
static void shutdown_plane_unlocked(int expected_fd) {
    pthread_mutex_lock(&lock);
    if(drm<0 || (expected_fd>=0 && decoder!=expected_fd)) {
        pthread_mutex_unlock(&lock);
        return;
    }
    if(presenter_running) {
        presenter_stop=1;
        pthread_cond_signal(&present_cv);
        pthread_mutex_unlock(&lock);
        pthread_join(presenter_thread,NULL);
        pthread_mutex_lock(&lock);
        presenter_running=0;
        presenter_stop=0;
    }
    queued_slot=-1;
    active=-1;
    if(drmModeSetPlane(drm,plane_id,crtc_id,0,0,0,0,0,0,0,0,0,0)==0) wait_vblank();
    for(unsigned i=0;i<VIDEO_MAX_FRAME;++i) {
        if(slots[i].fb) drmModeRmFB(drm,slots[i].fb);
        if(slots[i].handle) {
            struct drm_gem_close g={.handle=slots[i].handle};
            system_ioctl(drm,DRM_IOCTL_GEM_CLOSE,&g);
        }
    }
    close(drm);
    memset(slots,0,sizeof(slots));
    origin=0;
    segment_frames=0;
    drm=decoder=-1;
    fprintf(stderr,"DMABUF presented=%" PRIu64 " unique_imports=%u dropped_stale=%" PRIu64 "\n",
            frames,imported_count,dropped_stale);
    pthread_mutex_unlock(&lock);
}
static void at_exit(void) __attribute__((destructor));
static void at_exit(void) { shutdown_plane_unlocked(-1); }

static void resolve_ioctl(void) {
    system_ioctl=dlsym(RTLD_NEXT,"ioctl");
    if(!system_ioctl) {
        fputs("cannot resolve libc ioctl\n",stderr);
        _Exit(3);
    }
}

int ioctl(int fd,unsigned long request,void *arg) {
    pthread_once(&resolve_once,resolve_ioctl);
    if(request==VIDIOC_QBUF && arg) {
        const struct v4l2_buffer *b=arg;
        pthread_mutex_lock(&lock);
        if(fd==decoder && b->type==V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE &&
           b->index<VIDEO_MAX_FRAME && slots[b->index].dmabuf_refs>0) {
            if(slots[b->index].ffmpeg_released || !b->m.planes || !b->length || b->length>VIDEO_MAX_PLANES) {
                errno=EINVAL;
                fail("duplicate or invalid retained buffer");
            }
            slots[b->index].saved_buf=*b;
            memcpy(slots[b->index].saved_planes,b->m.planes,b->length*sizeof(struct v4l2_plane));
            slots[b->index].saved_buf.m.planes=slots[b->index].saved_planes;
            slots[b->index].ffmpeg_released=1;
            pthread_mutex_unlock(&lock);
            return 0;
        }
        pthread_mutex_unlock(&lock);
    }
    if(arg && ((request==VIDIOC_STREAMOFF && *(const unsigned*)arg==V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) ||
       (request==VIDIOC_REQBUFS &&
        ((const struct v4l2_requestbuffers*)arg)->type==V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE &&
        ((const struct v4l2_requestbuffers*)arg)->count==0))) {
        shutdown_plane_unlocked(fd);
    }
    int rc=system_ioctl(fd,request,arg);
    int saved=errno;
    if(rc==0 && request==VIDIOC_DQBUF && arg) {
        const struct v4l2_buffer *b=arg;
        if(b->type==V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && b->memory==V4L2_MEMORY_MMAP &&
           !(b->flags&V4L2_BUF_FLAG_ERROR) && b->length && b->m.planes && b->m.planes[0].bytesused) {
            pthread_mutex_lock(&lock);
            enqueue_present(fd,b);
            pthread_mutex_unlock(&lock);
        }
    }
    errno=saved;
    return rc;
}
