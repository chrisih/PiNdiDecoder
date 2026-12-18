#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <Processing.NDI.Lib.h>
#include <Processing.NDI.Advanced.h>
#include "direct_player.hpp"
#include "fast_copy.hpp"
#include "ndi_bandwidth.h"
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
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
#include <string>
#include <thread>
#include <utility>

using Clock = std::chrono::steady_clock;
static volatile std::sig_atomic_t runningSignal = 1;
static void handleStop(int) { runningSignal = 0; }
// H.264 access unit delimiter. Appending it ends the current picture for FFmpeg's
// raw H.264 parser immediately instead of when the next packet arrives.
static constexpr unsigned char accessUnitDelimiter[]={0,0,0,1,9,0xf0};

class PacketWriter {
    struct Packet {
        hx_direct::AlignedBufferPool::Block block{};
        size_t size=0;
        Clock::time_point queued;
    };
    hx_direct::AlignedBufferPool pool;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Packet> pending;
    size_t pendingBytes=0, peak=0;
    bool closed=false;
    std::atomic<bool> writeFailed{false};
    std::atomic<unsigned> written{0};
    int64_t maxWriteUs=0;
    unsigned slowWrites=0;
    const bool framed;
    std::thread worker;

    void run() {
        for(;;) {
            Packet data;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock,[&]{return closed || !pending.empty();});
                if(pending.empty()) break;
                data=pending.front();
                pending.pop_front();
                pendingBytes-=data.size;
            }
            auto start=Clock::now();
            const int64_t header[]={static_cast<int64_t>(data.size),hx_direct::steadyUs(data.queued)};
            const bool headerOk=!framed || std::fwrite(header,sizeof(header),1,stdout)==1;
            const size_t n=headerOk?std::fwrite(data.block.data,1,data.size,stdout):0;
            pool.release(data.block);
            if(n!=data.size) {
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
    static constexpr size_t maxPackets=64;
    static constexpr size_t maxBytes=8*1024*1024;
    enum class Result { queued, full, failed };
    explicit PacketWriter(bool withTimestamps):framed(withTimestamps),worker([this]{run();}) {}
    ~PacketWriter() {
        finish();
        for(auto& item:pending) pool.release(item.block);
    }
    bool failed() const { return writeFailed.load(); }
    unsigned writtenCount() const { return written.load(); }
    size_t depth() {
        std::lock_guard lock(mutex);
        return pending.size();
    }
    Clock::duration oldestAge(Clock::time_point now) {
        std::lock_guard lock(mutex);
        return pending.empty()?Clock::duration::zero():now-pending.front().queued;
    }
    // Drops packets that have not reached the decoder pipe yet.
    size_t flush() {
        std::deque<Packet> dropped;
        {
            std::lock_guard lock(mutex);
            dropped.swap(pending);
            pendingBytes=0;
        }
        const size_t n=dropped.size();
        for(auto& item:dropped) pool.release(item.block);
        return n;
    }
    Result submit(const unsigned char* payload,size_t size,const unsigned char* extra,size_t extraSize,
                  bool delimiter,Clock::time_point receivedAt) {
        const size_t suffix=delimiter?sizeof(accessUnitDelimiter):0;
        if(size>maxBytes-suffix || extraSize>maxBytes-suffix-size) return Result::full;
        const size_t total=size+extraSize+suffix;
        {
            std::lock_guard lock(mutex);
            if(failed()) return Result::failed;
            if(pending.size()>=maxPackets || total>maxBytes-pendingBytes) return Result::full;
        }
        auto blk=pool.acquire(total+64);
        if(!blk.data) return Result::failed;
        if(extraSize) fast_copy::copy_nt_64b(blk.data,extra,extraSize);
        fast_copy::copy_nt_64b(blk.data+extraSize,payload,size);
        if(suffix) std::memcpy(blk.data+extraSize+size,accessUnitDelimiter,suffix);
        {
            std::lock_guard lock(mutex);
            if(failed()) { pool.release(blk); return Result::failed; }
            if(pending.size()>=maxPackets || total>maxBytes-pendingBytes) { pool.release(blk); return Result::full; }
            pending.push_back(Packet{blk,total,receivedAt});
            pendingBytes+=total;
            if(pending.size()>peak) peak=pending.size();
        }
        ready.notify_one();
        return Result::queued;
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
            written.load(),peak,(long long)maxWriteUs,slowWrites);
    }
};

