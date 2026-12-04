#include <Processing.NDI.Lib.h>
#include <Processing.NDI.Advanced.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <csignal>
#include <cstdlib>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

using Clock = std::chrono::steady_clock;
class PacketWriter {
    struct Packet {
        std::unique_ptr<unsigned char[]> bytes;
        size_t size=0;
    };
    static constexpr size_t maxPackets=64;
    static constexpr size_t maxBytes=8*1024*1024;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Packet> pending;
    size_t pendingBytes=0, peak=0;
    bool closed=false;
    std::atomic<bool> writeFailed{false};
    unsigned written=0;
    int64_t maxWriteUs=0;
    unsigned slowWrites=0;
    std::thread worker;

    void run() {
        for(;;) {
            Packet data;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock,[&]{return closed || !pending.empty();});
                if(pending.empty()) break;
                data=std::move(pending.front());
                pending.pop_front();
                pendingBytes-=data.size;
            }
            auto start=Clock::now();
            if(std::fwrite(data.bytes.get(),1,data.size,stdout)!=data.size) {
                writeFailed=true;
                return;
            }
            const auto time=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
            if(time>maxWriteUs) maxWriteUs=time;
            if(time>33000) ++slowWrites;
            ++written;
        }
    }

public:
    PacketWriter():worker([this]{run();}) {}
    ~PacketWriter() { finish(); }
    bool failed() const { return writeFailed.load(); }
    size_t depth() {
        std::lock_guard lock(mutex);
        return pending.size();
    }
    bool submit(const unsigned char* payload,size_t size,const unsigned char* extra,size_t extraSize) {
        if(size>maxBytes || extraSize>maxBytes-size) return false;
        const size_t total=size+extraSize;
        {
            std::lock_guard lock(mutex);
            if(failed() || pending.size()>=maxPackets || total>maxBytes-pendingBytes) return false;
            // Both copies below initialize every byte before the writer can see it.
            Packet data{std::unique_ptr<unsigned char[]>(new unsigned char[total]),total};
            if(extraSize) std::memcpy(data.bytes.get(),extra,extraSize);
            std::memcpy(data.bytes.get()+extraSize,payload,size);
            pending.push_back(std::move(data));
            pendingBytes+=total;
            if(pending.size()>peak) peak=pending.size();
        }
        ready.notify_one();
        return true;
    }
    void finish() {
        if(!worker.joinable()) return;
        {
            std::lock_guard lock(mutex);
            closed=true;
        }
        ready.notify_one();
        worker.join();
        std::fprintf(stderr,"writer_written=%u writer_peak_packets=%zu writer_max_us=%lld writer_over_33ms=%u\n",
            written,peak,(long long)maxWriteUs,slowWrites);
    }
};

