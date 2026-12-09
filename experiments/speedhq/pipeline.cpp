#include <Processing.NDI.Lib.h>
#include <Processing.NDI.Advanced.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
}
#include "display.hpp"
#include <chrono>
#include <csignal>
#include <ctime>
#include <memory>
#include <array>
#include <deque>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

using Clock=std::chrono::steady_clock;
volatile std::sig_atomic_t running=1;
static void stop(int) { running=0; }

struct Output {
    struct Slot { Output* owner=nullptr; unsigned index=0; bool used=false; };
    static constexpr unsigned padded=1120;
    Display* display=nullptr;
    std::array<Slot,8> slots{};
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<AVFrame*> pending;
    const size_t queueLimit=std::getenv("PINDI_SPEEDHQ_SINGLE_READY")?1:3;
    std::atomic<unsigned> peakQueue{0};
    std::thread hdmi;
    bool stopping=false;
    std::atomic<bool> failed{false};
    std::atomic<unsigned> shown{0},replaced{0},allocations{0};

    Output() {
        for(unsigned i=0;i<slots.size();++i) slots[i]={this,i,false};
    }
    ~Output() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping=true;
        }
        cv.notify_all();
        if(hdmi.joinable()) hdmi.join();
        for(auto* frame:pending) av_frame_free(&frame);
    }
    static void release(void* opaque,uint8_t*) {
        auto& slot=*static_cast<Slot*>(opaque);
        {
            std::lock_guard<std::mutex> lock(slot.owner->mutex);
            slot.used=false;
        }
        slot.owner->cv.notify_all();
    }
    void start() {
        hdmi=std::thread([this] {
            AVFrame* scanning=nullptr;
            for(;;) {
                AVFrame* frame=nullptr;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock,[&]{return !pending.empty() || stopping;});
                    if(stopping) break;
                    frame=pending.front();
                    pending.pop_front();
                }
                try {
                    unsigned slot=0;
                    while(slot<slots.size() && display->planarBase(slot)!=frame->data[0]) ++slot;
                    if(slot==slots.size()) throw std::runtime_error("decoder bypassed DRM buffers");
                    display->presentPlanar(slot);
                    ++shown;
                    av_frame_free(&scanning);
                    scanning=frame;
                } catch(const std::exception& e) {
                    std::cerr<<e.what()<<'\n';
                    failed=true;
                    cv.notify_all();
                    av_frame_free(&frame);
                    break;
                }
            }
            av_frame_free(&scanning);
        });
    }
    bool submit(AVFrame* image) {
        AVFrame* clone=av_frame_clone(image);
        if(!clone) return false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.push_back(clone);
            clone=nullptr;
            if(pending.size()>queueLimit) {
                clone=pending.front();
                pending.pop_front();
                ++replaced;
            }
            if(pending.size()>peakQueue) peakQueue=pending.size();
        }
        av_frame_free(&clone);
        cv.notify_all();
        return true;
    }
};
static int getBuffer(AVCodecContext* ctx, AVFrame* frame, int) {
    auto& out=*static_cast<Output*>(ctx->opaque);
    if(frame->format!=AV_PIX_FMT_YUV422P || frame->width!=1920 ||
       frame->height<1080 || frame->height>int(Output::padded)) return AVERROR(EINVAL);
    int w=frame->width,h=frame->height,align[AV_NUM_DATA_POINTERS]={};
    avcodec_align_dimensions2(ctx,&w,&h,align);
    if(h>int(Output::padded)) return AVERROR(EINVAL);
    Output::Slot* slot=nullptr;
    {
        std::unique_lock<std::mutex> lock(out.mutex);
        auto available=[&]{
            for(auto& candidate:out.slots) if(!candidate.used) {slot=&candidate;return true;}
            return false;
        };
        if(!out.cv.wait_for(lock,std::chrono::milliseconds(500),[&]{return out.failed || available();})
           || out.failed || !slot) return AVERROR(ENOMEM);
        slot->used=true;
    }
    out.display->planes(slot->index,frame->data,frame->linesize);
    bool valid=frame->linesize[0]>=w;
    for(int i=0;i<3;++i) valid=valid && (align[i]<=0 || frame->linesize[i]%align[i]==0);
    if(valid)
        frame->buf[0]=av_buffer_create(static_cast<uint8_t*>(out.display->planarBase(slot->index)),
                                       out.display->planarSize(slot->index),Output::release,slot,0);
    if(!frame->buf[0]) {Output::release(slot,nullptr);return AVERROR(EINVAL);}
    ++out.allocations;
    return 0;
}
static void check(bool result,const char* message) {
    if(!result) throw std::runtime_error(message);
}

