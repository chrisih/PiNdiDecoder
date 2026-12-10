#pragma once
#include <Processing.NDI.Lib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// NDI 6.4 added video-only receivers (NDIlib_recv_bandwidth_video_only_highest = 101,
// _lowest = 1). HDMI audio uses its own audio-only receiver, so video receivers can skip
// the duplicate audio stream. The values are spelled out so older headers still compile;
// with older runtimes, or PINDI_VIDEO_ONLY=0, the receiver keeps receiving audio.
inline NDIlib_recv_bandwidth_e pindi_video_bandwidth(bool high) {
    const auto withAudio = high ? NDIlib_recv_bandwidth_highest : NDIlib_recv_bandwidth_lowest;
    const char* setting = std::getenv("PINDI_VIDEO_ONLY");
    if (setting && std::strcmp(setting, "0") == 0) return withAudio;
    const char* version = NDIlib_version();
    // The version is the last "major.minor..." word, e.g. "NDI SDK LINUX 14:03:31 ... 6.4.0.2".
    int major = 0, minor = 0;
    for (const char* p = version; p && *p; ++p) {
        int a = 0, b = 0;
        if ((p == version || p[-1] == ' ') && std::sscanf(p, "%d.%d", &a, &b) == 2) {
            major = a;
            minor = b;
        }
    }
    if (major < 6 || (major == 6 && minor < 4)) {
        std::fprintf(stderr, "[recv] video-only receive needs NDI 6.4 or later (runtime: %s)\n",
                     version ? version : "unknown");
        return withAudio;
    }
    std::fprintf(stderr, "[recv] video-only receive\n");
    return static_cast<NDIlib_recv_bandwidth_e>(high ? 101 : 1);
}
