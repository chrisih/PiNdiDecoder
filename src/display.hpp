#pragma once
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <tuple>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include "fast_copy.hpp"
#include "uyvy_output.hpp"
#include "drm_osd.h"
#include <stdexcept>
#include <string>
#include <iostream>

class PlaneUpdateError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class Display {
    int fd=-1;
    uint32_t connector=0, crtc=0, plane=0;
    drmModeModeInfo mode{};
    drmModeCrtc* saved=nullptr;
    struct Buffer { uint32_t handle=0, pitch=0, fb=0; uint64_t size=0; void* data=MAP_FAILED; };
    std::vector<Buffer> buffers;
    unsigned next=0;
    unsigned crtcIndex=0;
    uint32_t pixelFormat=DRM_FORMAT_UYVY;
    uint32_t width=0,height=0;
    bool modeset=false, blockingPlaneUpdate=false;
    bool planar=false;
    uint32_t paddedHeight=0;
    PindiOsd osd{};
    static double refresh(const drmModeModeInfo& m) {
        return m.htotal && m.vtotal ? 1000.0*m.clock/m.htotal/m.vtotal : m.vrefresh;
    }
    // Optional PINDI_HDMI_REFRESH (for example 30 or 60) selects the HDMI refresh for latency tests.
    static double preferredRefresh() {
        static const double value=[] {
            const char* setting=std::getenv("PINDI_HDMI_REFRESH");
            const double hz=setting?std::strtod(setting,nullptr):0;
            return std::isfinite(hz) && hz>=20 && hz<=120 ? hz : 0.0;
        }();
        return value;
    }
    static auto modeScore(const drmModeModeInfo& m,double fps) {
        const double hz=refresh(m);
        const bool progressive=!(m.flags&(DRM_MODE_FLAG_INTERLACE|DRM_MODE_FLAG_DBLSCAN));
        const int size=m.hdisplay==1920 && m.vdisplay==1080 ? 0 :
            m.hdisplay==1280 && m.vdisplay==720 ? 1 :
            m.hdisplay<=1920 && m.vdisplay<=1080 ? 2 : 3;
        const double multiple=std::max(1.0,std::round(hz/fps));
        const double preferred=preferredRefresh();
        const bool missesPreference=preferred>0 && std::abs(hz-preferred)>0.5;
        const bool cadenceMismatch=std::abs(hz-multiple*fps)>0.12;
        const bool lowRefresh=preferred<=0 && hz+0.5<50.0;
        return std::make_tuple(!progressive,size,hz+0.12<fps,missesPreference,
                               cadenceMismatch,lowRefresh,
                               -int(m.hdisplay)*int(m.vdisplay),std::abs(hz-multiple*fps),-hz);
    }
    const bool cachedConnectorStatus = [] {
        const char* value = std::getenv("PINDI_CACHED_HDMI_STATUS");
        // Cached status is the default; explicitly set 0 to force active probing.
        return !value || std::strcmp(value, "0") != 0;
    }();
    static void require(bool ok,const char* msg) { if(!ok) throw std::runtime_error(msg); }
    void allocate(Buffer& b,uint32_t w,uint32_t h,uint32_t format,uint32_t bpp) {
        const uint32_t chromaRows=format==DRM_FORMAT_YUV420?(paddedHeight+1)/2:paddedHeight;
        drm_mode_create_dumb c{};
        c.width=w;
        c.height=format==DRM_FORMAT_YUV422?paddedHeight*2:
                 format==DRM_FORMAT_YUV420?paddedHeight+chromaRows:
                 format==DRM_FORMAT_NV16?h*2:h;
        c.bpp=bpp;
        require(drmIoctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&c)==0,"CREATE_DUMB failed");
        b.handle=c.handle;b.pitch=c.pitch;b.size=c.size;
        uint32_t handles[4]={b.handle}, pitches[4]={b.pitch}, offsets[4]={};
        if(format==DRM_FORMAT_YUV422 || format==DRM_FORMAT_YUV420) {
            handles[1]=handles[2]=b.handle;
            pitches[1]=pitches[2]=b.pitch/2;
            offsets[1]=b.pitch*paddedHeight;
            offsets[2]=offsets[1]+pitches[1]*chromaRows;
        }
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
        pindi_osd_close(&osd);
        if(plane && modeset) drmModeSetPlane(fd,plane,crtc,0,0,0,0,0,0,0,0,0,0);
        if(saved && modeset) drmModeSetCrtc(fd,saved->crtc_id,saved->buffer_id,saved->x,saved->y,&connector,1,saved->mode_valid?&saved->mode:nullptr);
        for(auto& b:buffers) release(b);
        release(background);
        if(saved) drmModeFreeCrtc(saved);
        close(fd);fd=-1;
    }