int main(int argc,char** argv) {
    if(argc!=3 || (std::string(argv[1])!="frame" && std::string(argv[1])!="slice")) {
        std::cerr<<"Usage: pindi-speedhq-experiment frame|slice SOURCE\n";
        return 2;
    }
    const bool frameThreads=std::string(argv[1])=="frame";
    std::signal(SIGINT,stop); std::signal(SIGTERM,stop);
    try {
        check(NDIlib_initialize(),"NDI initialization failed");
        auto finder=NDIlib_find_create_v2(nullptr);
        check(finder,"source discovery failed");
        NDIlib_recv_instance_t receiver=nullptr;
        auto deadline=Clock::now()+std::chrono::seconds(8);
        while(!receiver && Clock::now()<deadline) {
            NDIlib_find_wait_for_sources(finder,250);
            uint32_t count=0;
            const auto* sources=NDIlib_find_get_current_sources(finder,&count);
            for(unsigned i=0;i<count;++i) {
                if(std::strcmp(argv[2],sources[i].p_ndi_name)) continue;
                NDIlib_recv_create_v3_t options{};
                options.source_to_connect_to=sources[i];
                options.color_format=static_cast<NDIlib_recv_color_format_e>(NDIlib_recv_color_format_ex_compressed_v2);
                options.bandwidth=NDIlib_recv_bandwidth_highest;
                options.allow_video_fields=true;
                receiver=NDIlib_recv_create_v4(&options,nullptr);
                break;
            }
        }
        check(receiver,"source unavailable");
        auto closeReceiver=[&](void*){NDIlib_recv_destroy(receiver);NDIlib_find_destroy(finder);NDIlib_destroy();};
        std::unique_ptr<void,decltype(closeReceiver)> ndi(receiver,closeReceiver);
        std::unique_ptr<Display> display;
        Output output;
        const auto* codec=avcodec_find_decoder_by_name("speedhq");
        check(codec,"FFmpeg SpeedHQ decoder unavailable");
        auto closeDecoder=[](AVCodecContext* p){avcodec_free_context(&p);};
        auto closePacket=[](AVPacket* p){av_packet_free(&p);};
        auto closeFrame=[](AVFrame* p){av_frame_free(&p);};
        std::unique_ptr<AVCodecContext,decltype(closeDecoder)> ctx(avcodec_alloc_context3(codec),closeDecoder);
        std::unique_ptr<AVPacket,decltype(closePacket)> packet(av_packet_alloc(),closePacket);
        std::unique_ptr<AVFrame,decltype(closeFrame)> image(av_frame_alloc(),closeFrame);
        check(ctx && packet && image,"FFmpeg allocation failed");
        ctx->codec_tag=NDIlib_FourCC_video_type_ex_SHQ2_highest_bandwidth;
        ctx->width=1920;ctx->height=1080;ctx->thread_count=4;ctx->thread_type=frameThreads?FF_THREAD_FRAME:FF_THREAD_SLICE;
        ctx->opaque=&output;ctx->get_buffer2=getBuffer;
        check(avcodec_open2(ctx.get(),codec,nullptr)==0,"SpeedHQ open failed");
        unsigned frames=0,last=0,lastShown=0;
        double decode=0;
        auto start=Clock::now(), report=start;
        auto ms=[](auto d){return std::chrono::duration<double,std::milli>(d).count();};
        std::cout.setf(std::ios::unitbuf);
        while(running && !output.failed) {
            NDIlib_video_frame_v2_t video{};
            if(NDIlib_recv_capture_v3(receiver,&video,nullptr,nullptr,100)!=NDIlib_frame_type_video) {
                check(frames || Clock::now()-start<std::chrono::seconds(12),"no compressed video from SDK");
                continue;
            }
            auto release=[&](void*){NDIlib_recv_free_video_v2(receiver,&video);};
            std::unique_ptr<void,decltype(release)> received(&video,release);
            if(!display) {
                std::cout<<"NDI FourCC="<<static_cast<unsigned>(video.FourCC)<<" "<<video.xres<<"x"<<video.yres
                         <<" rate="<<video.frame_rate_N<<"/"<<video.frame_rate_D<<" bytes="<<video.data_size_in_bytes<<'\n';
                check(video.xres==1920 && video.yres==1080,"expected 1080p");
                display=std::make_unique<Display>(1920,1080,video.frame_rate_N,video.frame_rate_D,output.padded);
                output.display=display.get();
                output.start();
            }
            check(static_cast<unsigned>(video.FourCC)==ctx->codec_tag && video.data_size_in_bytes>0,"source is not SHQ2");
            const auto begin=Clock::now();
            check(av_new_packet(packet.get(),video.data_size_in_bytes)==0,"packet allocation failed");
            std::memcpy(packet->data,video.p_data,video.data_size_in_bytes);
            received.reset();
            int rc=avcodec_send_packet(ctx.get(),packet.get());
            av_packet_unref(packet.get());
            check(rc==0,"SpeedHQ packet rejected");
            rc=avcodec_receive_frame(ctx.get(),image.get());
            if(rc==AVERROR(EAGAIN)) continue;
            check(rc==0 && image->format==AV_PIX_FMT_YUV422P,"SpeedHQ did not return planar 4:2:2");
            const auto decoded=Clock::now();
            check(output.submit(image.get()),"cannot queue decoded frame");
            av_frame_unref(image.get());
            const auto now=Clock::now();
            decode+=ms(decoded-begin);
            ++frames;
            if(now-report>=std::chrono::seconds(1)) {
                NDIlib_recv_performance_t dropped{};
                NDIlib_recv_get_performance(receiver,nullptr,&dropped);
                const auto n=frames-last;
                const auto shown=output.shown.load();
                std::cout<<"fps="<<1000*n/ms(now-report)<<" frames="<<frames<<" sdk_video_drops="<<dropped.video_frames
                         <<" display_fps="<<1000*(shown-lastShown)/ms(now-report)<<" shown="<<shown
                         <<" decode_ms="<<decode/n<<" ready_replaced="<<output.replaced.load()
                         <<" peak_ready="<<output.peakQueue<<" direct_allocations="<<output.allocations<<'\n';
                report=now;last=frames;lastShown=shown;decode=0;
            }
        }
        check(!output.failed,"HDMI worker failed");
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