static bool annexb(const unsigned char* data, size_t size) {
    return size>=4 && data[0]==0 && data[1]==0 &&
        (data[2]==1 || (data[2]==0 && data[3]==1));
}
// Length of a leading access unit delimiter NAL, so the appended delimiter is not duplicated.
static size_t leadingDelimiter(const unsigned char* data,size_t size) {
    const size_t header=data[2]==1?3:4;
    if(size<=header || (data[header]&0x1f)!=9) return 0;
    for(size_t i=header+1;i+3<=size;++i) {
        if(data[i]==0 && data[i+1]==0 && data[i+2]==1)
            return data[i-1]==0?i-1:i;
    }
    return 0;
}
static std::string fourccText(unsigned value) {
    std::string text;
    for(int i=0;i<4;++i) {
        const char c=static_cast<char>((value>>(8*i))&0xff);
        text+=c>=0x21 && c<=0x7e ? c : '?';
    }
    return text;
}
static long envLong(const char* name,long fallback,long low,long high) {
    const char* value=std::getenv(name);
    if(!value) return fallback;
    const long parsed=std::strtol(value,nullptr,10);
    return parsed>=low && parsed<=high ? parsed : fallback;
}
static bool isSpeedhq(unsigned fourcc) {
    const auto upper=[](unsigned c){return c>='a' && c<='z'?c-32:c;};
    return upper(fourcc&0xff)=='S' && upper((fourcc>>8)&0xff)=='H' && upper((fourcc>>16)&0xff)=='Q';
}
static bool waitForHandoffGo() {
    const char* waitGo=std::getenv("PINDI_HX_WAIT_GO");
    if(!waitGo || !*waitGo || std::strcmp(waitGo,"0")==0) return true;
    while(runningSignal) {
        struct pollfd pfd{};
        pfd.fd=STDIN_FILENO;
        pfd.events=POLLIN;
        const int prc=poll(&pfd,1,100);
        if(prc>0 && (pfd.revents&(POLLIN|POLLHUP|POLLERR))) {
            char ch=0;
            const ssize_t ignored=read(STDIN_FILENO,&ch,1);
            (void)ignored;
            return runningSignal!=0;
        }
    }
    return false;
}

