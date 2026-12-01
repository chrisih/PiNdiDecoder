#include <Processing.NDI.Lib.h>
#include <chrono>
#include <csignal>
#include <ctime>
#include <iostream>
#include <string>
#include <cstdint>
#include <memory>
#include "display.hpp"

using Clock = std::chrono::steady_clock;
static volatile std::sig_atomic_t stop = 0;
static void interrupt(int) { stop = 1; }

int main(int argc, char** argv) {
    const bool play = argc == 3 && std::string(argv[1]) == "--play";
    if (argc != 2 && !play) {
        std::cerr << "Usage: pindi --list | pindi SOURCE | pindi --play SOURCE\n";
        return 2;
    }
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    if (!NDIlib_initialize()) {
        std::cerr << "NDI runtime initialization failed\n";
        return 1;
    }
    auto finder = NDIlib_find_create_v2(nullptr);
    if (!finder) { NDIlib_destroy(); return 1; }
    const bool list = std::string(argv[1]) == "--list";
    NDIlib_recv_instance_t receiver = nullptr;
    auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!stop && Clock::now() < deadline && !receiver) {
        NDIlib_find_wait_for_sources(finder, 250);
        uint32_t count = 0;
        const auto* sources = NDIlib_find_get_current_sources(finder, &count);
        if (!list) {
            for (uint32_t i = 0; i < count; ++i) {
                if (std::string(argv[play ? 2 : 1]) != sources[i].p_ndi_name) continue;
                NDIlib_recv_create_v3_t settings{};
                settings.source_to_connect_to = sources[i];
                settings.color_format = NDIlib_recv_color_format_fastest;
                settings.bandwidth = NDIlib_recv_bandwidth_highest;
                settings.allow_video_fields = false;
                receiver = NDIlib_recv_create_v3(&settings);
                break;
            }
        }
    }
    if (list) {
        uint32_t count = 0;
        const auto* sources = NDIlib_find_get_current_sources(finder, &count);
        for (uint32_t i = 0; i < count; ++i)
            std::cout << sources[i].p_ndi_name << '\n';
    }
    NDIlib_find_destroy(finder);
    if (!receiver) {
        NDIlib_destroy();
        if (!list) std::cerr << "Source not found or receiver creation failed\n";
        return list ? 0 : 1;
    }
    auto start = Clock::now();
    auto last = start;
    auto cpu = std::clock();
    uint64_t frames = 0, total = 0;
    bool error = false;
    std::unique_ptr<Display> display;
    while (!stop && (play || Clock::now() - start < std::chrono::seconds(60))) {
        NDIlib_video_frame_v2_t video{};
        auto type = NDIlib_recv_capture_v3(receiver, &video, nullptr, nullptr, 100);
        if (type == NDIlib_frame_type_video) {
            if (total == 0)
                std::cout << "Video: " << video.xres << 'x' << video.yres
                          << " rate " << video.frame_rate_N << '/' << video.frame_rate_D
                          << " FourCC " << static_cast<unsigned>(video.FourCC) << '\n';
            try {
                if (play) {
                    if (video.FourCC != NDIlib_FourCC_video_type_UYVY)
                        throw std::runtime_error("HDMI mode requires UYVY input");
                    if (!display) display = std::make_unique<Display>(video.xres,video.yres);
                    display->show(video.p_data,video.line_stride_in_bytes,video.xres,video.yres);
                }
                ++frames; ++total;
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
                error = true;
            }
            NDIlib_recv_free_video_v2(receiver, &video);
            if (error) break;
        }
        if (type == NDIlib_frame_type_error) { error = true; break; }
        auto now = Clock::now();
        double elapsed = std::chrono::duration<double>(now - last).count();
        if (elapsed >= 1.0) {
            auto current = std::clock();
            NDIlib_recv_performance_t received{}, dropped{};
            NDIlib_recv_get_performance(receiver, &received, &dropped);
            std::cout << "fps=" << frames / elapsed
                      << " cpu_pct=" << 100.0 * (current - cpu) / CLOCKS_PER_SEC / elapsed
                      << " sdk_video_drops=" << dropped.video_frames << std::endl;
            frames = 0; last = now; cpu = current;
        }
    }
    NDIlib_recv_destroy(receiver);
    NDIlib_destroy();
    std::cout << "Total frames: " << total << '\n';
    return !error && total ? 0 : 1;
}
