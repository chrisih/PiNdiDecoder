#pragma once
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include "uyvy_output.hpp"
#include <stdexcept>
#include <string>
#include <iostream>

class Display {
    int fd=-1;
    uint32_t connector=0, crtc=0, plane=0;
    drmModeModeInfo mode{};
    drmModeCrtc* saved=nullptr;
    struct Buffer { uint32_t handle=0, pitch=0, fb=0; uint64_t size=0; void* data=MAP_FAILED; } buffers[2];
    unsigned next=0;
    unsigned crtcIndex=0;
    uint32_t pixelFormat=DRM_FORMAT_UYVY;
    uint32_t width=0,height=0;
    bool modeset=false;
    const bool cachedConnectorStatus = [] {
        const char* value = std::getenv("PINDI_CACHED_HDMI_STATUS");
        // Cached status is the default; explicitly set 0 to force active probing.
        return !value || std::strcmp(value, "0") != 0;
    }();
    static void require(bool ok,const char* msg) { if(!ok) throw std::runtime_error(msg); }
    void allocate(Buffer& b,uint32_t w,uint32_t h,uint32_t format,uint32_t bpp) {
        drm_mode_create_dumb c{}; c.width=w;c.height=format==DRM_FORMAT_NV16?h*2:h;c.bpp=bpp;
        require(drmIoctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&c)==0,"CREATE_DUMB failed");
        b.handle=c.handle;b.pitch=c.pitch;b.size=c.size;
        uint32_t handles[4]={b.handle}, pitches[4]={b.pitch}, offsets[4]={};
        if(format==DRM_FORMAT_NV16){handles[1]=b.handle;pitches[1]=b.pitch;offsets[1]=b.pitch*h;}
        require(drmModeAddFB2(fd,w,h,format,handles,pitches,offsets,&b.fb,0)==0,"AddFB2 failed");
        drm_mode_map_dumb m{};m.handle=b.handle;
        require(drmIoctl(fd,DRM_IOCTL_MODE_MAP_DUMB,&m)==0,"MAP_DUMB failed");
        b.data=mmap(nullptr,b.size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,m.offset);
        require(b.data!=MAP_FAILED,"mmap failed");
        std::memset(b.data,0,b.size);
    }
    Buffer background;
    void release(Buffer& b) {
        if(b.data!=MAP_FAILED) munmap(b.data,b.size);
        if(b.fb) drmModeRmFB(fd,b.fb);
        if(b.handle){drm_mode_destroy_dumb d{};d.handle=b.handle;drmIoctl(fd,DRM_IOCTL_MODE_DESTROY_DUMB,&d);}
        b=Buffer{};
    }
    void cleanup() {
        if(fd<0)return;
        if(plane && modeset) drmModeSetPlane(fd,plane,crtc,0,0,0,0,0,0,0,0,0,0);
        if(saved && modeset) drmModeSetCrtc(fd,saved->crtc_id,saved->buffer_id,saved->x,saved->y,&connector,1,saved->mode_valid?&saved->mode:nullptr);
        for(auto& b:buffers) release(b);
        release(background);
        if(saved) drmModeFreeCrtc(saved);
        close(fd);fd=-1;
    }
