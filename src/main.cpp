#include <Processing.NDI.Lib.h>
#include <chrono>
#include <csignal>
#include <ctime>
#include <iostream>
#include <string>
#include <cstdint>
#include <memory>
#include <fstream>
#include <algorithm>
#include <vector>
#include <filesystem>
#include <sstream>
#include <map>
#include <cstdlib>
#include <unistd.h>
#include "display.hpp"
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cstring>
#include <stdexcept>

using Clock = std::chrono::steady_clock;
static volatile std::sig_atomic_t stop = 0;
static void interrupt(int) { stop = 1; }

class LoopWatchdog {
    std::atomic<Clock::duration::rep> heartbeat{Clock::now().time_since_epoch().count()};
    std::mutex mutex;
    std::condition_variable cv;
    bool done=false;
    std::thread worker;
public:
    explicit LoopWatchdog(bool enabled) {
        if(enabled) worker=std::thread([this]{
            std::unique_lock<std::mutex> lock(mutex);
            while(!cv.wait_for(lock,std::chrono::seconds(1),[&]{return done;})) {
                auto age=Clock::now().time_since_epoch()-Clock::duration(heartbeat.load());
                if(age>std::chrono::seconds(20)) {
                    const char msg[]="[watchdog] main loop stalled\n";
                    (void)::write(STDERR_FILENO,msg,sizeof(msg)-1);
                    std::_Exit(1);
                }
            }
        });
    }
    void tick(){heartbeat=Clock::now().time_since_epoch().count();}
    ~LoopWatchdog(){
        {std::lock_guard<std::mutex> lock(mutex);done=true;}
        cv.notify_all();
        if(worker.joinable()) worker.join();
    }
};