static bool annexb(const unsigned char* data, size_t size) {
    return size>=4 && data[0]==0 && data[1]==0 &&
        (data[2]==1 || (data[2]==0 && data[3]==1));
}
static int capture(NDIlib_recv_instance_t receiver, int seconds) {
    const bool service=std::getenv("PINDI_HX_SERVICE")!=nullptr;
    auto deadline=seconds?Clock::now()+std::chrono::seconds(seconds):Clock::time_point::max();
    auto nextStats=Clock::now()+std::chrono::seconds(1);
    auto nextKeyframeRequest=Clock::now()+std::chrono::seconds(6);
    unsigned count=0, keys=0, skipped=0, invalid=0;
    PacketWriter output;
    bool started=false;
    const auto captureStart=Clock::now();
    auto lastVideo=captureStart;
    bool outageReported=false;
    int status=0;
    while(Clock::now()<deadline && !output.failed()) {
        if(service && Clock::now()>=nextStats) {
            NDIlib_recv_performance_t dropped{};
            NDIlib_recv_get_performance(receiver,nullptr,&dropped);
            std::fprintf(stderr,"receiver_stats packets=%u sdk_video_drops=%lld queue_video=%zu connections=%d\n",
                         count,(long long)dropped.video_frames,output.depth(),NDIlib_recv_get_no_connections(receiver));
            nextStats=Clock::now()+std::chrono::milliseconds(200);
        }
        if(Clock::now()>=nextKeyframeRequest && NDIlib_recv_get_no_connections(receiver)>0) {
            std::fprintf(stderr,"requested_keyframe_no_video\n");
            NDIlib_recv_request_keyframe(receiver);
            nextKeyframeRequest=Clock::now()+std::chrono::seconds(5);
        }
        NDIlib_video_frame_v2_t video{};
        auto result=NDIlib_recv_capture_v3(receiver,&video,nullptr,nullptr,100);
        const auto now=Clock::now();
        const auto elapsed=std::chrono::duration_cast<std::chrono::seconds>(now-captureStart).count();
        const auto silence=std::chrono::duration_cast<std::chrono::seconds>(now-lastVideo).count();
        if(result==NDIlib_frame_type_error || (started && silence>=5 && !outageReported)) {
            const int connections=NDIlib_recv_get_no_connections(receiver);
            const bool nearLimit=elapsed>=1790 && elapsed<=1830;
            std::fprintf(stderr,"receiver_event reason=%s license_suspected=%d elapsed_s=%lld silence_s=%lld connections=%d packets=%u\n",
                result==NDIlib_frame_type_error?"sdk_error":"video_silence",int(started && nearLimit),
                (long long)elapsed,(long long)silence,connections,count);
            outageReported=true;
        }
        if(result==NDIlib_frame_type_error) { status=1; break; }
        if(result!=NDIlib_frame_type_video) continue;
        lastVideo=now;
        outageReported=false;
        NDIlib_compressed_packet_t packet{};
        size_t bytes=video.data_size_in_bytes>0?video.data_size_in_bytes:0;
        if(video.p_data && bytes>=sizeof(packet)) std::memcpy(&packet,video.p_data,sizeof(packet));
        const auto header=packet.version>0?static_cast<size_t>(packet.version):0;
        bool valid=video.xres==1920 && video.yres==1080 &&
            header>=sizeof(packet) && header<=bytes &&
            packet.fourCC==NDIlib_compressed_FourCC_type_H264 &&
            packet.data_size<=bytes-header &&
            packet.extra_data_size<=bytes-header-packet.data_size;
        if(valid) {
            const auto* payload=video.p_data+header;
            const auto* extra=payload+packet.data_size;
            valid=annexb(payload,packet.data_size) &&
                (!packet.extra_data_size || annexb(extra,packet.extra_data_size));
            bool key=(packet.flags&NDIlib_compressed_packet_flags_keyframe)!=0;
            if(valid && (started||key)) {
                if(!started) std::fprintf(stderr,"first stream=%dx%d nominal=%d/%d\n",video.xres,video.yres,video.frame_rate_N,video.frame_rate_D);
                auto nanos=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
                if(!service) std::fprintf(stderr,"packet,%lld,%lld,%u,%d\n",(long long)nanos,(long long)packet.pts,packet.data_size,key);
                if(output.submit(payload,packet.data_size,extra,packet.extra_data_size)) {
                    started=true;
                    nextKeyframeRequest=Clock::now()+std::chrono::seconds(5);
                    ++count;
                    keys+=key;
                } else {
                    std::fprintf(stderr,"H.264 output queue full or downstream closed\n");
                    status=1;
                }
            } else if(valid) ++skipped;
        }
        if(!valid && ++invalid<=3) std::fprintf(stderr,"unexpected frame %dx%d fourcc=%08x bytes=%zu packet=%08x data=%u extra=%u\n",
            video.xres,video.yres,unsigned(video.FourCC),bytes,unsigned(packet.fourCC),packet.data_size,packet.extra_data_size);
        NDIlib_recv_free_video_v2(receiver,&video);
        if(status || invalid>=3) break;
    }
    NDIlib_recv_performance_t total{}, dropped{};
    NDIlib_recv_get_performance(receiver,&total,&dropped);
    NDIlib_recv_connect(receiver,nullptr);
    output.finish();
    std::fprintf(stderr,"packets=%u keys=%u skipped=%u invalid=%u sdk_total=%lld sdk_drops=%lld\n",
       count,keys,skipped,invalid,(long long)total.video_frames,(long long)dropped.video_frames);
    return status || output.failed() || invalid || !count || std::fflush(stdout)!=0;
}
int main(int argc,char** argv) {
    if(argc!=3) { std::fprintf(stderr,"usage: hx-high SOURCE SECONDS\n"); return 2; }
    int seconds=std::atoi(argv[2]);
    if(seconds<0 || seconds>300 || (!seconds && !std::getenv("PINDI_HX_SERVICE")) || !NDIlib_initialize()) return 2;
    std::signal(SIGPIPE,SIG_IGN);
    std::setvbuf(stdout,nullptr,_IONBF,0);
    auto finder=NDIlib_find_create_v2(nullptr);
    NDIlib_recv_instance_t receiver=nullptr;
    auto deadline=Clock::now()+std::chrono::seconds(6);
    while(finder && !receiver && Clock::now()<deadline) {
        NDIlib_find_wait_for_sources(finder,250);
        uint32_t count=0;
        auto sources=NDIlib_find_get_current_sources(finder,&count);
        for(unsigned i=0;i<count;++i) {
            if(std::strcmp(argv[1],sources[i].p_ndi_name)) continue;
            NDIlib_recv_create_v3_t options{};
            options.source_to_connect_to=sources[i];
            options.color_format=static_cast<NDIlib_recv_color_format_e>(NDIlib_recv_color_format_ex_compressed_v3);
            options.bandwidth=NDIlib_recv_bandwidth_highest;
            options.allow_video_fields=true;
            receiver=NDIlib_recv_create_v4(&options,nullptr);
            break;
        }
    }
    if(!receiver) std::fprintf(stderr,"could not open source %s\n",argv[1]);
    int status=receiver?capture(receiver,seconds):1;
    if(receiver) NDIlib_recv_destroy(receiver);
    if(finder) NDIlib_find_destroy(finder);
    NDIlib_destroy();
    return status;
}
