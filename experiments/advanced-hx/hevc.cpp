// Experimental HEVC DRM PRIME output. Input is --hevc-pipe from the Advanced receiver.
#include "direct_player.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
}

namespace {
AVPixelFormat pickHardware(AVCodecContext*, const AVPixelFormat* formats) {
    for (; *formats != AV_PIX_FMT_NONE; ++formats)
        if (*formats == AV_PIX_FMT_DRM_PRIME) return *formats;
    return AV_PIX_FMT_NONE;
}

struct Framebuffer {
    int fd = -1;
    uint32_t id = 0;
    ~Framebuffer() { reset(); }
    void reset() {
        if (id) drmModeRmFB(fd, id);
        id = 0;
    }
    bool import(int drm, const AVFrame& frame) {
        fd = drm;
        const auto& desc = *reinterpret_cast<const AVDRMFrameDescriptor*>(frame.data[0]);
        static bool logged=false;
        if (!logged) {
            std::fprintf(stderr,"DRM PRIME layers=%d objects=%d format=%08x planes=%d modifier=%llx\n",
                desc.nb_layers,desc.nb_objects,desc.layers[0].format,desc.layers[0].nb_planes,
                static_cast<unsigned long long>(desc.objects[0].format_modifier));
            logged=true;
        }
        if (desc.nb_layers != 1 || desc.nb_objects < 1 || desc.nb_objects > 2 ||
            desc.layers[0].format != DRM_FORMAT_NV12 || desc.layers[0].nb_planes != 2)
            return false;
        for (const auto& plane : {desc.layers[0].planes[0], desc.layers[0].planes[1]}) {
            if (plane.object_index < 0 || plane.object_index >= desc.nb_objects ||
                plane.pitch <= 0 || plane.pitch > UINT32_MAX ||
                plane.offset < 0 || plane.offset > UINT32_MAX) return false;
        }
        uint32_t objects[2]{}, handles[4]{}, pitches[4]{}, offsets[4]{};
        uint64_t modifiers[4]{};
        int ret = -1;
        bool imported = true;
        for (int i = 0; i < desc.nb_objects; ++i) {
            if (drmPrimeFDToHandle(fd, desc.objects[i].fd, &objects[i])) {
                imported = false;
                break;
            }
        }
        if (imported) {
            for (int i = 0; i < 2; ++i) {
                const auto& plane = desc.layers[0].planes[i];
                handles[i] = objects[plane.object_index];
                pitches[i] = plane.pitch;
                offsets[i] = plane.offset;
                modifiers[i] = desc.objects[plane.object_index].format_modifier;
            }
            ret = drmModeAddFB2WithModifiers(fd, frame.width, frame.height,
                DRM_FORMAT_NV12, handles, pitches, offsets, modifiers, &id, DRM_MODE_FB_MODIFIERS);
        }
        const int error = errno;
        for (int i = 0; i < desc.nb_objects; ++i) {
            if (!objects[i] || (i && objects[i] == objects[0])) continue;
            drm_gem_close gem{};
            gem.handle = objects[i];
            ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gem);
        }
        errno = error;
        if (ret) std::perror("drmModeAddFB2WithModifiers");
        return ret == 0;
    }
};

struct Player {
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* scanning = av_frame_alloc();
    AVFrame* pending = av_frame_alloc();
    AVFrame* presenting = av_frame_alloc();
    hx_direct::DrmNv12Output hdmi;
    Framebuffer current, next;
    std::mutex mutex;
    std::condition_variable ready;
    std::condition_variable space;
    std::thread presenter;
    std::atomic<bool> failed{false};
    bool finished = false;
    bool trace = std::getenv("PINDI_HEVC_TIMING") != nullptr;
    int64_t decodedUs = 0, pendingDecodeUs = -1;
    struct Submitted { int64_t pts, time; };
    std::deque<Submitted> submitted;
    uint64_t replaced = 0;
    unsigned shown = 0;
    uint64_t frameNs = 0;
    int64_t last = 0;

