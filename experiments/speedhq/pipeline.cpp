#include <Processing.NDI.Lib.h>
#include <Processing.NDI.Advanced.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
}
#include "display.hpp"
#include "fast_copy.hpp"
#include "latency_stats.hpp"
#include "ndi_bandwidth.h"
#include "rt_priority.h"
#include <chrono>
#include <csignal>
#include <cstdlib>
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
static constexpr int unsupportedExit=3;
static constexpr unsigned makeFourcc(char a,char b,char c,char d) {
    return unsigned(uint8_t(a)) | (unsigned(uint8_t(b))<<8) |
           (unsigned(uint8_t(c))<<16) | (unsigned(uint8_t(d))<<24);
}
static constexpr unsigned fourccSHQ0=makeFourcc('S','H','Q','0');
static constexpr unsigned fourccSHQ2=makeFourcc('S','H','Q','2');

static int64_t micros(Clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
}
static double millis(Clock::duration duration) {
    return std::chrono::duration<double,std::milli>(duration).count();
}
static std::string fourccText(unsigned value) {
    std::string text;
    for(int i=0;i<4;++i) {
        const char c=static_cast<char>((value>>(8*i))&0xff);
        text+=c>=0x21 && c<=0x7e ? c : '?';
    }
    return text;
}
static size_t readyLimit() {
    if(std::getenv("PINDI_SPEEDHQ_SINGLE_READY")) return 1;
    const char* value=std::getenv("PINDI_SPEEDHQ_READY");
    const long limit=value?std::strtol(value,nullptr,10):1;
    return limit>=1 && limit<=3 ? static_cast<size_t>(limit) : 1;
}
static bool enabled(const char* name) {
    const char* value=std::getenv(name);
    return value && std::strcmp(value,"0")!=0;
}

// Reusable 64B-aligned refcounted packet buffers filled with non-temporal stores.
struct PacketPool {
    struct Entry {
        uint8_t* data=nullptr;
        size_t capacity=0;
        PacketPool* owner=nullptr;
        bool inUse=false;
    };
    std::mutex mutex;
    std::array<Entry,8> entries{};

    PacketPool() {
        for(auto& e:entries) e.owner=this;
    }
    ~PacketPool() {
        for(auto& e:entries) std::free(e.data);
    }
    static void recycle(void* opaque,uint8_t*) {
        auto* e=static_cast<Entry*>(opaque);
        std::lock_guard<std::mutex> lock(e->owner->mutex);
        e->inUse=false;
    }
    bool fill(AVPacket* pkt,const uint8_t* src,int size) {
        if(size<=0) return false;
        const size_t bytes=static_cast<size_t>(size);
        const size_t needed=bytes+AV_INPUT_BUFFER_PADDING_SIZE+64;
        Entry* chosen=nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for(auto& e:entries) {
                if(!e.inUse) { chosen=&e; chosen->inUse=true; break; }
            }
        }
        if(!chosen) {
            if(av_new_packet(pkt,size)!=0) return false;
            fast_copy::copy_nt_64b(pkt->data,src,bytes);
            return true;
        }
        if(chosen->capacity<needed) {
            std::free(chosen->data);
            chosen->data=nullptr;
            const size_t allocBytes=std::max<size_t>(needed,2*1024*1024);
            if(posix_memalign(reinterpret_cast<void**>(&chosen->data),64,allocBytes)!=0) {
                chosen->capacity=0;
                std::lock_guard<std::mutex> lock(mutex);
                chosen->inUse=false;
                return false;
            }
            chosen->capacity=allocBytes;
        }
        fast_copy::copy_nt_64b(chosen->data,src,bytes);
        std::memset(chosen->data+bytes,0,AV_INPUT_BUFFER_PADDING_SIZE);
        pkt->buf=av_buffer_create(chosen->data,size+AV_INPUT_BUFFER_PADDING_SIZE,
                                  PacketPool::recycle,chosen,AV_BUFFER_FLAG_READONLY);
        if(!pkt->buf) {
            std::lock_guard<std::mutex> lock(mutex);
            chosen->inUse=false;
            return false;
        }
        pkt->data=chosen->data;
        pkt->size=size;
        return true;
    }
};