public:
    Display(uint32_t w,uint32_t h,int rateN,int rateD,uint32_t padded=0,
            uint32_t planarFmt=DRM_FORMAT_YUV422,size_t planarBuffers=8)
        :buffers(padded?std::max<size_t>(2,planarBuffers):2),width(w),height(h),planar(padded!=0),paddedHeight(padded) {
        pindi_osd_reset(&osd);
        const double fps=rateN>0 && rateD>0 ? double(rateN)/rateD : 60.0;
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
                                    for(int m=1;m<c->count_modes;++m)
                                        if(modeScore(c->modes[m],fps)<modeScore(mode,fps)) mode=c->modes[m];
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
            if(auto* version=drmGetVersion(fd)) {
                blockingPlaneUpdate=std::string(version->name,version->name_len)=="vc4";
                drmFreeVersion(version);
            }
            saved=drmModeGetCrtc(fd,crtc);
            auto* r=drmModeGetResources(fd);
            require(r!=nullptr,"DRM resources unavailable");
            int index=0;while(index<r->count_crtcs && r->crtcs[index]!=crtc)++index;
            drmModeFreeResources(r);
            require(index<32,"Invalid CRTC index");
            crtcIndex=static_cast<unsigned>(index);
            auto* p=drmModeGetPlaneResources(fd);
            require(p!=nullptr,"No DRM planes");
            const std::vector<uint32_t> candidates = planar
                ? std::vector<uint32_t>{planarFmt}
                : std::vector<uint32_t>{DRM_FORMAT_UYVY, DRM_FORMAT_YUYV, DRM_FORMAT_YVYU, DRM_FORMAT_VYUY, DRM_FORMAT_NV16};
            for(uint32_t format : candidates) {
            for(uint32_t i=0;i<p->count_planes && !plane;++i){
                auto* q=drmModeGetPlane(fd,p->planes[i]);
                if(!q)continue;
                if(q->possible_crtcs&(1u<<index))for(uint32_t j=0;j<q->count_formats;++j)if(q->formats[j]==format){plane=q->plane_id;pixelFormat=format;break;}
                drmModeFreePlane(q);
            }
                        if(plane)break;
            }
            drmModeFreePlaneResources(p);
            require(plane!=0,"No compatible YUV overlay plane available; inspect modetest -M vc4 -p");
            allocate(background,mode.hdisplay,mode.vdisplay,DRM_FORMAT_XRGB8888,32);
            for(auto& b:buffers)allocate(b,w,h,pixelFormat,(pixelFormat==DRM_FORMAT_NV16 || planar)?8:16);
            require(drmModeSetCrtc(fd,crtc,background.fb,0,0,&connector,1,&mode)==0,"HDMI modeset failed");
            modeset=true;
            std::cerr<<"HDMI "<<mode.hdisplay<<"x"<<mode.vdisplay<<" @ "<<refresh(mode)<<" Hz, YUV plane "<<plane<<" format "<<pixelFormat<<"\n";
            pindi_osd_init(&osd,fd,crtc,plane,mode.hdisplay,mode.vdisplay,std::getenv("PINDI_OSD_SOURCE"));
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
    void resize(uint32_t w,uint32_t h) {
        if(w==width && h==height) return;
        require(drmModeSetPlane(fd,plane,crtc,0,0,0,0,0,0,0,0,0,0)==0,"Cannot release old video buffers");
        for(auto& buffer:buffers) release(buffer);
        for(auto& buffer:buffers) allocate(buffer,w,h,pixelFormat,(pixelFormat==DRM_FORMAT_NV16 || planar)?8:16);
        width=w;height=h;next=0;
    }
    size_t bufferCount() const { return buffers.size(); }
    void planes(unsigned index,uint8_t** data,int* lines) {
        auto& b=buffers.at(index);
        const uint32_t chromaRows=pixelFormat==DRM_FORMAT_YUV420?(paddedHeight+1)/2:paddedHeight;
        data[0]=static_cast<uint8_t*>(b.data);
        data[1]=data[0]+static_cast<size_t>(b.pitch)*paddedHeight;
        data[2]=data[1]+static_cast<size_t>(b.pitch/2)*chromaRows;
        lines[0]=b.pitch;
        lines[1]=lines[2]=b.pitch/2;
    }
    void copyPlanar(unsigned index,const uint8_t* const* srcData,const int* srcLines,uint32_t w,uint32_t h) {
        uint8_t* dstData[3]{};
        int dstLines[3]{};
        planes(index,dstData,dstLines);
        const uint32_t chromaW=(w+1)/2;
        const uint32_t chromaH=pixelFormat==DRM_FORMAT_YUV420?(h+1)/2:h;
        fast_copy::copy_plane_wc(dstData[0],static_cast<size_t>(dstLines[0]),srcData[0],static_cast<size_t>(srcLines[0]),w,h);
        fast_copy::copy_plane_wc(dstData[1],static_cast<size_t>(dstLines[1]),srcData[1],static_cast<size_t>(srcLines[1]),chromaW,chromaH);
        fast_copy::copy_plane_wc(dstData[2],static_cast<size_t>(dstLines[2]),srcData[2],static_cast<size_t>(srcLines[2]),chromaW,chromaH);
    }
    void* planarBase(unsigned index) { return buffers[index].data; }
    size_t planarSize(unsigned index) { return buffers[index].size; }
    void presentPlanar(unsigned index) {
        auto& b=buffers.at(index);
        require(planar && blockingPlaneUpdate,"Direct planar output requires blocking vc4 plane commits");
        require(drmModeSetPlane(fd,plane,crtc,b.fb,0,0,0,mode.hdisplay,mode.vdisplay,
                                0,0,width<<16,height<<16)==0,"Planar plane update failed");
        pindi_osd_tick(&osd);
    }
private:
    void presentBuffer(Buffer& b,uint32_t w,uint32_t h,double aspect) {
        const uint32_t outputW=mode.hdisplay,outputH=mode.vdisplay;
        if(!std::isfinite(aspect) || aspect<=0) aspect=double(w)/h;
        uint32_t dstW=outputW,dstH=outputH;
        if(aspect>double(outputW)/outputH) dstH=std::max(1u,uint32_t(std::lround(outputW/aspect)));
        else dstW=std::max(1u,uint32_t(std::lround(outputH*aspect)));
        if(drmModeSetPlane(fd,plane,crtc,b.fb,0,(outputW-dstW)/2,(outputH-dstH)/2,dstW,dstH,0,0,w<<16,h<<16)!=0)
            throw PlaneUpdateError("YUV plane update failed");
        // vc4 completes the blocking atomic plane commit before returning.
        if(!blockingPlaneUpdate) {
            drmVBlank v{};
            v.request.type=static_cast<drmVBlankSeqType>(DRM_VBLANK_RELATIVE | (crtcIndex << DRM_VBLANK_HIGH_CRTC_SHIFT));
            v.request.sequence=1;
            int rc;
            do { rc=drmWaitVBlank(fd,&v); } while(rc!=0 && errno==EINTR);
            if(rc!=0) throw std::runtime_error("Vblank wait failed: "+std::string(std::strerror(errno)));
        }
        pindi_osd_tick(&osd);
        next=(next+1)%static_cast<unsigned>(buffers.size());
    }
public:
    void show(const uint8_t* data,int stride,uint32_t w,uint32_t h,double aspect=0){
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
        } else if (pixelFormat == DRM_FORMAT_NV16) {
            for(uint32_t y=0;y<h;++y){
                auto* dst=pixels+static_cast<size_t>(y)*b.pitch;
                auto* uv=dst+static_cast<size_t>(b.pitch)*h;
                const auto* src=data+static_cast<size_t>(y)*stride;
                uint32_t x=0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                for(;x+32<=w;x+=32){
                    __builtin_prefetch(src+2*x+384,0,0);
                    const auto v0=vld2q_u8(src+2*x);
                    const auto v1=vld2q_u8(src+2*x+32);
                    vst1q_u8(uv+x,v0.val[0]);
                    vst1q_u8(uv+x+16,v1.val[0]);
                    vst1q_u8(dst+x,v0.val[1]);
                    vst1q_u8(dst+x+16,v1.val[1]);
                }
                for(;x+16<=w;x+=16){
                    const auto v=vld2q_u8(src+2*x);
                    vst1q_u8(uv+x,v.val[0]);
                    vst1q_u8(dst+x,v.val[1]);
                }
#endif
                for(;x<w;++x){uv[x]=src[2*x];dst[x]=src[2*x+1];}
            }
        } else {
            fast_copy::copy_plane_wc(pixels,b.pitch,data,static_cast<size_t>(stride),static_cast<size_t>(w)*2,h);
        }
        presentBuffer(b,w,h,aspect);
    }
    void showBgr(const uint8_t* bgra,int stride,uint32_t w,uint32_t h,double aspect,std::vector<uint8_t>& scratch) {
        require(bgra && w==width && h==height && stride>=int(w*4),"Video format/size changed or invalid BGR stride");
        if(pixelFormat == DRM_FORMAT_UYVY) {
            auto& b=buffers[next];
            uyvy_output::convert_bgra_to_uyvy(bgra,stride,static_cast<uint8_t*>(b.data),int(b.pitch),int(w),int(h));
            presentBuffer(b,w,h,aspect);
            return;
        }
        scratch.resize(static_cast<size_t>(w)*2*h);
        uyvy_output::convert_bgra_to_uyvy(bgra,stride,scratch.data(),int(w*2),int(w),int(h));
        show(scratch.data(),int(w*2),w,h,aspect);
    }
};
