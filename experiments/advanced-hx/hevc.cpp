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
    hx_direct::DrmNv12Output hdmi;
    Framebuffer current, next;
    unsigned shown = 0;
    uint64_t frameNs = 0;
    int64_t last = 0;
    ~Player() {
        hdmi.disablePlane();
        next.reset();
        current.reset();
        av_frame_free(&scanning);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
    }
    bool drain() {
        for (;;) {
            const int rc = avcodec_receive_frame(codec, frame);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return true;
            if (rc < 0) std::fprintf(stderr, "avcodec_receive_frame: %d\n", rc);
            else if (!shown) std::fprintf(stderr, "Decoded %dx%d format=%d pts=%lld\n", frame->width, frame->height, frame->format, static_cast<long long>(frame->pts));
            if (rc < 0 || frame->format != AV_PIX_FMT_DRM_PRIME ||
                frame->width != 1920 || frame->height != 1080 ||
                frame->pts == AV_NOPTS_VALUE ||
                !next.import(hdmi.fd(), *frame)) return false;
            const auto now = hx_direct::monotonicNs();
            if (hdmi.pacePairs() && shown >= 10) {
                const uint64_t earliest = static_cast<uint64_t>(last) * 1000 + frameNs / 2 + 500000;
                const auto age = hx_direct::steadyUs(hx_direct::Clock::now()) - frame->pts;
                if (now < earliest && age >= 0 &&
                    static_cast<uint64_t>(age) * 1000 + earliest - now <= frameNs + 1000000)
                    hx_direct::sleepUntilNs(earliest);
            }
            const auto before = hx_direct::monotonicNs();
            if (!hdmi.present(next.id)) return false;
            const auto done = hx_direct::steadyUs(hx_direct::Clock::now());
            std::fprintf(stderr, "DMABUF,%u,%lld,%llu,%lld,-1,0\n", ++shown,
                static_cast<long long>(last ? (done-last)*1000 : 0),
                static_cast<unsigned long long>(hx_direct::monotonicNs()-before),
                static_cast<long long>(done-frame->pts));
            last = done;
            current.reset();
            std::swap(current.id, next.id);
            current.fd = next.fd;
            av_frame_unref(scanning);
            av_frame_move_ref(scanning, frame);
        }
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
        !p.packet || !p.frame || !p.scanning ||
        av_hwdevice_ctx_create(&p.codec->hw_device_ctx, AV_HWDEVICE_TYPE_DRM,
                               nullptr, nullptr, 0) < 0) return 1;
    p.codec->get_format = pickHardware;
    p.codec->pkt_timebase = AVRational{1, 1000000};
    if (avcodec_open2(p.codec, decoder, nullptr) < 0 ||
        p.hdmi.openOutput(num, den) != hx_direct::DrmNv12Output::OpenStatus::ok ||
        !p.hdmi.isAtomic()) return 1;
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
        const int rc = avcodec_send_packet(p.codec, p.packet);
        av_packet_unref(p.packet);
        if (rc < 0 || !p.drain()) {
            std::fputs("HEVC hardware decode or atomic presentation failed\n", stderr);
            return 1;
        }
    }
    return avcodec_send_packet(p.codec, nullptr) < 0 || !p.drain() || !p.shown;
}
