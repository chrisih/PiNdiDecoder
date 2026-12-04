#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <cstdint>
#include <time.h>
#include <sys/resource.h>
#include <climits>
#include <initializer_list>

namespace {
struct AVCodec;
using Lookup = void* (*)(void*, const char*);
using ById = const AVCodec* (*)(int);
using ByName = const AVCodec* (*)(const char*);
std::atomic<bool> enabled{false};
std::atomic<ById> originalId{nullptr};
std::atomic<ByName> originalName{nullptr};
struct AVCodecContext;
// Public AVPacket prefix in FFmpeg 7 (libavcodec ABI 61).
struct AVPacket { void* buf; int64_t pts,dts; uint8_t* data; int size; int stream_index; int flags; };
struct AVFrame;
struct AVDictionary;
using Open = int (*)(AVCodecContext*, const AVCodec*, AVDictionary**);
using Send = int (*)(AVCodecContext*, const AVPacket*);
using Receive = int (*)(AVCodecContext*, AVFrame*);
using Flush = void (*)(AVCodecContext*);
using DictSet = int (*)(AVDictionary**, const char*, const char*, int);
using DictFree = void (*)(AVDictionary**);
std::atomic<Open> originalOpen{nullptr};
std::atomic<Send> originalSend{nullptr};
std::atomic<Receive> originalReceive{nullptr};
std::atomic<Flush> originalFlush{nullptr};
std::atomic<DictSet> dictSet{nullptr};
std::atomic<DictFree> dictFree{nullptr};
std::atomic<const AVCodec*> selectedHardware{nullptr};
std::atomic<AVCodecContext*> activeContext{nullptr};
struct Counts {
    unsigned ok=0, again=0, eof=0, error=0, slow=0;
    long long maxUs=0;
    int lastError=0;
    void add(int r, long long us) {
        if (r>=0) ++ok;
        else if (r==-EAGAIN) ++again;
        else if (r==-541478725) ++eof;
        else { ++error; lastError=r; }
        if (us>=100000) ++slow;
        if (us>maxUs) maxUs=us;
    }
};
using Clock = std::chrono::steady_clock;
std::mutex statsMutex;
Counts sends, receives;
unsigned flushes=0, nullPackets=0;
auto lastReport=Clock::now();
bool trace=false;
bool packetTrace=false;
std::atomic<bool> packetAbiOk{false};
thread_local Clock::time_point previousEnd{};
thread_local long long previousCpu=0;
long long threadCpuUs() { timespec t{}; if(clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t)) return 0; return t.tv_sec*1000000LL+t.tv_nsec/1000; }
bool forceHardware=false;
Clock::time_point lastSend{};
long long maxGapUs=0;
using OptGet = int (*)(void*,const char*,int,int64_t*);
std::atomic<OptGet> optGet{nullptr};
void report(bool sending, int r, Clock::time_point start, bool nullPacket=false) {
    if (!trace) return;
    auto now=Clock::now();
    auto us=std::chrono::duration_cast<std::chrono::microseconds>(now-start).count();
    std::lock_guard<std::mutex> lock(statsMutex);
    (sending?sends:receives).add(r,us);
    if (sending) {
        if (lastSend != Clock::time_point{}) {
            auto gap=std::chrono::duration_cast<std::chrono::microseconds>(start-lastSend).count();
            if (gap>maxGapUs) maxGapUs=gap;
        }
        lastSend=start;
    }
    if (nullPacket) ++nullPackets;
    if (now-lastReport<std::chrono::seconds(1)) return;
    std::fprintf(stderr,"[hwdec stats] send ok=%u again=%u eof=%u err=%u last=%d slow=%u max_ms=%.1f null=%u | recv ok=%u again=%u eof=%u err=%u last=%d slow=%u max_ms=%.1f | flush=%u gap_ms=%.1f\n",
        sends.ok,sends.again,sends.eof,sends.error,sends.lastError,sends.slow,sends.maxUs/1000.0,nullPackets,
        receives.ok,receives.again,receives.eof,receives.error,receives.lastError,receives.slow,receives.maxUs/1000.0,flushes,maxGapUs/1000.0);
    sends={}; receives={}; flushes=0; nullPackets=0; maxGapUs=0; lastReport=now;
}
int openCodec(AVCodecContext* ctx,const AVCodec* codec,AVDictionary** options) {
    auto fn=originalOpen.load();
    if (codec && codec==selectedHardware.load()) {
        auto set=dictSet.load();
        AVDictionary* local=nullptr;
        auto opts=options?options:&local;
        auto get=optGet.load();
        const char* keys[]={"num_output_buffers","num_capture_buffers"};
        for (auto key:keys) {
            const char* env=std::getenv(std::strcmp(key,"num_output_buffers")==0?"PINDI_HW_OUTPUT_BUFFERS":"PINDI_HW_CAPTURE_BUFFERS");
            if (!env) continue;
            char* end=nullptr;
            long n=std::strtol(env,&end,10);
            if (set && *env && !*end && n>=4 && n<=64) {
                int r=set(opts,key,env,0);
                std::fprintf(stderr,"[hwdec] option %s=%s result=%d\n",key,env,r);
            } else std::fprintf(stderr,"[hwdec] cannot set %s (requires av_dict_set and count 4..64)\n",key);
        }
        int r=fn(ctx,codec,opts);
        std::fprintf(stderr,"[hwdec] avcodec_open2 result=%d\n",r);
        if (r>=0) {
            activeContext.store(ctx);
            for (auto key:keys) {
                int64_t value=0;
                int status=get?get(ctx,key,1,&value):-1;
                std::fprintf(stderr,"[hwdec] effective %s=%lld status=%d\n",key,static_cast<long long>(value),status);
            }
        }
        if(local) if(auto freeDict=dictFree.load()) freeDict(&local);
        return r;
    }
    AVDictionary* local=nullptr;
    auto opts=options?options:&local;
    auto set=dictSet.load();
    auto get=optGet.load();
    if(trace && !forceHardware && set) {
        if(auto n=std::getenv("PINDI_SW_THREADS")) {
            if(std::strlen(n)==1 && n[0]>='1' && n[0]<='4')
                std::fprintf(stderr,"[swtrace] threads=%s status=%d\n",n,set(opts,"threads",n,0));
        }
        if(auto mode=std::getenv("PINDI_SW_THREAD_TYPE")) {
            if(std::strcmp(mode,"slice")==0 || std::strcmp(mode,"frame")==0)
                std::fprintf(stderr,"[swtrace] thread_type=%s status=%d\n",mode,set(opts,"thread_type",mode,0));
        }
    }
    int r=fn(ctx,codec,opts);
    if (trace && r>=0) {
        activeContext.store(ctx);
        for(auto key:{"threads","thread_type"}) {
            int64_t value=0;
            int status=get?get(ctx,key,0,&value):-1;
            std::fprintf(stderr,"[swtrace] effective %s=%lld status=%d\n",key,static_cast<long long>(value),status);
        }
    }
    if(local) if(auto freeDict=dictFree.load()) freeDict(&local);
    return r;
}
int sendPacket(AVCodecContext* ctx,const AVPacket* packet) {
    auto start=Clock::now();
    bool detail=packetTrace && packetAbiOk.load() && ctx==activeContext.load();
    auto cpu=detail?threadCpuUs():0;
    auto gap=previousEnd==Clock::time_point{}?0:std::chrono::duration_cast<std::chrono::microseconds>(start-previousEnd).count();
    int size=detail && packet?packet->size:0;
    int flags=detail && packet?packet->flags:0;
    int64_t pts=detail && packet?packet->pts:INT64_MIN, dts=detail && packet?packet->dts:INT64_MIN;
    int r=originalSend.load()(ctx,packet);
    if(detail) {
        auto end=Clock::now(); auto endCpu=threadCpuUs();
        std::fprintf(stderr,"[packet] size=%d key=%d pts=%lld dts=%lld gap_us=%lld gap_cpu_us=%lld send_us=%lld send_cpu_us=%lld rc=%d null=%d\n",size,flags&1,(long long)pts,(long long)dts,(long long)gap,previousEnd==Clock::time_point{}?0LL:cpu-previousCpu,(long long)std::chrono::duration_cast<std::chrono::microseconds>(end-start).count(),endCpu-cpu,r,!packet);
        previousEnd=Clock::now(); previousCpu=threadCpuUs();
    }
    if (ctx==activeContext.load()) report(true,r,start,!packet);
    return r;
}
int receiveFrame(AVCodecContext* ctx,AVFrame* frame) {
    auto start=Clock::now();
    auto cpu=packetTrace?threadCpuUs():0;
    int r=originalReceive.load()(ctx,frame);
    if(packetTrace && packetAbiOk.load() && ctx==activeContext.load()) std::fprintf(stderr,"[frame] rc=%d recv_us=%lld cpu_us=%lld\n",r,(long long)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count(),threadCpuUs()-cpu);
    if (ctx==activeContext.load()) report(false,r,start);
    return r;
}
void flushCodec(AVCodecContext* ctx) {
    if (trace && ctx==activeContext.load()) {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++flushes;
        std::fprintf(stderr,"[hwdec] avcodec_flush_buffers\n");
    }
    originalFlush.load()(ctx);
}
Lookup realLookup() {
    static auto fn = reinterpret_cast<Lookup>(dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17"));
    return fn;
}
const AVCodec* hardware() {
    auto fn = originalName.load();
    auto codec = fn ? fn("h264_v4l2m2m") : nullptr;
    std::fprintf(stderr, "[hwdec] %s\n", codec ? "selected h264_v4l2m2m" : "hardware decoder unavailable; using original lookup");
    if (codec) selectedHardware.store(codec);
    return codec;
}
const AVCodec* byId(int id) {
    const auto fn=originalId.load();
    const auto* codec=fn?fn(id):nullptr;
    const auto byName=originalName.load();
    if(forceHardware && codec && byName && codec==byName("h264"))
        if(auto replacement=hardware()) return replacement;
    return codec;
}
const AVCodec* byName(const char* name) {
    if (forceHardware && name && std::strcmp(name, "h264") == 0) if (auto c = hardware()) return c;
    auto fn = originalName.load();
    return fn ? fn(name) : nullptr;
}
}
extern "C" void pindi_enable_hwdec(bool hardware) {
    forceHardware=hardware;
    trace=std::getenv("PINDI_HW_TRACE") && std::strcmp(std::getenv("PINDI_HW_TRACE"),"1")==0;
    packetTrace=std::getenv("PINDI_PACKET_TRACE") && std::strcmp(std::getenv("PINDI_PACKET_TRACE"),"1")==0;
    enabled.store(true);
    std::fprintf(stderr, "[hwdec] %s mode enabled\n",hardware?"experimental H264 lookup override":"software trace");
}
extern "C" __attribute__((visibility("hidden"), used)) Lookup pindi_hwdec_real_lookup() {
    return realLookup();
}

