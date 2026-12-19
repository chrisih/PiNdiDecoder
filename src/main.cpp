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
#include <net/route.h>
#include "display.hpp"
#include "latency_stats.hpp"
#include "ndi_bandwidth.h"
#include "rt_priority.h"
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

// Interface of the default route with the lowest metric, so USB adapters (eth1, enx...) are measured.
static std::string defaultRouteInterface() {
    std::ifstream in("/proc/net/route");
    std::string line,best="eth0";
    unsigned long bestMetric=~0ul;
    std::getline(in,line);
    while(std::getline(in,line)) {
        std::istringstream fields(line);
        std::string iface,destination,gateway,refcnt,use,mask;
        unsigned flags=0;
        unsigned long metric=0;
        if(fields>>iface>>destination>>gateway>>std::hex>>flags>>std::dec>>refcnt>>use>>metric>>mask &&
           destination=="00000000" && mask=="00000000" && (flags&RTF_UP) &&
           !(flags&RTF_REJECT) && metric<bestMetric) {
            best=iface;
            bestMetric=metric;
        }
    }
    return best;
}

struct Diagnostics {
    std::string iface="eth0";
    std::map<std::string,uint64_t> previous;
    std::map<std::string,uint64_t> threads;
    // Per CPU: hard+soft IRQ jiffies and total jiffies from /proc/stat.
    std::map<unsigned,std::pair<uint64_t,uint64_t>> cpuIrq;
    bool ready=false;
    Diagnostics() {
        if (auto p=std::getenv("PINDI_NET_IFACE")) iface=p;
        else iface=defaultRouteInterface();
    }
    // USB and network interrupts land on CPU0 by default; a busy CPU0 here explains drops at high bitrates.
    void sampleIrq() {
        std::map<unsigned,std::pair<uint64_t,uint64_t>> next;
        std::ifstream stat("/proc/stat");
        for(std::string line; std::getline(stat,line);) {
            if(line.size()<4 || line.compare(0,3,"cpu")!=0 || line[3]<'0' || line[3]>'9') continue;
            std::istringstream fields(line.substr(3));
            unsigned cpu=0;
            uint64_t v[8]{}; // user nice system idle iowait irq softirq steal
            if(!(fields>>cpu)) continue;
            for(auto& value:v) fields>>value;
            uint64_t total=0;
            for(auto value:v) total+=value;
            next[cpu]={v[5]+v[6],total};
        }
        if(ready) {
            double peak=-1; unsigned peakCpu=0;
            for(const auto& [cpu,now]:next) {
                auto old=cpuIrq.find(cpu);
                if(old==cpuIrq.end() || now.second<=old->second.second || now.first<old->second.first) continue;
                const double pct=100.0*(now.first-old->second.first)/(now.second-old->second.second);
                if(pct>peak) {peak=pct;peakCpu=cpu;}
            }
            if(peak>=0) std::cout<<" irq_cpu_max_pct="<<peak<<" irq_cpu="<<peakCpu;
        }
        cpuIrq=std::move(next);
    }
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
        sampleIrq();
        ready=true;
    }
};
#ifdef PINDI_HWDEC_PRELOAD
#include <dlfcn.h>
#include <linux/videodev2.h>

bool hasH264Decoder() {
    std::error_code error;
    std::filesystem::directory_iterator entries("/sys/class/video4linux",error),end;
    for(;entries!=end && !error;entries.increment(error)) {
        const auto device=std::filesystem::path("/dev")/entries->path().filename();
        const int node=open(device.c_str(),O_RDWR|O_NONBLOCK|O_CLOEXEC);
        if(node<0) continue;
        v4l2_capability cap{};
        bool found=false;
        if(ioctl(node,VIDIOC_QUERYCAP,&cap)==0) {
            const auto flags=cap.capabilities&V4L2_CAP_DEVICE_CAPS?cap.device_caps:cap.capabilities;
            for(const auto type:{V4L2_BUF_TYPE_VIDEO_OUTPUT,V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE}) {
                const auto mem2mem=type==V4L2_BUF_TYPE_VIDEO_OUTPUT?V4L2_CAP_VIDEO_M2M:V4L2_CAP_VIDEO_M2M_MPLANE;
                if(!(flags&mem2mem)) continue;
                v4l2_fmtdesc format{};
                format.type=type;
                for(;ioctl(node,VIDIOC_ENUM_FMT,&format)==0;++format.index)
                    if(format.pixelformat==V4L2_PIX_FMT_H264) {found=true;break;}
            }
        }
        close(node);
        if(found) return true;
    }
    return false;
}
#endif

