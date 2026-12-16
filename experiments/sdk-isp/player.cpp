#include "direct_player.hpp"
#include "ndi_bandwidth.h"
#include <iostream>
#include <fstream>
#include <charconv>
#include <stdexcept>
#include <vector>

// Full NDI UYVY to NV12 via the Raspberry Pi ISP.
namespace {
int defaultDepth() {
    std::ifstream model("/proc/device-tree/model");
    std::string name;
    std::getline(model,name,'\0');
    // Keep the established three-frame start on Pi 3 and unknown boards.
    return name.rfind("Raspberry Pi 4 Model B",0)==0 ? 2 : 3;
}
constexpr auto input = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
constexpr auto capture = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
void control(int fd, unsigned long op, void* arg) {
    int rc;
    do { rc = ioctl(fd, op, arg); } while (rc < 0 && errno == EINTR);
    if (rc < 0) throw std::runtime_error(std::string("ISP ioctl ") + std::to_string(op) + ": " + strerror(errno));
}
struct Slot { void* data; size_t length; bool busy; };
struct Isp {
    int fd = open("/dev/video12", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    std::mutex lock;
    std::vector<Slot> slots;
    v4l2_pix_format_mplane nv12{};
    unsigned stride{};
    ~Isp() {
        if (fd >= 0) close(fd);
        for (auto& s : slots) munmap(s.data, s.length);
    }
    v4l2_buffer buffer(v4l2_buf_type type, unsigned index, v4l2_plane& plane) {
        v4l2_buffer b{};
        b.type=type; b.index=index; b.memory=V4L2_MEMORY_MMAP; b.length=1; b.m.planes=&plane;
        return b;
    }
    void setup(v4l2_buf_type type, unsigned fourcc, unsigned count) {
        v4l2_format f{};
        f.type=type;
        auto& p=f.fmt.pix_mp;
        p.width=1920; p.height=1080; p.field=V4L2_FIELD_NONE; p.pixelformat=fourcc;
        control(fd, VIDIOC_S_FMT, &f);
        if (p.width!=1920 || p.height!=1080 || p.pixelformat!=fourcc || p.num_planes!=1)
            throw std::runtime_error("unsupported ISP layout");
        if (type==input) stride=p.plane_fmt[0].bytesperline;
        else nv12=p;
        v4l2_requestbuffers r{};
        r.type=type; r.memory=V4L2_MEMORY_MMAP; r.count=count;
        control(fd,VIDIOC_REQBUFS,&r);
        if (r.count<3) throw std::runtime_error("insufficient ISP buffers");
        for (unsigned i=0;i<r.count;++i) {
            v4l2_plane plane{};
            auto b=buffer(type,i,plane);
            control(fd,VIDIOC_QUERYBUF,&b);
            if (type==capture) control(fd,VIDIOC_QBUF,&b);
            else {
                void* ptr=mmap(nullptr,plane.length,PROT_READ|PROT_WRITE,MAP_SHARED,fd,plane.m.mem_offset);
                if (ptr==MAP_FAILED) throw std::runtime_error("ISP mmap failed");
                slots.push_back({ptr,plane.length,false});
            }
        }
    }
    static bool allocate(void* ctx, NDIlib_video_frame_v2_t* v) {
        auto& isp=*static_cast<Isp*>(ctx);
        if (v->FourCC!=NDIlib_FourCC_video_type_UYVY || v->xres!=1920 || v->yres!=1080) return false;
        std::lock_guard guard(isp.lock);
        for (auto& s:isp.slots) if (!s.busy) {
            s.busy=true; v->p_data=static_cast<uint8_t*>(s.data); v->line_stride_in_bytes=isp.stride; return true;
        }
        return false;
    }
    static bool release(void* ctx, const NDIlib_video_frame_v2_t* v) {
        auto& isp=*static_cast<Isp*>(ctx);
        std::lock_guard guard(isp.lock);
        for (auto& s:isp.slots) if (s.data==v->p_data) { s.busy=false; return true; }
        return false;
    }
    v4l2_buffer dequeue(v4l2_buf_type type,v4l2_plane& p) {
        auto b=buffer(type,0,p);
        auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        while (ioctl(fd,VIDIOC_DQBUF,&b)<0) {
            if ((errno!=EAGAIN && errno!=EINTR) || std::chrono::steady_clock::now()>until)
                throw std::runtime_error("ISP dequeue failed or timed out");
            // The mem2mem device signals capture and input completions separately.
            const auto left=until-std::chrono::steady_clock::now();
            if (left<=decltype(left)::zero()) throw std::runtime_error("ISP dequeue timed out");
            pollfd ready{fd,static_cast<short>(type==capture ? POLLIN : POLLOUT),0};
            const int ms=std::chrono::ceil<std::chrono::milliseconds>(left).count();
            const int rc=poll(&ready,1,ms);
            if (rc<0 && errno==EINTR) continue;
            if (rc<=0 || (ready.revents & (POLLERR|POLLHUP|POLLNVAL)))
                throw std::runtime_error("ISP buffer wait failed or timed out");
        }
        if (b.flags&V4L2_BUF_FLAG_ERROR) throw std::runtime_error("ISP marked frame invalid");
        return b;
    }
};
}
int main(int argc,char** argv) try {
    int seconds=30;
    const bool continuous=argc==3 && std::strcmp(argv[2],"--continuous")==0;
    if (argc==3 && !continuous) {
        const auto end=argv[2]+std::strlen(argv[2]);
        const auto result=std::from_chars(argv[2],end,seconds);
        if (result.ec!=std::errc{} || result.ptr!=end || seconds<1 || seconds>3600) return 2;
    }
    if ((argc!=2 && argc!=3) || !NDIlib_initialize()) return 2;
    // Queue at least two inputs. The Pi 4 ISP can return the second image
    // while releasing the first input slot. Use the capture timestamp for age.
    int depth=defaultDepth();
    if (const char* setting=std::getenv("PINDI_ISP_DEPTH"); setting && *setting) {
        const auto end=setting+std::strlen(setting);
        int value=0;
        const auto result=std::from_chars(setting,end,value);
        if (result.ec==std::errc{} && result.ptr==end && value>=2 && value<=3) depth=value;
        else std::cerr<<"[isp] ignoring PINDI_ISP_DEPTH="<<setting<<"; expected 2 or 3\n";
    }
    std::cerr<<"[isp] pipeline depth "<<depth<<"\n";
    Isp isp;
    isp.setup(input,V4L2_PIX_FMT_UYVY,12);
    isp.setup(capture,V4L2_PIX_FMT_NV12,4);
    NDIlib_recv_create_v3_t settings{};
    settings.color_format=NDIlib_recv_color_format_UYVY_BGRA;
    settings.bandwidth=pindi_video_bandwidth(true);
    settings.allow_video_fields=false;
    auto rx=NDIlib_recv_create_v3(&settings);
    if (!rx) return 1;
    std::unique_ptr<std::remove_pointer_t<decltype(rx)>,decltype(&NDIlib_recv_destroy)> receiver(rx,NDIlib_recv_destroy);
    NDIlib_recv_set_video_allocator(rx,&isp,Isp::allocate,Isp::release);
    NDIlib_source_t source{}; source.p_ndi_name=argv[1];
    NDIlib_recv_connect(rx,&source);
    hx_direct::DrmNv12Output hdmi;
    using Clock=std::chrono::steady_clock;
    auto deadline=Clock::now()+std::chrono::seconds(8), start=deadline;
    std::vector<double> ages;
    auto report=Clock::now();
    uint64_t reported=0, shown=0, submitted=0; int previous=-1;
    std::vector<NDIlib_video_frame_v2_t> pending(isp.slots.size());
    auto drain=[&](void*) {
        for (auto type:{input,capture}) ioctl(isp.fd,VIDIOC_STREAMOFF,&type);
        for (auto& frame:pending) if (frame.p_data) NDIlib_recv_free_video_v2(rx,&frame);
    };
    std::unique_ptr<void,decltype(drain)> cleanup(&isp,drain);
    while (continuous || !shown || Clock::now()-start<std::chrono::seconds(seconds)) {
        NDIlib_video_frame_v2_t v{};
        if (NDIlib_recv_capture_v3(rx,&v,nullptr,nullptr,200)!=NDIlib_frame_type_video) {
            if (Clock::now()>deadline) throw std::runtime_error("source silent");
            continue;
        }
        const auto received=Clock::now();
        auto freeFrame=[&](void*){NDIlib_recv_free_video_v2(rx,&v);};
        std::unique_ptr<void,decltype(freeFrame)> hold(&v,freeFrame);
        deadline=Clock::now()+std::chrono::seconds(3);
        size_t i=0;
        while (i<isp.slots.size() && isp.slots[i].data!=v.p_data) ++i;
        if (i==isp.slots.size() || v.frame_format_type!=NDIlib_frame_format_type_progressive)
            throw std::runtime_error("expected allocator-backed progressive 1080p UYVY");
        if (!submitted) {
            if (hdmi.openOutput(v.frame_rate_N,v.frame_rate_D)!=hx_direct::DrmNv12Output::OpenStatus::ok)
                throw std::runtime_error("HDMI setup failed");
            start=Clock::now();
        }
        v4l2_plane p{};
        auto b=isp.buffer(input,i,p);
        const auto us=std::chrono::duration_cast<std::chrono::microseconds>(received.time_since_epoch()).count();
        b.timestamp.tv_sec=us/1000000;
        b.timestamp.tv_usec=us%1000000;
        p.length=isp.slots[i].length; p.bytesused=isp.stride*1080;
        control(isp.fd,VIDIOC_QBUF,&b);
        pending[i]=v;
        hold.release();
        if (++submitted==1) for (auto type:{input,capture}) control(isp.fd,VIDIOC_STREAMON,&type);
        if (submitted<static_cast<uint64_t>(depth)) continue;
        v4l2_plane out{};
        auto captured=isp.dequeue(capture,out);
        auto index=captured.index;
        auto& done=pending.at(isp.dequeue(input,p).index);
        NDIlib_recv_free_video_v2(rx,&done);
        done={};
        auto ready=isp.buffer(capture,index,out);
        uint32_t fb{};
        if (!hdmi.ensureImported(isp.fd,isp.nv12,ready,fb) || !hdmi.present(fb))
            throw std::runtime_error("NV12 import or HDMI presentation failed");
        const auto completed=Clock::now();
        const auto stamp=std::chrono::seconds(captured.timestamp.tv_sec)+std::chrono::microseconds(captured.timestamp.tv_usec);
        if ((captured.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK)==V4L2_BUF_FLAG_TIMESTAMP_COPY && stamp.count()>0 && stamp<=completed.time_since_epoch())
            ages.push_back(std::chrono::duration<double,std::milli>(completed.time_since_epoch()-stamp).count());
        if (previous>=0) {
            v4l2_plane old{};
            auto recycle=isp.buffer(capture,previous,old);
            control(isp.fd,VIDIOC_QBUF,&recycle);
        }
        previous=index; ++shown;
        if (continuous && completed-report>=std::chrono::seconds(1)) {
            NDIlib_recv_performance_t drops{};
            NDIlib_recv_get_performance(rx,nullptr,&drops);
            NDIlib_recv_queue_t queue{};
            NDIlib_recv_get_queue(rx,&queue);
            const double fps=(shown-reported)/std::chrono::duration<double>(completed-report).count();
            std::cout<<"fps="<<fps<<" display_fps="<<fps<<" shown="<<shown
                     <<" sdk_video_drops="<<drops.video_frames<<" queue_video="<<queue.video_frames
                     <<" isp_depth="<<depth<<" output=isp_nv12";
            if (!ages.empty()) {
                std::sort(ages.begin(),ages.end());
                std::cout<<" age_p50_ms="<<ages[(ages.size()-1)/2]
                         <<" age_p95_ms="<<ages[(95*ages.size()+99)/100-1];
            }
            std::cout<<std::endl;
            ages.clear();
            reported=shown;
            report=completed;
        }
    }
    NDIlib_recv_performance_t total{},drops{};
    NDIlib_recv_get_performance(rx,&total,&drops);
    std::cout<<"shown="<<shown<<" fps="<<shown/std::chrono::duration<double>(Clock::now()-start).count()
             <<" sdk_total="<<total.video_frames<<" sdk_drops="<<drops.video_frames<<"\n";
    std::sort(ages.begin(),ages.end());
    std::cout<<"age_samples="<<ages.size();
    if (!ages.empty()) std::cout<<" age_p50_ms="<<ages[(ages.size()-1)/2]
                                <<" age_p95_ms="<<ages[(95*ages.size()+99)/100-1];
    std::cout<<"\n";
    return 0;
} catch (const std::exception& e) { std::cerr<<e.what()<<"\n"; return 1; }