// glibc uses the caller's return address for RTLD_NEXT. Preserve x30 when
// forwarding that case on AArch64, independently of compiler tail calls.
asm(
    ".text\n"
    ".balign 4\n"
    ".globl dlsym\n"
    ".type dlsym, %function\n"
    "dlsym:\n"
    "hint #34\n"
    "cmn x0, #1\n"
    "b.ne pindi_hwdec_lookup\n"
    "stp x0, x1, [sp, #-32]!\n"
    "str x30, [sp, #16]\n"
    "bl pindi_hwdec_real_lookup\n"
    "mov x16, x0\n"
    "ldr x30, [sp, #16]\n"
    "ldp x0, x1, [sp], #32\n"
    "cbz x16, 1f\n"
    "br x16\n"
    "1: mov x0, xzr\n"
    "ret\n"
    ".size dlsym, .-dlsym\n"
);

extern "C" __attribute__((visibility("hidden"), used)) void* pindi_hwdec_lookup(void* handle, const char* name) noexcept {
    auto lookup = realLookup();
    if (!lookup) return nullptr;
    auto result = lookup(handle, name);
    if (!enabled.load() || !result) return result;
    if (std::strcmp(name,"avcodec_open2")==0) {
        originalOpen.store(reinterpret_cast<Open>(result));
        dictSet.store(reinterpret_cast<DictSet>(lookup(handle,"av_dict_set")));
        dictFree.store(reinterpret_cast<DictFree>(lookup(handle,"av_dict_free")));
        optGet.store(reinterpret_cast<OptGet>(lookup(handle,"av_opt_get_int")));
        return reinterpret_cast<void*>(&openCodec);
    }
    if (std::strcmp(name,"avcodec_send_packet")==0) {
        if(packetTrace) {
            using Version=unsigned (*)();
            auto version=reinterpret_cast<Version>(lookup(handle,"avcodec_version"));
            packetAbiOk.store(version && (version()>>16)==61);
            std::fprintf(stderr,"[packet] FFmpeg ABI 61 verified=%d\n",int(packetAbiOk.load()));
        }
        originalSend.store(reinterpret_cast<Send>(result));
        return reinterpret_cast<void*>(&sendPacket);
    }
    if (std::strcmp(name,"avcodec_receive_frame")==0) {
        originalReceive.store(reinterpret_cast<Receive>(result));
        return reinterpret_cast<void*>(&receiveFrame);
    }
    if (std::strcmp(name,"avcodec_flush_buffers")==0) {
        originalFlush.store(reinterpret_cast<Flush>(result));
        return reinterpret_cast<void*>(&flushCodec);
    }
    if (std::strcmp(name, "avcodec_find_decoder") == 0) {
        auto named = reinterpret_cast<ByName>(lookup(handle, "avcodec_find_decoder_by_name"));
        if (!named) return result;
        originalName.store(named);
        originalId.store(reinterpret_cast<ById>(result));
        return reinterpret_cast<void*>(&byId);
    }
    if (std::strcmp(name, "avcodec_find_decoder_by_name") == 0) {
        originalName.store(reinterpret_cast<ByName>(result));
        return reinterpret_cast<void*>(&byName);
    }
    return result;
}