struct Output {
    struct Slot { Output* owner=nullptr; unsigned index=0; bool used=false; };
    static constexpr unsigned padded=1120;
    Display* display=nullptr;
    AVPixelFormat expectedFormat=AV_PIX_FMT_YUV422P;
    bool directRender=true;
    size_t slotCount=8;
    std::array<Slot,8> slots{};
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<AVFrame*> pending;
    std::deque<AVFrame*> freeFrames;
    // One ready frame keeps the newest decoded picture; older ones are replaced.
    const size_t queueLimit=readyLimit();
    std::atomic<unsigned> peakQueue{0};
    std::thread hdmi;
    bool stopping=false;
    std::atomic<bool> failed{false};
    std::atomic<unsigned> shown{0},replaced{0},allocations{0};
    LatencyStats age,copyTime;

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
        for(auto* frame:freeFrames) av_frame_free(&frame);
    }
    static void release(void* opaque,uint8_t*) {
        auto& slot=*static_cast<Slot*>(opaque);
        {
            std::lock_guard<std::mutex> lock(slot.owner->mutex);
            slot.used=false;
        }
        slot.owner->cv.notify_all();
    }
    // Must not be called with `mutex` held: dropping the last buffer reference runs Output::release(), which locks it.
    void recycleFrame(AVFrame* frame) {
        if(!frame) return;
        av_frame_unref(frame);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if(freeFrames.size()<8) { freeFrames.push_back(frame); return; }
        }
        av_frame_free(&frame);
    }
    void start() {
        hdmi=std::thread([this] {
            pindi_rt_presentation_thread("[speedhq]");
            AVFrame* scanning=nullptr;
            unsigned uploadSlot=0;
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
                    const int64_t pts=frame->pts;
                    if(directRender) {
                        unsigned slot=0;
                        while(slot<slotCount && display->planarBase(slot)!=frame->data[0]) ++slot;
                        if(slot==slotCount) throw std::runtime_error("decoder bypassed DRM buffers");
                        display->presentPlanar(slot);
                        recycleFrame(scanning);
                        scanning=frame;
                        frame=nullptr;
                    } else {
                        uploadSlot=(uploadSlot+1)%static_cast<unsigned>(slotCount);
                        const auto copyBegin=Clock::now();
                        display->copyPlanar(uploadSlot,frame->data,frame->linesize,
                                            static_cast<uint32_t>(frame->width),
                                            static_cast<uint32_t>(frame->height));
                        const auto copyDone=Clock::now();
                        copyTime.add(millis(copyDone-copyBegin));
                        recycleFrame(frame);
                        frame=nullptr;
                        display->presentPlanar(uploadSlot);
                    }
                    if(pts!=AV_NOPTS_VALUE)
                        age.add((micros(Clock::now())-pts)/1000.0);
                    ++shown;
                } catch(const std::exception& e) {
                    std::cerr<<e.what()<<'\n';
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        failed=true;
                    }
                    cv.notify_all();
                    av_frame_free(&frame);
                    break;
                }
            }
            av_frame_free(&scanning);
        });
    }
    bool submit(AVFrame* image) {
        AVFrame* holder=nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if(!freeFrames.empty()) {
                holder=freeFrames.back();
                freeFrames.pop_back();
            }
        }
        if(!holder) holder=av_frame_alloc();
        if(!holder) return false;
        av_frame_move_ref(holder,image);
        AVFrame* dropped=nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.push_back(holder);
            if(pending.size()>queueLimit) {
                dropped=pending.front();
                pending.pop_front();
                ++replaced;
            }
            if(pending.size()>peakQueue) peakQueue=static_cast<unsigned>(pending.size());
        }
        recycleFrame(dropped);
        cv.notify_all();
        return true;
    }
};
static int getBuffer(AVCodecContext* ctx, AVFrame* frame, int) {
    auto& out=*static_cast<Output*>(ctx->opaque);
    if(frame->format!=out.expectedFormat || frame->width!=1920 ||
       frame->height<1080 || frame->height>int(Output::padded)) return AVERROR(EINVAL);
    int w=frame->width,h=frame->height,align[AV_NUM_DATA_POINTERS]={};
    avcodec_align_dimensions2(ctx,&w,&h,align);
    if(h>int(Output::padded)) return AVERROR(EINVAL);
    Output::Slot* slot=nullptr;
    {
        std::unique_lock<std::mutex> lock(out.mutex);
        auto available=[&]{
            for(size_t i=0;i<out.slotCount;++i) {
                if(!out.slots[i].used) {slot=&out.slots[i];return true;}
            }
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

static bool threaded(const AVCodec* codec,bool frameThreads) {
    return codec && (codec->capabilities&(frameThreads?AV_CODEC_CAP_FRAME_THREADS:AV_CODEC_CAP_SLICE_THREADS));
}

int main(int argc,char** argv) {
    const std::string mode=argc>1?argv[1]:"";
    if(argc==2 && mode=="--check") {
        // FFmpeg before 7.1 decodes SpeedHQ on one thread, which is too slow for 1080p30 on a Pi 3.
        const auto* codec=avcodec_find_decoder_by_name("speedhq");
        const unsigned version=avcodec_version();
        std::cout<<"speedhq_decoder="<<(codec?"available":"missing")
                 <<" slice_threads="<<threaded(codec,false)<<" frame_threads="<<threaded(codec,true)
                 <<" libavcodec="<<(version>>16)<<'.'<<((version>>8)&0xff)<<'\n';
        const char* requested=std::getenv("PINDI_SPEEDHQ_THREADS");
        const bool checkFrame=requested && std::strcmp(requested,"frame")==0;
        return codec && (threaded(codec,checkFrame) || enabled("PINDI_SPEEDHQ_ALLOW_SINGLE")) ? 0 : unsupportedExit;
    }
    if(argc!=3 || (mode!="frame" && mode!="slice")) {
        std::cerr<<"Usage: pindi-advanced-speedhq frame|slice SOURCE | pindi-advanced-speedhq --check\n";
        return 2;
    }
    const bool frameThreads=mode=="frame";
    const bool drain=!std::getenv("PINDI_SPEEDHQ_DRAIN") || enabled("PINDI_SPEEDHQ_DRAIN");
    const bool directRender=!std::getenv("PINDI_SPEEDHQ_DR1") || enabled("PINDI_SPEEDHQ_DR1");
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
                options.bandwidth=pindi_video_bandwidth(true);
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
        output.directRender=directRender;
        output.slotCount=directRender?(frameThreads?8:4):3;
        PacketPool packetPool;
        const auto* codec=avcodec_find_decoder_by_name("speedhq");
        check(codec,"FFmpeg SpeedHQ decoder unavailable");
        auto closeDecoder=[](AVCodecContext* p){avcodec_free_context(&p);};
        auto closePacket=[](AVPacket* p){av_packet_free(&p);};
        auto closeFrame=[](AVFrame* p){av_frame_free(&p);};
        std::unique_ptr<AVCodecContext,decltype(closeDecoder)> ctx(nullptr,closeDecoder);
        std::unique_ptr<AVPacket,decltype(closePacket)> packet(av_packet_alloc(),closePacket);
        std::unique_ptr<AVFrame,decltype(closeFrame)> image(av_frame_alloc(),closeFrame);
        check(packet && image,"FFmpeg allocation failed");
        std::cout.setf(std::ios::unitbuf);
        if(!threaded(codec,frameThreads))
            std::cerr<<"warning: this FFmpeg SpeedHQ decoder has no "<<mode<<" threading; decoding is single-threaded\n";
        unsigned expectedFourcc=0;
        unsigned frames=0,last=0,lastShown=0,staleDropped=0,shownSeen=0;
        double decode=0;
        auto start=Clock::now(), report=start, lastVideo=start, lastShownChange=start;
        while(running && !output.failed) {
            NDIlib_video_frame_v2_t video{};
            if(NDIlib_recv_capture_v3(receiver,&video,nullptr,nullptr,100)!=NDIlib_frame_type_video) {
                const auto now=Clock::now();
                check(frames || now-start<std::chrono::seconds(12),"no compressed video from SDK");
                check(!frames || now-lastVideo<std::chrono::seconds(5),"video silence for 5 seconds");
                continue;
            }
            auto receivedAt=Clock::now();
            // SpeedHQ frames decode independently, so a backlog can skip straight to the newest frame.
            for(int drained=0; drain && drained<16; ++drained) {
                NDIlib_video_frame_v2_t newer{};
                if(NDIlib_recv_capture_v3(receiver,&newer,nullptr,nullptr,0)!=NDIlib_frame_type_video) break;
                NDIlib_recv_free_video_v2(receiver,&video);
                video=newer;
                receivedAt=Clock::now();
                ++staleDropped;
            }
            lastVideo=receivedAt;
            auto release=[&](void*){NDIlib_recv_free_video_v2(receiver,&video);};
            std::unique_ptr<void,decltype(release)> received(&video,release);
            const unsigned fourcc=static_cast<unsigned>(video.FourCC);
            const bool progressive=video.frame_format_type==NDIlib_frame_format_type_progressive;
            if(!display)
                std::cout<<"source_format fourcc="<<fourccText(fourcc)<<" width="<<video.xres<<" height="<<video.yres
                         <<" rate="<<video.frame_rate_N<<"/"<<video.frame_rate_D<<" progressive="<<progressive
                         <<" bytes="<<video.data_size_in_bytes<<'\n';
            const bool supportedFourcc=(fourcc==fourccSHQ2 || fourcc==fourccSHQ0);
            // Validate before HDMI is taken over; a later format change also hands control back to the service.
            if(!supportedFourcc || (expectedFourcc && fourcc!=expectedFourcc) ||
               video.xres!=1920 || video.yres!=1080 || !progressive ||
               !video.p_data || video.data_size_in_bytes<=0) {
                std::cerr<<"unsupported_format fourcc="<<fourccText(fourcc)<<" size="<<video.xres<<"x"<<video.yres
                         <<" progressive="<<progressive<<'\n';
                return unsupportedExit;
            }
            if(!display) {
                expectedFourcc=fourcc;
                output.expectedFormat=fourcc==fourccSHQ0 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_YUV422P;
                const uint32_t drmFmt=fourcc==fourccSHQ0 ? DRM_FORMAT_YUV420 : DRM_FORMAT_YUV422;
                ctx.reset(avcodec_alloc_context3(codec));
                check(ctx!=nullptr,"FFmpeg context allocation failed");
                ctx->codec_tag=expectedFourcc;
                ctx->width=1920;ctx->height=1080;ctx->thread_count=4;
                ctx->thread_type=frameThreads?FF_THREAD_FRAME:FF_THREAD_SLICE;
                // FFmpeg disables frame threading when LOW_DELAY is set and falls back to a single thread.
                if(!frameThreads) ctx->flags|=AV_CODEC_FLAG_LOW_DELAY;
                if(directRender) {
                    ctx->opaque=&output;
                    ctx->get_buffer2=getBuffer;
                }
                check(avcodec_open2(ctx.get(),codec,nullptr)==0,"SpeedHQ open failed");
                const int active=ctx->active_thread_type;
                std::cout<<"decoder requested="<<mode
                         <<" active="<<(active&FF_THREAD_FRAME?"frame":active&FF_THREAD_SLICE?"slice":"none")
                         <<" threads="<<ctx->thread_count<<" ready_limit="<<output.queueLimit
                         <<" drain="<<drain<<" dr1="<<directRender<<" slots="<<output.slotCount
                         <<" fourcc="<<fourccText(expectedFourcc)<<'\n';
                if(threaded(codec,frameThreads) && !(active&(frameThreads?FF_THREAD_FRAME:FF_THREAD_SLICE)))
                    std::cerr<<"warning: FFmpeg did not activate "<<mode<<" threading; decoding is single-threaded\n";
                display=std::make_unique<Display>(1920,1080,video.frame_rate_N,video.frame_rate_D,
                                                  output.padded,drmFmt,output.slotCount);
                output.display=display.get();
                output.start();
                lastShownChange=Clock::now();
            }
            const auto begin=Clock::now();
            check(packetPool.fill(packet.get(),video.p_data,video.data_size_in_bytes),"packet allocation failed");
            packet->pts=micros(receivedAt);
            received.reset();
            int rc=avcodec_send_packet(ctx.get(),packet.get());
            av_packet_unref(packet.get());
            check(rc==0,"SpeedHQ packet rejected");
            rc=avcodec_receive_frame(ctx.get(),image.get());
            if(rc==AVERROR(EAGAIN)) continue;
            check(rc==0 && image->format==output.expectedFormat,"SpeedHQ returned unexpected pixel format");
            const auto decoded=Clock::now();
            check(output.submit(image.get()),"cannot queue decoded frame");
            av_frame_unref(image.get());
            const auto now=Clock::now();
            decode+=millis(decoded-begin);
            ++frames;
            const auto shownNow=output.shown.load();
            if(shownNow!=shownSeen) { shownSeen=shownNow; lastShownChange=now; }
            check(now-lastShownChange<std::chrono::seconds(5),"HDMI output stalled while video is decoded");
            if(now-report>=std::chrono::seconds(1)) {
                NDIlib_recv_performance_t total{}, dropped{};
                NDIlib_recv_get_performance(receiver,&total,&dropped);
                NDIlib_recv_queue_t queue{};
                NDIlib_recv_get_queue(receiver,&queue);
                const auto n=frames-last;
                const auto shown=output.shown.load();
                // Frames that never reached HDMI: dropped by the SDK, skipped by the drain loop or replaced in the ready queue.
                const int64_t lost=dropped.video_frames+staleDropped+output.replaced.load();
                const int64_t offered=static_cast<int64_t>(frames)+dropped.video_frames+staleDropped;
                std::cout<<"fps="<<1000*n/millis(now-report)<<" frames="<<frames<<" sdk_video_total="<<total.video_frames<<" sdk_video_drops="<<dropped.video_frames
                         <<" queue_video="<<queue.video_frames<<" stale_dropped="<<staleDropped
                         <<" display_fps="<<1000*(shown-lastShown)/millis(now-report)<<" shown="<<shown
                         <<" decode_ms="<<(n?decode/n:0.0)<<" ready_replaced="<<output.replaced.load()
                         <<" lost_total="<<lost<<" lost_pct="<<(offered>0?100.0*lost/offered:0.0)
                         <<" peak_ready="<<output.peakQueue<<" direct_allocations="<<output.allocations
                         <<" dr1="<<directRender;
                if(!directRender)
                    LatencyStats::print(std::cout,"copy",output.copyTime.take());
                LatencyStats::print(std::cout,"age",output.age.take());
                std::cout<<" profile=advanced_speedhq output="<<(directRender?"direct_planar":"cached_planar")
                         <<" threads="<<mode<<'\n';
                report=now;last=frames;lastShown=shown;decode=0;
            }
        }
        check(!output.failed,"HDMI worker failed");
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