struct Diagnostics {
    std::string iface="eth0";
    std::map<std::string,uint64_t> previous;
    std::map<std::string,uint64_t> threads;
    bool ready=false;
    Diagnostics() { if (auto p=std::getenv("PINDI_NET_IFACE")) iface=p; }
    void sample(double elapsed) {
        const char* names[]={"rx_bytes","tx_bytes","rx_errors","rx_dropped","tx_errors","tx_dropped"};
        for(auto name:names) {
            uint64_t value=0;
            std::ifstream in("/sys/class/net/"+iface+"/statistics/"+name);
            if (!(in>>value)) continue;
            if(ready && previous.count(name) && value>=previous[name]) {
                auto delta=value-previous[name];
                std::cout << " " << name << "=" << (std::string(name).find("bytes")!=std::string::npos ? delta*8.0/elapsed/1000000.0 : double(delta));
            }
            previous[name]=value;
        }
        std::map<std::string,uint64_t> next;
        double peak=0; std::string peakId="-",peakName="-";
        std::error_code ec;
        for(std::filesystem::directory_iterator it("/proc/self/task",ec),end; !ec && it!=end; it.increment(ec)) {
            auto id=it->path().filename().string();
            std::ifstream in(it->path()/"stat"); std::string line;
            if(!std::getline(in,line)) continue;
            auto close=line.rfind(')');
            if(close==std::string::npos) continue;
            std::istringstream fields(line.substr(close+2));
            std::string token; uint64_t u=0,k=0;
            for(int field=3;field<=15 && fields>>token;++field) {
                if(field==14) u=std::strtoull(token.c_str(),nullptr,10);
                if(field==15) k=std::strtoull(token.c_str(),nullptr,10);
            }
            next[id]=u+k;
            if(ready && threads.count(id) && next[id]>=threads[id]) {
                double pct=100.0*(next[id]-threads[id])/sysconf(_SC_CLK_TCK)/elapsed;
                if(pct>peak) {peak=pct;peakId=id;peakName=line.substr(line.find('(')+1,close-line.find('(')-1);}
            }
        }
        threads=std::move(next);
        if(ready) std::cout<<" peak_thread_pct="<<peak<<" tid="<<peakId<<" thread="<<peakName;
        ready=true;
    }
};
void enable_hwdec(bool hardware);
// Own SDK frames until the display worker has finished reading their pixels.
struct LatestFrame {
    NDIlib_recv_instance_t receiver=nullptr;
    NDIlib_video_frame_v2_t video{};
    LatestFrame()=default;
    LatestFrame(const LatestFrame&)=delete;
    LatestFrame& operator=(const LatestFrame&)=delete;
    void reset() {
        if(receiver) NDIlib_recv_free_video_v2(receiver,&video);
        receiver=nullptr; video={};
    }
    void swap(LatestFrame& other) noexcept {
        std::swap(receiver,other.receiver);
        std::swap(video,other.video);
    }
    ~LatestFrame(){reset();}
};
class Playback {
    std::mutex mutex;
    std::condition_variable cv;
    LatestFrame pending;
    bool ready=false, done=false, busy=false;
public:
    std::atomic<uint64_t> shown{0}, replaced{0};
    std::atomic<bool> failed{false}, hdmiWaiting{false};
private:
    std::thread worker;
public:
    Playback():worker([this]{
        try {
            std::unique_ptr<Display> display;
            int w=0,h=0;
            auto retry=Clock::time_point::min();
            auto probe=Clock::now();
            while(true) {
                LatestFrame frame;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock,[&]{return done||ready;});
                    if(done) break;
                    frame.swap(pending); ready=false; busy=true;
                }
                auto& v=frame.video;
                try {
                if(display && Clock::now()>=probe) {
                    probe=Clock::now()+std::chrono::seconds(1);
                    if(!display->connected()) throw std::runtime_error("HDMI disconnected");
                }
                if(!display && Clock::now()<retry) {
                    frame.reset();
                    {std::lock_guard<std::mutex> lock(mutex);busy=false;}
                    cv.notify_all();
                    continue;
                }
                if(!display || w!=v.xres || h!=v.yres) {
                    display.reset(); w=v.xres; h=v.yres;
                    display=std::make_unique<Display>(w,h);
                }
                display->show(v.p_data,v.line_stride_in_bytes,w,h);
                frame.reset();
                ++shown;
                hdmiWaiting=false;
                } catch(const std::exception& e) {
                    hdmiWaiting=true;
                    std::cerr<<"[hdmi] "<<e.what()<<"; retry in 2 seconds"<<std::endl;
                    display.reset();
                    retry=Clock::now()+std::chrono::seconds(2);
                    frame.reset();
                }
                { std::lock_guard<std::mutex> lock(mutex); busy=false; }
                cv.notify_all();
            }
        } catch(const std::exception& e) {
            std::cerr<<"[display] "<<e.what()<<'\n'; failed=true;
            { std::lock_guard<std::mutex> lock(mutex); busy=false; }
            cv.notify_all();
        }
    }) {}
    void submit(NDIlib_recv_instance_t receiver, NDIlib_video_frame_v2_t& v) {
        if(v.FourCC!=NDIlib_FourCC_video_type_UYVY || !v.p_data ||
           v.xres<=0 || v.yres<=0 || v.xres>8192 || v.yres>8192 ||
           v.xres%2 || v.line_stride_in_bytes<v.xres*2)
            throw std::runtime_error("Invalid UYVY frame");
        LatestFrame discarded;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if(ready) ++replaced;
            discarded.swap(pending);
            pending.receiver=receiver; pending.video=v;
            v={}; // ownership transferred; caller must not free
            ready=true;
        }
        cv.notify_one();
    }
    void clear() {
        LatestFrame discarded;
        std::unique_lock<std::mutex> lock(mutex);
        discarded.swap(pending); ready=false;
        discarded.reset();
        if(!cv.wait_for(lock,std::chrono::seconds(5),[&]{return !busy;})) {
            std::cerr<<"[watchdog] display worker stuck during reconnect"<<std::endl;
            std::_Exit(1);
        }
    }
    ~Playback() {
        { std::lock_guard<std::mutex> lock(mutex); done=true; }
        cv.notify_all(); worker.join();
    }
};
#ifndef PINDI_VERSION
#define PINDI_VERSION "local"
#endif
int main(int argc, char** argv) {
    if(argc==2 && std::string(argv[1])=="--version") {
        std::cout << PINDI_VERSION << '\n';
        return 0;
    }
    bool diagnostics=false;
    if (argc>1 && std::string(argv[1])=="--diag") {
        diagnostics=true;
        for(int i=1;i<argc;++i) argv[i]=argv[i+1];
        --argc;
    }
    if(argc>1 && std::string(argv[1])=="--performance") {
        enable_hwdec(true);
        setenv("PINDI_BANDWIDTH","low",1);
        argv[1]=const_cast<char*>("--play");
    }
    if (argc > 1 && (std::string(argv[1]) == "--hwdec" || std::string(argv[1]) == "--swtrace")) {
        enable_hwdec(std::string(argv[1]) == "--hwdec");
        for (int i=1; i<argc; ++i) argv[i]=argv[i+1];
        --argc;
    }
    const bool snapshot = argc == 3 && std::string(argv[1]) == "--snapshot";
    const bool play = argc == 3 && std::string(argv[1]) == "--play";
    if (argc != 2 && !play && !snapshot) {
        std::cerr << "Usage: pindi --performance SOURCE | pindi [--diag] [--hwdec|--swtrace] --list | pindi SOURCE | pindi --play SOURCE | pindi --snapshot SOURCE\n";
        return 2;
    }
    LoopWatchdog watchdog(play);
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
    while (!stop && (play || Clock::now() < deadline) && !receiver) {
        watchdog.tick();
        NDIlib_find_wait_for_sources(finder, 250);
        uint32_t count = 0;
        const auto* sources = NDIlib_find_get_current_sources(finder, &count);
        if (!list) {
            for (uint32_t i = 0; i < count; ++i) {
                if (std::string(argv[(play || snapshot) ? 2 : 1]) != sources[i].p_ndi_name) continue;
                NDIlib_recv_create_v3_t settings{};
                settings.source_to_connect_to = sources[i];
                settings.color_format = NDIlib_recv_color_format_fastest;
                settings.bandwidth = NDIlib_recv_bandwidth_highest;
                if (auto mode=std::getenv("PINDI_COLOR")) {
                    std::string color(mode);
                    if(color=="uyvy") settings.color_format=NDIlib_recv_color_format_UYVY_BGRA;
                    else if(color=="best") settings.color_format=NDIlib_recv_color_format_best;
                    else if(color=="bgra") settings.color_format=NDIlib_recv_color_format_BGRX_BGRA;
                    else if(color!="fastest") { std::cerr<<"Invalid PINDI_COLOR\n"; break; }
                    std::cout<<"[recv] color="<<color<<'\n';
                }
                if (auto mode=std::getenv("PINDI_BANDWIDTH")) {
                    std::string bandwidth(mode);
                    if(bandwidth=="low") settings.bandwidth=NDIlib_recv_bandwidth_lowest;
                    else if(bandwidth!="high") { std::cerr<<"Invalid PINDI_BANDWIDTH\n"; break; }
                    std::cout<<"[recv] bandwidth="<<bandwidth<<'\n';
                }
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
    if (!receiver) {
        NDIlib_find_destroy(finder);
        NDIlib_destroy();
        if (!list) std::cerr << "Source not found or receiver creation failed\n";
        return list ? 0 : 1;
    }
    Diagnostics diag;
    if(diagnostics) { std::cout<<"[diag] iface="<<diag.iface<<" rx_bytes/tx_bytes in Mbit/s; errors/drops per interval\n"; diag.sample(1); }
    auto start = Clock::now();
    auto last = start;
    auto cpu = std::clock();
    uint64_t frames = 0, total = 0;
    bool error = false;
    std::unique_ptr<Playback> playback;
    if(play) { playback=std::make_unique<Playback>(); std::cout<<"[display] SDK frame ownership transfer; no staging copy"<<std::endl; }
    auto lastVideo=Clock::now();
    auto lastReconnect=lastVideo;
    uint64_t lastShown=0;
    auto lastDisplay=Clock::now();
    uint64_t watchdogShown=0;
    unsigned reconnectAttempts=0;
    while (!stop && (play || Clock::now() - start < std::chrono::seconds(60))) {
        watchdog.tick();
        NDIlib_video_frame_v2_t video{};
        auto type = NDIlib_recv_capture_v3(receiver, &video, nullptr, nullptr, 100);
        if (type == NDIlib_frame_type_video) {
            lastVideo=Clock::now();
            reconnectAttempts=0;
            if (total == 0)
                std::cout << "Video: " << video.xres << 'x' << video.yres
                          << " rate " << video.frame_rate_N << '/' << video.frame_rate_D
                          << " FourCC " << static_cast<unsigned>(video.FourCC) << '\n';
            try {
                if (snapshot && Clock::now()-start >= std::chrono::seconds(5)) {
                    if (video.FourCC != NDIlib_FourCC_video_type_UYVY || !video.p_data || video.xres <= 0 || video.yres <= 0 || video.xres%2 || video.line_stride_in_bytes < video.xres*2)
                        throw std::runtime_error("Snapshot requires valid UYVY input");
                    std::ofstream out("pindi-snapshot.ppm",std::ios::binary);
                    out << "P6\n" << video.xres << ' ' << video.yres << "\n255\n";
                    std::vector<unsigned char> row(video.xres*3);
                    auto clip=[](int x){return static_cast<unsigned char>(std::clamp(x,0,255));};
                    for(int y=0;y<video.yres;++y){
                        const auto* p=video.p_data+static_cast<size_t>(y)*video.line_stride_in_bytes;
                        for(int x=0;x<video.xres;x+=2){
                            int u=p[2*x]-128,v=p[2*x+2]-128;
                            for(int k=0;k<2;++k){
                                int l=298*(p[2*x+1+2*k]-16);
                                row[3*(x+k)]=clip((l+459*v+128)>>8);
                                row[3*(x+k)+1]=clip((l-55*u-136*v+128)>>8);
                                row[3*(x+k)+2]=clip((l+541*u+128)>>8);
                            }
                        }
                        out.write(reinterpret_cast<const char*>(row.data()),row.size());
                    }
                    out.close();
                    if(!out) throw std::runtime_error("Snapshot write failed");
                    std::cout << "Saved pindi-snapshot.ppm (before HDMI conversion)\n";
                    stop=1;
                }
                if (play) playback->submit(receiver,video);
                ++frames; ++total;
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
                error = true;
            }
            if(video.p_data) NDIlib_recv_free_video_v2(receiver, &video);
            if (error) break;
        }
        if(play && playback->failed) { error=true; break; }
        if(play) {
            auto shown=playback->shown.load();
            if(shown!=watchdogShown) { watchdogShown=shown; lastDisplay=Clock::now(); }
            if(playback->hdmiWaiting) lastDisplay=Clock::now();
            if(Clock::now()-lastVideo<std::chrono::seconds(2) && Clock::now()-lastDisplay>std::chrono::seconds(5)) {
                std::cerr<<"[watchdog] receiving video but HDMI output stalled"<<std::endl;
                std::_Exit(1);
            }
        }
        if(play && (type==NDIlib_frame_type_error || Clock::now()-lastVideo>std::chrono::seconds(5))) {
            if(Clock::now()-lastReconnect>=std::chrono::seconds(5)) {
                if(++reconnectAttempts>=3) {
                    std::cerr<<"[watchdog] repeated reconnect failure; restarting decoder"<<std::endl;
                    std::_Exit(1);
                }
                playback->clear();
                NDIlib_recv_connect(receiver,nullptr);
                std::cout<<"[recv] reconnecting to source"<<std::endl;
                while(!stop) {
                    watchdog.tick();
                    NDIlib_find_wait_for_sources(finder,250);
                    uint32_t count=0;
                    const auto* sources=NDIlib_find_get_current_sources(finder,&count);
                    bool found=false;
                    for(uint32_t i=0;i<count;++i) {
                        if(std::string(argv[2])==sources[i].p_ndi_name) {
                            NDIlib_recv_connect(receiver,&sources[i]); found=true; break;
                        }
                    }
                    if(found) break;
                }
                lastReconnect=lastVideo=lastDisplay=Clock::now();
            }
        } else if(type==NDIlib_frame_type_error) { error=true; break; }
        auto now = Clock::now();
        double elapsed = std::chrono::duration<double>(now - last).count();
        if (elapsed >= 1.0) {
            auto current = std::clock();
            NDIlib_recv_performance_t received{}, dropped{};
            NDIlib_recv_get_performance(receiver, &received, &dropped);
            std::cout << "fps=" << frames / elapsed
                      << " cpu_pct=" << 100.0 * (current - cpu) / CLOCKS_PER_SEC / elapsed
                      << " sdk_video_drops=" << dropped.video_frames;
            if(play) {
                auto shown=playback->shown.load();
                std::cout<<" display_fps="<<(shown-lastShown)/elapsed
                         <<" latest_replaced="<<playback->replaced.load()
                         <<" hdmi_waiting="<<playback->hdmiWaiting.load();
                lastShown=shown;
            }
            if(diagnostics) {
                NDIlib_recv_queue_t queue{};
                NDIlib_recv_get_queue(receiver,&queue);
                std::cout<<" t="<<std::chrono::duration<double>(now-start).count()
                         <<" sdk_received="<<received.video_frames
                         <<" queue_video="<<queue.video_frames
                         <<" queue_audio="<<queue.audio_frames
                         <<" connections="<<NDIlib_recv_get_no_connections(receiver);
                diag.sample(elapsed);
            }
            std::cout<<std::endl;
            frames = 0; last = now; cpu = current;
        }
    }
    playback.reset();
    NDIlib_find_destroy(finder);
    NDIlib_recv_destroy(receiver);
    NDIlib_destroy();
    std::cout << "Total frames: " << total << '\n';
    return !error && total ? 0 : 1;
}