    void finish() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            finished = true;
        }
        ready.notify_one();
        if (presenter.joinable()) presenter.join();
    }
    ~Player() {
        finish();
        hdmi.disablePlane();
        next.reset();
        current.reset();
        av_frame_free(&presenting);
        av_frame_free(&pending);
        av_frame_free(&scanning);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
    }
    void presentLoop() {
        pindi_rt_presentation_thread("[hevc]");
        for (;;) {
            int64_t decoded, decode;
            uint64_t stale;
            {
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock, [&]{ return finished || pending->buf[0]; });
                if (!pending->buf[0]) return;
                av_frame_move_ref(presenting, pending);
                decoded = decodedUs;
                decode = pendingDecodeUs;
                stale = replaced;
            }
            space.notify_one();
            const auto importStart = hx_direct::monotonicNs();
            if (!next.import(hdmi.fd(), *presenting)) {
                std::fputs("HEVC DRM framebuffer import failed\n", stderr);
                failed = true;
                space.notify_one();
                return;
            }
            const auto importNs = hx_direct::monotonicNs() - importStart;
            const auto now = hx_direct::monotonicNs();
            if (hdmi.pacePairs() && shown >= 10) {
                const uint64_t earliest = static_cast<uint64_t>(last) * 1000 + frameNs / 2 + 500000;
                const auto age = hx_direct::steadyUs(hx_direct::Clock::now()) - presenting->pts;
                if (now < earliest && age >= 0 &&
                    static_cast<uint64_t>(age) * 1000 + earliest - now <= frameNs + 1000000)
                    hx_direct::sleepUntilNs(earliest);
            }
            const auto before = hx_direct::monotonicNs();
            if (!hdmi.present(next.id)) {
                std::fputs("HEVC atomic presentation failed\n", stderr);
                failed = true;
                space.notify_one();
                return;
            }
            const auto done = hx_direct::steadyUs(hx_direct::Clock::now());
            std::fprintf(stderr, "DMABUF,%u,%lld,%llu,%lld,%lld,%llu\n", ++shown,
                static_cast<long long>(last ? (done-last)*1000 : 0),
                static_cast<unsigned long long>(hx_direct::monotonicNs()-before),
                static_cast<long long>(done-presenting->pts), static_cast<long long>(decode),
                static_cast<unsigned long long>(stale));
            if (trace) std::fprintf(stderr, "HEVC_TIMING,%u,%lld,%lld,%llu\n", shown,
                static_cast<long long>(decoded-presenting->pts),
                static_cast<long long>(importStart/1000-static_cast<uint64_t>(decoded)),
                static_cast<unsigned long long>(importNs/1000));
            last = done;
            current.reset();
            std::swap(current.id, next.id);
            current.fd = next.fd;
            av_frame_unref(scanning);
            av_frame_move_ref(scanning, presenting);
        }
    }
    bool drain() {
        while (!failed) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (pending->buf[0]) {
                    // Give a fresh picture one refresh to leave the slot.
                    // Once it grows old, decode forward and replace it.
                    const auto now = hx_direct::Clock::now();
                    const auto nextRefresh = now + std::chrono::nanoseconds(frameNs / 2);
                    const auto ageLimit = hx_direct::Clock::time_point(
                        std::chrono::microseconds(pending->pts)) + std::chrono::nanoseconds(frameNs);
                    space.wait_until(lock, std::min(nextRefresh, ageLimit),
                        [&]{ return !pending->buf[0] || failed; });
                }
            }
            if (failed) return false;
            const int rc = avcodec_receive_frame(codec, frame);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return true;
            if (rc < 0 || frame->format != AV_PIX_FMT_DRM_PRIME ||
                frame->width != 1920 || frame->height != 1080 ||
                frame->pts == AV_NOPTS_VALUE || !frame->data[0] || !frame->buf[0]) return false;
            const auto now = hx_direct::steadyUs(hx_direct::Clock::now());
            const auto match = std::find_if(submitted.begin(), submitted.end(),
                [&](const Submitted& item){ return item.pts == frame->pts; });
            const auto decode = match == submitted.end() ? -1 : now-match->time;
            if (match != submitted.end()) submitted.erase(match);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (pending->buf[0]) {
                    ++replaced;
                    av_frame_unref(pending);
                }
                av_frame_move_ref(pending, frame);
                decodedUs = now;
                pendingDecodeUs = decode;
            }
            ready.notify_one();
        }
        return false;
    }

};
}

int main(int argc, char** argv) {
    const auto* decoder = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (argc == 2 && std::strcmp(argv[1], "--check") == 0) {
        if (!decoder) return 1;
        for (int i = 0; const auto* config = avcodec_get_hw_config(decoder, i); ++i) {
            if (config->device_type == AV_HWDEVICE_TYPE_DRM &&
                config->pix_fmt == AV_PIX_FMT_DRM_PRIME &&
                (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return 0;
        }
        return 1;
    }
    if (argc != 3) {
        std::fputs("Usage: pindi-hevc-test FPS_NUM FPS_DEN\n", stderr);
        return 2;
    }
    const int num = std::atoi(argv[1]), den = std::atoi(argv[2]);
    if (num <= 0 || den <= 0) return 2;
    Player p;
    p.frameNs = uint64_t(den) * 1000000000ULL / num;
    if (!decoder || !(p.codec = avcodec_alloc_context3(decoder)) ||
        !p.packet || !p.frame || !p.scanning || !p.pending || !p.presenting ||
        av_hwdevice_ctx_create(&p.codec->hw_device_ctx, AV_HWDEVICE_TYPE_DRM,
                               nullptr, nullptr, 0) < 0) return 1;
    p.codec->get_format = pickHardware;
    p.codec->pkt_timebase = AVRational{1, 1000000};
    if (avcodec_open2(p.codec, decoder, nullptr) < 0 ||
        p.hdmi.openOutput(num, den) != hx_direct::DrmNv12Output::OpenStatus::ok ||
        !p.hdmi.isAtomic()) return 1;
    p.presenter = std::thread([&p]{ p.presentLoop(); });
    int64_t header[2];
    for (;;) {
        const auto bytes = std::fread(header, 1, sizeof(header), stdin);
        if (!bytes && std::feof(stdin)) break;
        if (bytes != sizeof(header) || header[0] <= 0 || header[0] > 8*1024*1024 ||
            header[1] <= 0 || av_new_packet(p.packet, static_cast<int>(header[0])) < 0)
            return 1;
        if (std::fread(p.packet->data, 1, p.packet->size, stdin) !=
            static_cast<size_t>(p.packet->size)) return 1;
        p.packet->pts = header[1];
        p.submitted.push_back({header[1], hx_direct::steadyUs(hx_direct::Clock::now())});
        if (p.submitted.size() > 64) p.submitted.pop_front();
        const int rc = avcodec_send_packet(p.codec, p.packet);
        av_packet_unref(p.packet);
        if (rc < 0 || !p.drain()) {
            std::fputs("HEVC hardware decode or atomic presentation failed\n", stderr);
            return 1;
        }
    }
    const bool drained = avcodec_send_packet(p.codec, nullptr) >= 0 && p.drain();
    p.finish();
    return !drained || p.failed || !p.shown;
}