static int capture(NDIlib_recv_instance_t receiver, int seconds, bool directDrm, bool hevc) {
    const bool detectHevc=std::getenv("PINDI_HX_DETECT_HEVC")!=nullptr;
    const bool service=directDrm || std::getenv("PINDI_HX_SERVICE")!=nullptr;
    // Older queued packets are discarded and playback restarts at the next keyframe.
    const auto budget=std::chrono::milliseconds(envLong("PINDI_HX_MAX_QUEUE_MS",100,20,2000));
    const char* audSetting=std::getenv("PINDI_HX_AUD");
    const bool delimiter=!hevc && (!audSetting || std::strcmp(audSetting,"0")!=0);
    auto deadline=seconds?Clock::now()+std::chrono::seconds(seconds):Clock::time_point::max();
    auto nextStats=Clock::now()+std::chrono::seconds(1);
    auto nextKeyframeRequest=Clock::now()+std::chrono::seconds(6);
    unsigned count=0, keys=0, skipped=0, invalid=0, received=0, flushes=0, resyncDropped=0;
    std::unique_ptr<PacketWriter> output;
    if(!directDrm) output=std::make_unique<PacketWriter>(hevc);
    std::unique_ptr<hx_direct::V4l2DrmPipeline> direct;
    bool started=false, resync=false, formatReported=false;
    const auto captureStart=Clock::now();
    auto lastVideo=captureStart;
    Clock::duration maxReceiveGap{};
    bool hadVideo=false;
    bool outageReported=false;
    bool earlyKeyframe=false;
    int status=0;
    const auto downstreamFailed=[&]() {
        if(directDrm) return direct && direct->failed();
        return output && output->failed();
    };
    const auto oldestQueueAge=[&](Clock::time_point now) {
        if(directDrm) return direct?direct->oldestAge(now):Clock::duration::zero();
        return output?output->oldestAge(now):Clock::duration::zero();
    };
    const auto queueDepth=[&]() -> size_t {
        if(directDrm) return direct?direct->depth():0;
        return output?output->depth():0;
    };
    const auto writtenTotal=[&]() -> unsigned {
        if(directDrm) return direct?direct->writtenCount():0;
        return output?output->writtenCount():0;
    };
    const auto startResync=[&](Clock::time_point now,const char* reason,size_t extra) {
        const size_t flushed=directDrm?(direct?direct->flush():0):(output?output->flush():0);
        const size_t dropped=flushed+extra;
        resyncDropped+=dropped;
        ++flushes;
        resync=true;
        std::fprintf(stderr,"receiver_event reason=%s budget_ms=%lld dropped=%zu\n",reason,(long long)budget.count(),dropped);
        NDIlib_recv_request_keyframe(receiver);
        nextKeyframeRequest=now+std::chrono::seconds(1);
    };
    std::fprintf(stderr,"receiver_config mode=%s max_queue_ms=%lld access_unit_delimiter=%d\n",
        directDrm?"v4l2_drm":"pipe",(long long)budget.count(),int(delimiter));
    while(runningSignal && Clock::now()<deadline && !downstreamFailed()) {
        if(service && Clock::now()>=nextStats) {
            NDIlib_recv_performance_t dropped{};
            NDIlib_recv_queue_t sdkQueue{};
            NDIlib_recv_get_queue(receiver,&sdkQueue);
            NDIlib_recv_get_performance(receiver,nullptr,&dropped);
            const auto age=std::chrono::duration_cast<std::chrono::milliseconds>(oldestQueueAge(Clock::now())).count();
            std::fprintf(stderr,"receiver_stats packets=%u received=%u written=%u queue_age_ms=%lld flushes=%u resync_dropped=%u "
                         "sdk_video_drops=%lld queue_video=%zu connections=%d sdk_queue_video=%lld max_rx_gap_us=%lld\n",
                         count,received,writtenTotal(),(long long)age,flushes,resyncDropped,
                         (long long)dropped.video_frames,queueDepth(),NDIlib_recv_get_no_connections(receiver),
                         (long long)sdkQueue.video_frames,
                         (long long)std::chrono::duration_cast<std::chrono::microseconds>(maxReceiveGap).count());
            maxReceiveGap={};
            std::fflush(stderr);
            nextStats=Clock::now()+std::chrono::milliseconds(200);
        }
        const auto keyframeNow=Clock::now();
        const bool hevcGap=hevc && started && !resync && !earlyKeyframe &&
            keyframeNow-lastVideo>=std::chrono::milliseconds(750);
        if((keyframeNow>=nextKeyframeRequest || hevcGap) &&
           NDIlib_recv_get_no_connections(receiver)>0) {
            std::fprintf(stderr,"requested_keyframe reason=%s\n",
                         hevcGap?"hevc_short_silence":resync?"backlog_resync":"no_video");
            NDIlib_recv_request_keyframe(receiver);
            earlyKeyframe=earlyKeyframe || hevcGap;
            nextKeyframeRequest=keyframeNow+std::chrono::seconds(resync?1:5);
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
        if(hadVideo) maxReceiveGap=std::max(maxReceiveGap,now-lastVideo);
        hadVideo=true;
        lastVideo=now;
        outageReported=false;
        earlyKeyframe=false;
        const unsigned fourcc=unsigned(video.FourCC);
        const bool progressive=video.frame_format_type==NDIlib_frame_format_type_progressive;
        const bool passthrough=!isSpeedhq(fourcc) && progressive;
        const bool routeHevc=detectHevc && !hevc &&
            (fourcc==NDIlib_FourCC_video_type_ex_HEVC_highest_bandwidth ||
             fourcc==NDIlib_FourCC_video_type_ex_HEVC_lowest_bandwidth);
        if(!formatReported || !passthrough || routeHevc) {
            formatReported=true;
            std::fprintf(stderr,"source_format fourcc=%s width=%d height=%d rate=%d/%d progressive=%d\n",
                fourccText(fourcc).c_str(),video.xres,video.yres,video.frame_rate_N,video.frame_rate_D,int(progressive));
            std::fflush(stderr);
        }
        if(routeHevc) {
            NDIlib_recv_free_video_v2(receiver,&video);
            status=3;
            break;
        }
        if(!passthrough) {
            // Full NDI and interlaced sources are handed back to the supervisor for another player.
            NDIlib_recv_free_video_v2(receiver,&video);
            status=3;
            break;
        }
        NDIlib_compressed_packet_t packet{};
        size_t bytes=video.data_size_in_bytes>0?video.data_size_in_bytes:0;
        if(video.p_data && bytes>=sizeof(packet)) std::memcpy(&packet,video.p_data,sizeof(packet));
        const auto header=packet.version>0?static_cast<size_t>(packet.version):0;
        bool valid=video.xres==1920 && video.yres==1080 &&
            header>=sizeof(packet) && header<=bytes &&
            packet.fourCC==(hevc?NDIlib_compressed_FourCC_type_HEVC:NDIlib_compressed_FourCC_type_H264) &&
            packet.data_size<=bytes-header &&
            packet.extra_data_size<=bytes-header-packet.data_size;
        if(valid) {
            const auto* payload=video.p_data+header;
            const auto* extra=payload+packet.data_size;
            valid=annexb(payload,packet.data_size) &&
                (!packet.extra_data_size || annexb(extra,packet.extra_data_size));
            bool key=(packet.flags&NDIlib_compressed_packet_flags_keyframe)!=0;
            if(valid) ++received;
            if(valid && (started||key)) {
                if(started && oldestQueueAge(now)>budget) startResync(now,"backlog_flush",0);
                if(resync && !key) {
                    ++resyncDropped;
                } else {
                    if(!started) {
                        std::fprintf(stderr,"first stream=%dx%d nominal=%d/%d\n",
                            video.xres,video.yres,video.frame_rate_N,video.frame_rate_D);
                        std::fflush(stderr);
                        if(directDrm) {
                            if(!waitForHandoffGo()) {
                                NDIlib_recv_free_video_v2(receiver,&video);
                                break;
                            }
                            direct=std::make_unique<hx_direct::V4l2DrmPipeline>();
                            const int initRc=direct->init(video.frame_rate_N,video.frame_rate_D);
                            if(initRc!=0) {
                                NDIlib_recv_free_video_v2(receiver,&video);
                                status=initRc;
                                break;
                            }
                        }
                    }
                    auto nanos=std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
                    if(!service) std::fprintf(stderr,"packet,%lld,%lld,%u,%d\n",(long long)nanos,(long long)packet.pts,packet.data_size,key);
                    const size_t skip=delimiter?leadingDelimiter(payload,packet.data_size):0;
                    if(directDrm) {
                        switch(direct->submit(payload+skip,packet.data_size-skip,extra,packet.extra_data_size,delimiter,now)) {
                        case hx_direct::V4l2DrmPipeline::Result::queued:
                            started=true;
                            resync=false;
                            nextKeyframeRequest=Clock::now()+std::chrono::seconds(5);
                            ++count;
                            keys+=key;
                            break;
                        case hx_direct::V4l2DrmPipeline::Result::full:
                            startResync(now,"queue_full",1);
                            break;
                        case hx_direct::V4l2DrmPipeline::Result::failed:
                            std::fprintf(stderr,"V4L2/DRM downstream failed\n");
                            status=direct->errorCode();
                            break;
                        }
                    } else {
                        switch(output->submit(payload+skip,packet.data_size-skip,extra,packet.extra_data_size,delimiter,now)) {
                        case PacketWriter::Result::queued:
                            started=true;
                            resync=false;
                            nextKeyframeRequest=Clock::now()+std::chrono::seconds(5);
                            ++count;
                            keys+=key;
                            break;
                        case PacketWriter::Result::full:
                            startResync(now,"queue_full",1);
                            break;
                        case PacketWriter::Result::failed:
                            std::fprintf(stderr,"%s downstream closed\n",hevc?"HEVC":"H.264");
                            status=1;
                            break;
                        }
                    }
                }
            } else if(valid) ++skipped;
        }
        if(!valid && ++invalid<=3) std::fprintf(stderr,"unexpected frame %dx%d fourcc=%08x bytes=%zu packet=%08x data=%u extra=%u\n",
            video.xres,video.yres,unsigned(video.FourCC),bytes,unsigned(packet.fourCC),packet.data_size,packet.extra_data_size);
        NDIlib_recv_free_video_v2(receiver,&video);
        if(status || invalid>=3) break;
    }
    if(direct && direct->failed() && !status) status=direct->errorCode();
    NDIlib_recv_performance_t total{}, dropped{};
    NDIlib_recv_get_performance(receiver,&total,&dropped);
    NDIlib_recv_connect(receiver,nullptr);
    if(direct) direct->shutdown();
    if(output) output->finish();
    std::fprintf(stderr,"packets=%u keys=%u skipped=%u invalid=%u flushes=%u resync_dropped=%u sdk_total=%lld sdk_drops=%lld\n",
       count,keys,skipped,invalid,flushes,resyncDropped,(long long)total.video_frames,(long long)dropped.video_frames);
    if(status) return status;
    if(!runningSignal) return 0;
    if(directDrm) return invalid || !count;
    return output->failed() || invalid || !count || std::fflush(stdout)!=0;
}
int main(int argc,char** argv) {
    if(argc==2 && std::strcmp(argv[1],"--check-drm")==0) return 0;
    const bool directDrm=(argc==3 && std::strcmp(argv[1],"--drm")==0);
    const bool hevc=argc==3 && std::strcmp(argv[1],"--hevc-pipe")==0;
    if(!directDrm && argc!=3) {
        std::fprintf(stderr,"usage: hx-high SOURCE SECONDS | hx-high --drm SOURCE | hx-high --hevc-pipe SOURCE\n");
        return 2;
    }
    const char* sourceName=(directDrm || hevc)?argv[2]:argv[1];
    int seconds=(directDrm || hevc)?0:std::atoi(argv[2]);
    if(!directDrm && !hevc && (seconds<0 || seconds>300 || (!seconds && !std::getenv("PINDI_HX_SERVICE")))) return 2;
    if(!NDIlib_initialize()) return 2;
    std::signal(SIGPIPE,SIG_IGN);
    std::signal(SIGINT,handleStop);
    std::signal(SIGTERM,handleStop);
    if(!directDrm) {
        std::setvbuf(stdout,nullptr,_IONBF,0);
#ifdef F_SETPIPE_SZ
        (void)fcntl(STDOUT_FILENO,F_SETPIPE_SZ,32768);
#endif
    }
    auto finder=NDIlib_find_create_v2(nullptr);
    NDIlib_recv_instance_t receiver=nullptr;
    auto deadline=Clock::now()+std::chrono::seconds(6);
    while(runningSignal && finder && !receiver && Clock::now()<deadline) {
        NDIlib_find_wait_for_sources(finder,250);
        uint32_t count=0;
        auto sources=NDIlib_find_get_current_sources(finder,&count);
        for(unsigned i=0;i<count;++i) {
            if(std::strcmp(sourceName,sources[i].p_ndi_name)) continue;
            NDIlib_recv_create_v3_t options{};
            options.source_to_connect_to=sources[i];
            options.color_format=static_cast<NDIlib_recv_color_format_e>((hevc || std::getenv("PINDI_HX_DETECT_HEVC"))?NDIlib_recv_color_format_ex_compressed_v4:NDIlib_recv_color_format_ex_compressed_v3);
            options.bandwidth=pindi_video_bandwidth(true);
            options.allow_video_fields=true;
            receiver=NDIlib_recv_create_v4(&options,nullptr);
            break;
        }
    }
    if(!receiver && runningSignal) std::fprintf(stderr,"could not open source %s\n",sourceName);
    int status=receiver?capture(receiver,seconds,directDrm,hevc):(runningSignal?1:0);
    if(receiver) NDIlib_recv_destroy(receiver);
    if(finder) NDIlib_find_destroy(finder);
    NDIlib_destroy();
    return status;
}
