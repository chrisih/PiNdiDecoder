#include <Processing.NDI.Lib.h>
#include <alsa/asoundlib.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstdint>
#include <type_traits>
#include <string>
#include <sys/prctl.h>
#include <unistd.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <fstream>
#include <thread>

static std::string hdmiDevice() {
    const char* overrideDevice=std::getenv("PINDI_AUDIO_DEVICE");
    if (overrideDevice && *overrideDevice) return overrideDevice;
    // Pi 3 has one unnumbered card. Pi 4 exposes one card per HDMI port.
    if (access("/proc/asound/vc4hdmi0",F_OK)==0) {
        // Both ALSA cards can report the same ELD. Follow DRM connector state.
        for (int port : {1, 2}) {
            for (int card=0; card<8; ++card) {
                std::string path="/sys/class/drm/card"+std::to_string(card)+"-HDMI-A-"+std::to_string(port);
                std::ifstream status(path+"/status");
                std::string state;
                if (status>>state && state=="connected")
                    return port==1 ? "hdmi:CARD=vc4hdmi0,DEV=0" : "hdmi:CARD=vc4hdmi1,DEV=0";
            }
        }
        return "hdmi:CARD=vc4hdmi0,DEV=0";
    }
    return "hdmi:CARD=vc4hdmi,DEV=0";
}

// The video receiver retains ownership of its ISP allocator. FrameSync uses a
// separate audio-only receiver so ALSA can clock audio independently of KMS.
static void play(const std::string& source) {
    NDIlib_recv_create_v3_t settings{};
    settings.bandwidth=NDIlib_recv_bandwidth_audio_only;
    settings.source_to_connect_to.p_ndi_name=source.c_str();
    auto rx=NDIlib_recv_create_v3(&settings);
    if (!rx) { std::fprintf(stderr,"HDMI audio: receiver unavailable\n"); return; }
    std::unique_ptr<std::remove_pointer_t<decltype(rx)>,decltype(&NDIlib_recv_destroy)> receiver(rx,NDIlib_recv_destroy);
    auto fs=NDIlib_framesync_create(rx);
    if (!fs) { std::fprintf(stderr,"HDMI audio: FrameSync unavailable\n"); return; }
    std::unique_ptr<std::remove_pointer_t<decltype(fs)>,decltype(&NDIlib_framesync_destroy)> sync(fs,NDIlib_framesync_destroy);
    constexpr int rate=48000, channels=2, block=480;
    const auto selected=hdmiDevice();
    const char* device=selected.c_str();
    snd_pcm_t* handle=nullptr;
    int rc=snd_pcm_open(&handle,device,SND_PCM_STREAM_PLAYBACK,SND_PCM_NONBLOCK);
    if (rc<0) { std::fprintf(stderr,"HDMI audio %s: %s\n",device,snd_strerror(rc)); return; }
    std::unique_ptr<snd_pcm_t,decltype(&snd_pcm_close)> pcm(handle,snd_pcm_close);
    rc=snd_pcm_set_params(handle,SND_PCM_FORMAT_S16_LE,SND_PCM_ACCESS_RW_INTERLEAVED,channels,rate,1,40000);
    if (rc<0) { std::fprintf(stderr,"HDMI audio format: %s\n",snd_strerror(rc)); return; }
    std::fprintf(stderr,"HDMI audio device=%s rate=%d channels=%d\n",device,rate,channels);
    bool reportedSignal=false;
    while (true) {
        std::array<int16_t,block*channels> samples{};
        NDIlib_audio_frame_v2_t frame{};
        NDIlib_framesync_capture_audio(fs,&frame,rate,channels,block);
        if (frame.p_data) {
            for (int c=0;c<std::min(channels,frame.no_channels);++c) {
                const auto* in=reinterpret_cast<const float*>(reinterpret_cast<const char*>(frame.p_data)+c*frame.channel_stride_in_bytes);
                for (int i=0;i<std::min(block,frame.no_samples);++i)
                    samples[i*channels+c]=static_cast<int16_t>(std::lrint(std::clamp(in[i],-1.0f,1.0f)*32767.0f));
            }
        }
        NDIlib_framesync_free_audio(fs,&frame);
        int sent=0;
        while (sent<block) {
            auto n=snd_pcm_writei(handle,samples.data()+sent*channels,block-sent);
            if (n>0) { sent+=static_cast<int>(n); continue; }
            if (n==-EAGAIN || n==0) {
                n=snd_pcm_wait(handle,50);
                if (n>=0) continue;
            }
            if (snd_pcm_recover(handle,static_cast<int>(n),1)<0) {
                std::fprintf(stderr,"HDMI audio write: %s\n",snd_strerror(static_cast<int>(n))); return;
            }
        }
        if (!reportedSignal && sent==block && std::any_of(samples.begin(),samples.end(),[](int16_t v){return v!=0;})) {
            std::fprintf(stderr,"HDMI audio: first non-silent block written\n");
            reportedSignal=true;
        }
    }
}

int main(int argc, char** argv) {
    if (argc!=3) return 2;
    // The supervisor execs the video player. Its PID survives that handover.
    // Check after prctl as well, in case the supervisor exited during startup.
    if (prctl(PR_SET_PDEATHSIG,SIGTERM)<0 || std::to_string(getppid())!=argv[2]) return 1;
    if (!NDIlib_initialize()) return 1;
    for (;;) {
        play(argv[1]);
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }
}
