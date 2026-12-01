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

namespace {
struct AVCodec;
using Lookup = void* (*)(void*, const char*);
using ById = const AVCodec* (*)(int);
using ByName = const AVCodec* (*)(const char*);
std::atomic<bool> enabled{false};
std::atomic<ById> originalId{nullptr};
std::atomic<ByName> originalName{nullptr};
struct AVCodecContext;
struct AVPacket;
struct AVFrame;
struct AVDictionary;
using Open = int (*)(AVCodecContext*, const AVCodec*, AVDictionary**);
using Send = int (*)(AVCodecContext*, const AVPacket*);
using Receive = int (*)(AVCodecContext*, AVFrame*);
using Flush = void (*)(AVCodecContext*);
using DictSet = int (*)(AVDictionary**, const char*, const char*, int);
std::atomic<Open> originalOpen{nullptr};
std::atomic<Send> originalSend{nullptr};
std::atomic<Receive> originalReceive{nullptr};
std::atomic<Flush> originalFlush{nullptr};
std::atomic<DictSet> dictSet{nullptr};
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
void report(bool sending, int r, Clock::time_point start, bool nullPacket=false) {
    if (!trace) return;
    auto now=Clock::now();
    auto us=std::chrono::duration_cast<std::chrono::microseconds>(now-start).count();
    std::lock_guard<std::mutex> lock(statsMutex);
    (sending?sends:receives).add(r,us);
    if (nullPacket) ++nullPackets;
    if (now-lastReport<std::chrono::seconds(1)) return;
    std::fprintf(stderr,"[hwdec stats] send ok=%u again=%u eof=%u err=%u last=%d slow=%u max_ms=%.1f null=%u | recv ok=%u again=%u eof=%u err=%u last=%d slow=%u max_ms=%.1f | flush=%u\n",
        sends.ok,sends.again,sends.eof,sends.error,sends.lastError,sends.slow,sends.maxUs/1000.0,nullPackets,
        receives.ok,receives.again,receives.eof,receives.error,receives.lastError,receives.slow,receives.maxUs/1000.0,flushes);
    sends={}; receives={}; flushes=0; nullPackets=0; lastReport=now;
}
int openCodec(AVCodecContext* ctx,const AVCodec* codec,AVDictionary** options) {
    auto fn=originalOpen.load();
    if (codec && codec==selectedHardware.load()) {
        auto set=dictSet.load();
        if (set && options) {
            for (auto key : {"num_output_buffers","num_capture_buffers"}) {
                const char* env=std::getenv(std::strcmp(key,"num_output_buffers")==0?"PINDI_HW_OUTPUT_BUFFERS":"PINDI_HW_CAPTURE_BUFFERS");
                if (!env) continue;
                char* end=nullptr;
                long n=std::strtol(env,&end,10);
                if (*env && !*end && n>=4 && n<=64) {
                    int r=set(options,key,env,0);
                    std::fprintf(stderr,"[hwdec] option %s=%s result=%d\n",key,env,r);
                } else std::fprintf(stderr,"[hwdec] invalid buffer count for %s (4..64)\n",key);
            }
        } else if (std::getenv("PINDI_HW_OUTPUT_BUFFERS") || std::getenv("PINDI_HW_CAPTURE_BUFFERS")) {
            std::fprintf(stderr,"[hwdec] options unavailable; buffer override skipped\n");
        }
        int r=fn(ctx,codec,options);
        std::fprintf(stderr,"[hwdec] avcodec_open2 result=%d\n",r);
        if (r>=0) activeContext.store(ctx);
        return r;
    }
    return fn(ctx,codec,options);
}
int sendPacket(AVCodecContext* ctx,const AVPacket* packet) {
    auto start=Clock::now();
    int r=originalSend.load()(ctx,packet);
    if (ctx==activeContext.load()) report(true,r,start,!packet);
    return r;
}
int receiveFrame(AVCodecContext* ctx,AVFrame* frame) {
    auto start=Clock::now();
    int r=originalReceive.load()(ctx,frame);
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
constexpr int h264Id = 27; // AV_CODEC_ID_H264, FFmpeg ABI 61
Lookup realLookup() {
    static auto fn = reinterpret_cast<Lookup>(dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17"));
    if (!fn) std::abort();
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
    if (id == h264Id) if (auto c = hardware()) return c;
    auto fn = originalId.load();
    return fn ? fn(id) : nullptr;
}
const AVCodec* byName(const char* name) {
    if (name && std::strcmp(name, "h264") == 0) if (auto c = hardware()) return c;
    auto fn = originalName.load();
    return fn ? fn(name) : nullptr;
}
}
void enable_hwdec() {
    trace=std::getenv("PINDI_HW_TRACE") && std::strcmp(std::getenv("PINDI_HW_TRACE"),"1")==0;
    enabled.store(true);
    std::fprintf(stderr, "[hwdec] experimental H264 lookup override enabled\n");
}
extern "C" void* dlsym(void* handle, const char* name) noexcept {
    auto lookup = realLookup();
    auto result = lookup(handle, name);
    if (!enabled.load() || !result) return result;
    if (std::strcmp(name,"avcodec_open2")==0) {
        originalOpen.store(reinterpret_cast<Open>(result));
        dictSet.store(reinterpret_cast<DictSet>(lookup(handle,"av_dict_set")));
        return reinterpret_cast<void*>(&openCodec);
    }
    if (std::strcmp(name,"avcodec_send_packet")==0) {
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