void enableHwdec(bool hardware,char** argv) {
#ifdef PINDI_HWDEC_PRELOAD
    using Enable=void (*)(bool);
    if(auto enable=reinterpret_cast<Enable>(dlsym(RTLD_DEFAULT,"pindi_enable_hwdec"))) {
        unsetenv("PINDI_HWDEC_REEXEC");
        enable(hardware);
        return;
    }
    if(std::getenv("PINDI_HWDEC_REEXEC")) {
        unsetenv("PINDI_HWDEC_REEXEC");
        std::cerr<<"[hwdec] optional module failed to load; using SDK decoder\n";
        return;
    }
    if(hardware && !hasH264Decoder()) {
        std::cerr<<"[hwdec] no accessible V4L2 H.264 decoder; using SDK decoder\n";
        return;
    }
    std::error_code error;
    const auto executable=std::filesystem::read_symlink("/proc/self/exe",error);
    if(error) return;
    const char* configured=std::getenv("PINDI_HWDEC_LIBRARY");
    const auto module=configured?std::filesystem::path(configured):executable.parent_path()/"libpindi-hwdec.so";
    if(!module.is_absolute() || access(module.c_str(),R_OK)!=0) {
        std::cerr<<"[hwdec] optional module unavailable; using SDK decoder\n";
        return;
    }
    const char* previous=std::getenv("LD_PRELOAD");
    std::string preload=module.string();
    if(previous && *previous) preload+=":"+std::string(previous);
    setenv("LD_PRELOAD",preload.c_str(),1);
    setenv("PINDI_HWDEC_REEXEC","1",1);
    execv(executable.c_str(),argv);
    std::cerr<<"[hwdec] cannot start optional module: "<<std::strerror(errno)<<'\n';
#else
    (void)hardware;
    (void)argv;
    std::cerr<<"[hwdec] optional module not supported on this build; using SDK decoder\n";
#endif
}
bool isBgr(const NDIlib_video_frame_v2_t& frame) {
    return frame.FourCC==NDIlib_FourCC_video_type_BGRA || frame.FourCC==NDIlib_FourCC_video_type_BGRX;
}

bool validDisplayFrame(const NDIlib_video_frame_v2_t& frame) {
    return (frame.FourCC==NDIlib_FourCC_video_type_UYVY || frame.FourCC==NDIlib_FourCC_video_type_UYVA || isBgr(frame)) &&
        frame.p_data && frame.xres>0 && frame.yres>0 && frame.xres<=8192 && frame.yres<=8192 &&
        frame.xres%2==0 && frame.line_stride_in_bytes>=frame.xres*(isBgr(frame)?4:2);
}

