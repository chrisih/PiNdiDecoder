#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace {
struct AVCodec;
using Lookup = void* (*)(void*, const char*);
using ById = const AVCodec* (*)(int);
using ByName = const AVCodec* (*)(const char*);
std::atomic<bool> enabled{false};
std::atomic<ById> originalId{nullptr};
std::atomic<ByName> originalName{nullptr};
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
    enabled.store(true);
    std::fprintf(stderr, "[hwdec] experimental H264 lookup override enabled\n");
}
extern "C" void* dlsym(void* handle, const char* name) noexcept {
    auto lookup = realLookup();
    auto result = lookup(handle, name);
    if (!enabled.load() || !result) return result;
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