public:
    Display(uint32_t w,uint32_t h):width(w),height(h) {
        try {
            for(int i=0;i<8 && fd<0;++i){
                std::string path="/dev/dri/card"+std::to_string(i);
                int candidate=open(path.c_str(),O_RDWR|O_CLOEXEC);
                if(candidate<0)continue;
                auto* r=drmModeGetResources(candidate);
                if(r){
                    for(int j=0;j<r->count_connectors && !connector;++j){
                        auto* c=drmModeGetConnector(candidate,r->connectors[j]);
                        if(!c)continue;
                        if(c->connection==DRM_MODE_CONNECTED && c->count_modes && (c->connector_type==DRM_MODE_CONNECTOR_HDMIA || c->connector_type==DRM_MODE_CONNECTOR_HDMIB)){
                            for(int k=0;k<c->count_encoders && !connector;++k){
                                auto* e=drmModeGetEncoder(candidate,c->encoders[k]);
                                if(!e)continue;
                                for(int n=0;n<r->count_crtcs && n<32;++n)if(e->possible_crtcs&(1u<<n)){
                                    connector=c->connector_id;crtc=r->crtcs[n];mode=c->modes[0];
                                    for(int m=0;m<c->count_modes;++m)if(c->modes[m].hdisplay==1920 && c->modes[m].vdisplay==1080 && c->modes[m].vrefresh>=50){mode=c->modes[m];break;}
                                    break;
                                }
                                drmModeFreeEncoder(e);
                            }
                        }
                        drmModeFreeConnector(c);
                    }
                    drmModeFreeResources(r);
                }
                if(connector)fd=candidate;else close(candidate);
            }
            require(fd>=0,"No connected HDMI DRM card (check cable and permissions)");
            require(drmSetMaster(fd)==0,"Cannot acquire DRM master; stop desktop/compositor");
            saved=drmModeGetCrtc(fd,crtc);
            auto* r=drmModeGetResources(fd);
            require(r!=nullptr,"DRM resources unavailable");
            int index=0;while(index<r->count_crtcs && r->crtcs[index]!=crtc)++index;
            drmModeFreeResources(r);
            require(index<32,"Invalid CRTC index");
            crtcIndex=static_cast<unsigned>(index);
            auto* p=drmModeGetPlaneResources(fd);
            require(p!=nullptr,"No DRM planes");
            for(uint32_t format : {DRM_FORMAT_UYVY, DRM_FORMAT_YUYV, DRM_FORMAT_YVYU, DRM_FORMAT_VYUY, DRM_FORMAT_NV16}) {
            for(uint32_t i=0;i<p->count_planes && !plane;++i){
                auto* q=drmModeGetPlane(fd,p->planes[i]);
                if(!q)continue;
                if(q->possible_crtcs&(1u<<index))for(uint32_t j=0;j<q->count_formats;++j)if(q->formats[j]==format){plane=q->plane_id;pixelFormat=format;break;}
                drmModeFreePlane(q);
            }
                        if(plane)break;
            }
            drmModeFreePlaneResources(p);
            require(plane!=0,"No compatible YUV422 overlay plane available; inspect modetest -M vc4 -p");
            allocate(background,mode.hdisplay,mode.vdisplay,DRM_FORMAT_XRGB8888,32);
            for(auto& b:buffers)allocate(b,w,h,pixelFormat,pixelFormat==DRM_FORMAT_NV16?8:16);
            require(drmModeSetCrtc(fd,crtc,background.fb,0,0,&connector,1,&mode)==0,"HDMI modeset failed");
            modeset=true;
            std::cerr<<"HDMI "<<mode.hdisplay<<"x"<<mode.vdisplay<<" @ "<<mode.vrefresh<<" Hz, YUV plane "<<plane<<" format "<<pixelFormat<<"\n";
        }catch(...){cleanup();throw;}
    }
    ~Display(){cleanup();}
    Display(const Display&)=delete;
    Display& operator=(const Display&)=delete;
    bool connected() const {
        auto* c = cachedConnectorStatus
            ? drmModeGetConnectorCurrent(fd, connector)
            : drmModeGetConnector(fd, connector);
        if(!c) return false;
        bool ok=c->connection==DRM_MODE_CONNECTED && c->count_modes>0;
        drmModeFreeConnector(c);
        return ok;
    }
    void show(const uint8_t* data,int stride,uint32_t w,uint32_t h){
        require(data && w==width && h==height && stride>=int(w*2),"Video format/size changed or invalid stride");
        auto& b=buffers[next];
        auto* pixels = static_cast<uint8_t*>(b.data);
        using uyvy_output::Packed;
        if (pixelFormat == DRM_FORMAT_YUYV) {
            uyvy_output::copy_packed<Packed::yuyv>(data,pixels,w,h,stride,b.pitch);
        } else if (pixelFormat == DRM_FORMAT_YVYU) {
            uyvy_output::copy_packed<Packed::yvyu>(data,pixels,w,h,stride,b.pitch);
        } else if (pixelFormat == DRM_FORMAT_VYUY) {
            uyvy_output::copy_packed<Packed::vyuy>(data,pixels,w,h,stride,b.pitch);
        } else {
            for(uint32_t y=0;y<h;++y){
                auto* dst=pixels+y*b.pitch;
                const auto* src=data+y*stride;
                if(pixelFormat==DRM_FORMAT_NV16){
                    auto* uv=dst+static_cast<size_t>(b.pitch)*h;
                    uint32_t x=0;
                    for(;x+16<=w;x+=16){
                        auto v=vld2q_u8(src+2*x);
                        vst1q_u8(uv+x,v.val[0]);
                        vst1q_u8(dst+x,v.val[1]);
                    }
                    for(;x<w;++x){uv[x]=src[2*x];dst[x]=src[2*x+1];}
                }
                else std::memcpy(dst,src,w*2);
            }
        }
        require(drmModeSetPlane(fd,plane,crtc,b.fb,0,0,0,mode.hdisplay,mode.vdisplay,0,0,w<<16,h<<16)==0,"UYVY plane update failed");
        drmVBlank v{};v.request.type=static_cast<drmVBlankSeqType>(DRM_VBLANK_RELATIVE | (crtcIndex << DRM_VBLANK_HIGH_CRTC_SHIFT));v.request.sequence=1;
        int rc;
        do { rc=drmWaitVBlank(fd,&v); } while(rc!=0 && errno==EINTR);
        if(rc!=0) throw std::runtime_error("Vblank wait failed on CRTC index "+std::to_string(crtcIndex)+": "+std::strerror(errno));
        next^=1;
    }
};