// Own SDK frames until the display worker has finished reading their pixels.
struct LatestFrame {
    NDIlib_recv_instance_t receiver=nullptr;
    NDIlib_video_frame_v2_t video{};
    Clock::time_point received{};
    LatestFrame()=default;
    LatestFrame(const LatestFrame&)=delete;
    LatestFrame& operator=(const LatestFrame&)=delete;
    void reset() {
        if(receiver) NDIlib_recv_free_video_v2(receiver,&video);
        receiver=nullptr; video={}; received={};
    }
    void swap(LatestFrame& other) noexcept {
        std::swap(receiver,other.receiver);
        std::swap(video,other.video);
        std::swap(received,other.received);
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
    // Age from SDK hand-over until the plane update has completed, and the copy/update cost.
    LatencyStats age, showTime;
private:
    std::thread worker;
public:
    Playback():worker([this]{
        pindi_rt_presentation_thread("[display]");
        try {
            std::unique_ptr<Display> display;
            int rateN=0,rateD=0;
            bool planeFailed=false;
            std::vector<uint8_t> converted;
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
                const bool validRate=v.frame_rate_N>0 && v.frame_rate_D>0;
                if(!display || (validRate && int64_t(rateN)*v.frame_rate_D!=int64_t(v.frame_rate_N)*rateD)) {
                    display.reset();
                    rateN=validRate?v.frame_rate_N:60;rateD=validRate?v.frame_rate_D:1;
                    display=std::make_unique<Display>(v.xres,v.yres,rateN,rateD);
                    planeFailed=false;
                }
                display->resize(v.xres,v.yres);
                try {
                    const auto showStart=Clock::now();
                    if(isBgr(v))
                        display->showBgr(v.p_data,v.line_stride_in_bytes,v.xres,v.yres,v.picture_aspect_ratio,converted);
                    else
                        display->show(v.p_data,v.line_stride_in_bytes,v.xres,v.yres,v.picture_aspect_ratio);
                    const auto shownAt=Clock::now();
                    age.add(std::chrono::duration<double,std::milli>(shownAt-frame.received).count());
                    showTime.add(std::chrono::duration<double,std::milli>(shownAt-showStart).count());
                    ++shown;
                    planeFailed=false;
                    hdmiWaiting=false;
                } catch(const PlaneUpdateError&) {
                    if(planeFailed) throw;
                    planeFailed=true;
                    std::cerr<<"[hdmi] plane update failed; retrying on the next frame\n";
                }
                frame.reset();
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
    void submit(NDIlib_recv_instance_t receiver, NDIlib_video_frame_v2_t& v, Clock::time_point received) {
        LatestFrame discarded;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if(ready) ++replaced;
            discarded.swap(pending);
            pending.receiver=receiver; pending.video=v; pending.received=received;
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
    const int option=argc>1 && std::strcmp(argv[1],"--diag")==0 ? 2 : 1;
    if(argc>option) {
        const std::string mode(argv[option]);
        if(mode=="--hwdec" || mode=="--performance" || mode=="--swtrace")
            enableHwdec(mode!="--swtrace",argv);
    }
    bool diagnostics=false;
    if (argc>1 && std::string(argv[1])=="--diag") {
        diagnostics=true;
        for(int i=1;i<argc;++i) argv[i]=argv[i+1];
        --argc;
    }
    if(argc>1 && std::string(argv[1])=="--performance") {
        setenv("PINDI_BANDWIDTH","low",1);
        argv[1]=const_cast<char*>("--play");
    }
    if (argc > 1 && (std::string(argv[1]) == "--hwdec" || std::string(argv[1]) == "--swtrace")) {
        for (int i=1; i<argc; ++i) argv[i]=argv[i+1];
        --argc;
    }
    const bool snapshot = argc == 3 && std::string(argv[1]) == "--snapshot";
    const bool play = argc == 3 && std::string(argv[1]) == "--play";
    if (argc != 2 && !play && !snapshot) {
        std::cerr << "Usage: pindi --performance SOURCE | pindi [--diag] [--hwdec|--swtrace] --list | pindi SOURCE | pindi --play SOURCE | pindi --snapshot SOURCE\n";
        return 2;
    }
    if (play) setenv("PINDI_OSD_SOURCE",argv[2],1);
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
                bool highBandwidth = true;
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
                    if(bandwidth=="low") highBandwidth=false;
                    else if(bandwidth!="high") { std::cerr<<"Invalid PINDI_BANDWIDTH\n"; break; }
                    std::cout<<"[recv] bandwidth="<<bandwidth<<'\n';
                }
                settings.bandwidth = pindi_video_bandwidth(highBandwidth);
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
    auto lastInvalid=Clock::time_point::min();
    while (!stop && (play || Clock::now() - start < std::chrono::seconds(60))) {
        watchdog.tick();
        NDIlib_video_frame_v2_t video{};
        auto type = NDIlib_recv_capture_v3(receiver, &video, nullptr, nullptr, 100);
        if(type==NDIlib_frame_type_video && play && !validDisplayFrame(video)) {
            if(lastInvalid==Clock::time_point::min() || Clock::now()-lastInvalid>=std::chrono::seconds(5)) {
                std::cerr<<"[display] dropping unsupported or malformed video frame, FourCC="
                         <<static_cast<unsigned>(video.FourCC)<<'\n';
                lastInvalid=Clock::now();
            }
            NDIlib_recv_free_video_v2(receiver,&video);
            type=NDIlib_frame_type_none;
        }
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
                if (play) playback->submit(receiver,video,lastVideo);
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
                LatencyStats::print(std::cout,"age",playback->age.take());
                LatencyStats::print(std::cout,"show",playback->showTime.take());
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
