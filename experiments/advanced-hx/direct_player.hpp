#pragma once
#include <Processing.NDI.Lib.h>
#include <Processing.NDI.Advanced.h>
#include "fast_copy.hpp"
#include "rt_priority.h"
#include "drm_osd.h"
#include <drm.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <linux/videodev2.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace hx_direct {

using Clock = std::chrono::steady_clock;

inline uint64_t monotonicNs() {
	timespec ts{};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline int64_t steadyUs(Clock::time_point tp) {
	return std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
}

inline void sleepUntilNs(uint64_t ns) {
	timespec ts{static_cast<time_t>(ns / 1000000000ULL), static_cast<long>(ns % 1000000000ULL)};
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}

class DrmNv12Output {
	static constexpr uint32_t kWidth = 1920;
	static constexpr uint32_t kHeight = 1080;

	int fd_ = -1;
	uint32_t connector_ = 0, crtc_ = 0, plane_ = 0;
	unsigned crtcIndex_ = 0;
	bool ownsMaster_ = false;
	bool planeActive_ = false;
	bool modeset_ = false;
	drmModeCrtc* savedCrtc_ = nullptr;
	struct DumbBg {
		uint32_t handle = 0, pitch = 0, fb = 0;
		uint64_t size = 0;
		void* map = MAP_FAILED;
	} bg_;

	bool atomicEnabled_ = false;
	bool pacePairs_ = false;
	uint32_t propFb_ = 0, propCrtc_ = 0, propFence_ = 0;
	std::array<uint32_t, 8> propGeom_{};
	PindiOsd osd_{};

	struct ImportedSlot {
		uint32_t handle = 0;
		uint32_t fb = 0;
	};
	std::array<ImportedSlot, VIDEO_MAX_FRAME> slots_{};
	unsigned importedCount_ = 0;

	static double refreshHz(const drmModeModeInfo& m) {
		return m.htotal && m.vtotal ? 1000.0 * m.clock / m.htotal / m.vtotal : double(m.vrefresh);
	}

	static double preferredRefresh() {
		const char* s = std::getenv("PINDI_HDMI_REFRESH");
		const double hz = s ? std::strtod(s, nullptr) : 0.0;
		return std::isfinite(hz) && hz >= 20.0 && hz <= 120.0 ? hz : 0.0;
	}

	static auto modeScore(const drmModeModeInfo& m, double fps, double pref) {
		const double hz = refreshHz(m);
		const bool prog = !(m.flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN));
		const int size = (m.hdisplay == kWidth && m.vdisplay == kHeight) ? 0 : 1;
		const double mult = std::max(1.0, std::round(hz / fps));
		const bool missesPref = pref > 0.0 && std::abs(hz - pref) > 0.5;
		const bool cadenceBad = std::abs(hz - mult * fps) > 0.12;
		const bool lowHz = pref <= 0.0 && hz + 0.5 < 50.0;
		return std::make_tuple(!prog, size, hz + 0.12 < fps, missesPref, cadenceBad, lowHz,
							   std::abs(hz - mult * fps), -hz);
	}

	static uint32_t propertyId(int fd, uint32_t obj, uint32_t type, const char* name) {
		drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, obj, type);
		if (!props) return 0;
		uint32_t id = 0;
		for (uint32_t i = 0; i < props->count_props && !id; ++i) {
			if (drmModePropertyPtr p = drmModeGetProperty(fd, props->props[i])) {
				if (std::strcmp(p->name, name) == 0) id = p->prop_id;
				drmModeFreeProperty(p);
			}
		}
		drmModeFreeObjectProperties(props);
		return id;
	}

	bool setupAtomic() {
		if (drmSetClientCap(fd_, DRM_CLIENT_CAP_ATOMIC, 1) < 0) return false;
		propFb_ = propertyId(fd_, plane_, DRM_MODE_OBJECT_PLANE, "FB_ID");
		propCrtc_ = propertyId(fd_, plane_, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
		propFence_ = propertyId(fd_, crtc_, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
		if (!propFb_ || !propCrtc_ || !propFence_) return false;
		static constexpr const char* kNames[8] = {
			"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "SRC_X", "SRC_Y", "SRC_W", "SRC_H"
		};
		for (size_t i = 0; i < 8; ++i) {
			propGeom_[i] = propertyId(fd_, plane_, DRM_MODE_OBJECT_PLANE, kNames[i]);
			if (!propGeom_[i]) return false;
		}
		return true;
	}

	bool findNv12Plane(int fd, unsigned crtcIdx) {
		drmModePlaneRes* planes = drmModeGetPlaneResources(fd);
		if (!planes) return false;
		for (uint32_t i = 0; i < planes->count_planes && !plane_; ++i) {
			drmModePlane* p = drmModeGetPlane(fd, planes->planes[i]);
			if (!p) continue;
			if (p->possible_crtcs & (1u << crtcIdx)) {
				for (uint32_t j = 0; j < p->count_formats; ++j) {
					if (p->formats[j] == DRM_FORMAT_NV12) {
						plane_ = p->plane_id;
						break;
					}
				}
			}
			drmModeFreePlane(p);
		}
		drmModeFreePlaneResources(planes);
		return plane_ != 0;
	}

	bool allocateBackground() {
		drm_mode_create_dumb c{};
		c.width = kWidth;
		c.height = kHeight;
		c.bpp = 32;
		if (drmIoctl(fd_, DRM_IOCTL_MODE_CREATE_DUMB, &c) != 0) return false;
		bg_.handle = c.handle;
		bg_.pitch = c.pitch;
		bg_.size = c.size;
		uint32_t handles[4] = {bg_.handle};
		uint32_t pitches[4] = {bg_.pitch};
		uint32_t offsets[4] = {0};
		if (drmModeAddFB2(fd_, kWidth, kHeight, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &bg_.fb, 0) != 0)
			return false;
		drm_mode_map_dumb m{};
		m.handle = bg_.handle;
		if (drmIoctl(fd_, DRM_IOCTL_MODE_MAP_DUMB, &m) != 0) return false;
		bg_.map = mmap(nullptr, bg_.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, m.offset);
		if (bg_.map == MAP_FAILED) return false;
		std::memset(bg_.map, 0, bg_.size);
		return true;
	}

public:
	~DrmNv12Output() { closeOutput(); }

	int fd() const { return fd_; }
	bool pacePairs() const { return pacePairs_; }
	bool isAtomic() const { return atomicEnabled_; }
	unsigned importedCount() const { return importedCount_; }

	enum class OpenStatus { ok, unsupported, error };

	OpenStatus openOutput(int rateN, int rateD, bool probeOnly = false) {
		pindi_osd_reset(&osd_);
		const double fps = (rateN > 0 && rateD > 0) ? double(rateN) / rateD : 30.0;
		const double pref = preferredRefresh();

		for (int card = 0; card < 8; ++card) {
			const std::string path = "/dev/dri/card" + std::to_string(card);
			const int candidate = open(path.c_str(), O_RDWR | O_CLOEXEC);
			if (candidate < 0) continue;
			drmModeRes* res = drmModeGetResources(candidate);
			if (!res) {
				close(candidate);
				continue;
			}
			drmModeModeInfo chosenMode{};
			bool hasMode = false;
			for (int i = 0; i < res->count_connectors && !crtc_; ++i) {
				drmModeConnector* conn = drmModeGetConnectorCurrent(candidate, res->connectors[i]);
				if (!conn) continue;
				const bool hdmi = conn->connector_type == DRM_MODE_CONNECTOR_HDMIA ||
								  conn->connector_type == DRM_MODE_CONNECTOR_HDMIB;
				if (hdmi && conn->connection == DRM_MODE_CONNECTED) {
					if (conn->encoder_id) {
						if (drmModeEncoder* enc = drmModeGetEncoder(candidate, conn->encoder_id)) {
							for (int j = 0; j < res->count_crtcs && j < 32; ++j) {
								if (res->crtcs[j] == enc->crtc_id) {
									connector_ = conn->connector_id;
									crtc_ = enc->crtc_id;
									crtcIndex_ = static_cast<unsigned>(j);
									break;
								}
							}
							drmModeFreeEncoder(enc);
						}
					}
					if (!crtc_ && conn->count_modes > 0) {
						for (int e = 0; e < conn->count_encoders && !crtc_; ++e) {
							drmModeEncoder* enc = drmModeGetEncoder(candidate, conn->encoders[e]);
							if (!enc) continue;
							for (int j = 0; j < res->count_crtcs && j < 32; ++j) {
								if (enc->possible_crtcs & (1u << j)) {
									connector_ = conn->connector_id;
									crtc_ = res->crtcs[j];
									crtcIndex_ = static_cast<unsigned>(j);
									break;
								}
							}
							drmModeFreeEncoder(enc);
						}
					}
					if (crtc_ && conn->count_modes > 0) {
						chosenMode = conn->modes[0];
						hasMode = true;
						for (int m = 1; m < conn->count_modes; ++m) {
							if (modeScore(conn->modes[m], fps, pref) < modeScore(chosenMode, fps, pref))
								chosenMode = conn->modes[m];
						}
					}
				}
				drmModeFreeConnector(conn);
			}
			drmModeFreeResources(res);
			if (!crtc_) {
				close(candidate);
				continue;
			}
			fd_ = candidate;
			uint64_t prime = 0;
			if (drmGetCap(fd_, DRM_CAP_PRIME, &prime) != 0 || !(prime & DRM_PRIME_CAP_IMPORT) ||
				!findNv12Plane(fd_, crtcIndex_)) {
				closeOutput();
				return OpenStatus::unsupported;
			}
			drmModeCrtcPtr activeCrtc = drmModeGetCrtc(fd_, crtc_);
			const bool active1080p = activeCrtc && activeCrtc->mode_valid &&
									 activeCrtc->width == kWidth && activeCrtc->height == kHeight &&
									 !(activeCrtc->mode.flags & DRM_MODE_FLAG_INTERLACE);
			const double activeHz = activeCrtc ? refreshHz(activeCrtc->mode) : 0.0;
			const bool needModeset = !active1080p || (pref > 0.0 && std::abs(activeHz - pref) > 0.5);
			if (needModeset && (!hasMode || chosenMode.hdisplay != kWidth || chosenMode.vdisplay != kHeight ||
								(chosenMode.flags & DRM_MODE_FLAG_INTERLACE))) {
				if (activeCrtc) drmModeFreeCrtc(activeCrtc);
				closeOutput();
				return OpenStatus::unsupported;
			}
			if (probeOnly) {
				const bool outFence = setupAtomic();
				std::fprintf(stderr, "DRM probe: card=%s crtc=%u plane=%u active_1080p=%s modeset_required=%s out_fence=%s\n",
							 path.c_str(), crtc_, plane_, active1080p ? "yes" : "no",
							 needModeset ? "yes" : "no", outFence ? "yes" : "no");
				if (activeCrtc) drmModeFreeCrtc(activeCrtc);
				closeOutput();
				return OpenStatus::ok;
			}
			if (drmSetMaster(fd_) != 0) {
				std::perror("DMABUF cannot acquire DRM master");
				if (activeCrtc) drmModeFreeCrtc(activeCrtc);
				closeOutput();
				return OpenStatus::error;
			}
			ownsMaster_ = true;
			if (needModeset) {
				if (!allocateBackground() ||
					drmModeSetCrtc(fd_, crtc_, bg_.fb, 0, 0, &connector_, 1, &chosenMode) != 0) {
					if (activeCrtc) drmModeFreeCrtc(activeCrtc);
					closeOutput();
					return active1080p ? OpenStatus::error : OpenStatus::unsupported;
				}
				modeset_ = true;
				savedCrtc_ = activeCrtc;
				std::fprintf(stderr, "DMABUF HDMI modeset %ux%u %.3f Hz\n",
							 chosenMode.hdisplay, chosenMode.vdisplay, refreshHz(chosenMode));
			} else {
				std::fprintf(stderr, "DMABUF HDMI mode %ux%u %.3f Hz\n",
							 activeCrtc->width, activeCrtc->height, activeHz);
				drmModeFreeCrtc(activeCrtc);
			}
			const double hz = needModeset ? refreshHz(chosenMode) : activeHz;
			const char* pace = std::getenv("PINDI_HX_PACE");
			pacePairs_ = pace && std::strcmp(pace, "1") == 0 && std::abs(hz - 2 * fps) < 0.02;
			const char* atomicEnv = std::getenv("PINDI_DMABUF_ATOMIC");
			atomicEnabled_ = (!atomicEnv || std::strcmp(atomicEnv, "0") != 0) && setupAtomic();
			std::fprintf(stderr, "DMABUF presentation=%s (in-process v4l2_dmabuf)\n",
						 atomicEnabled_ ? "atomic fence" : "legacy vblank");
			pindi_osd_init(&osd_, fd_, crtc_, plane_, kWidth, kHeight,
						   std::getenv("PINDI_OSD_SOURCE"));
			return OpenStatus::ok;
		}
		return OpenStatus::unsupported;
	}

	void clearImportedSlots() {
		if (fd_ < 0) return;
		for (auto& s : slots_) {
			if (s.fb) drmModeRmFB(fd_, s.fb);
			if (s.handle) {
				drm_gem_close g{};
				g.handle = s.handle;
				ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &g);
			}
			s = {};
		}
	}

	bool ensureImported(int v4lFd, const v4l2_pix_format_mplane& layout, const v4l2_buffer& b, uint32_t& outFb) {
		if (b.index >= slots_.size()) return false;
		auto& slot = slots_[b.index];
		if (slot.fb) {
			outFb = slot.fb;
			return true;
		}
		const uint32_t pitch = layout.plane_fmt[0].bytesperline;
		const uint32_t offset = b.m.planes[0].data_offset;
		const uint64_t uv = uint64_t(offset) + uint64_t(pitch) * layout.height;
		if (uv > UINT32_MAX || uv + uint64_t(pitch) * (layout.height / 2) > b.m.planes[0].length)
			return false;
		v4l2_exportbuffer exp{};
		exp.type = b.type;
		exp.index = b.index;
		exp.plane = 0;
		exp.flags = O_CLOEXEC;
		if (ioctl(v4lFd, VIDIOC_EXPBUF, &exp) < 0) return false;
		const int primeRc = drmPrimeFDToHandle(fd_, exp.fd, &slot.handle);
		close(exp.fd);
		if (primeRc < 0) return false;
		uint32_t handles[4] = {slot.handle, slot.handle, 0, 0};
		uint32_t pitches[4] = {pitch, pitch, 0, 0};
		uint32_t offsets[4] = {offset, static_cast<uint32_t>(uv), 0, 0};
		if (drmModeAddFB2(fd_, layout.width, layout.height, DRM_FORMAT_NV12,
						  handles, pitches, offsets, &slot.fb, 0) < 0) {
			drm_gem_close g{};
			g.handle = slot.handle;
			ioctl(fd_, DRM_IOCTL_GEM_CLOSE, &g);
			slot = {};
			return false;
		}
		++importedCount_;
		outFb = slot.fb;
		return true;
	}

	bool waitVblank() {
		drmVBlank vb{};
		vb.request.type = static_cast<drmVBlankSeqType>(
			DRM_VBLANK_RELATIVE | (crtcIndex_ << DRM_VBLANK_HIGH_CRTC_SHIFT));
		vb.request.sequence = 1;
		int rc = 0;
		do { rc = drmWaitVBlank(fd_, &vb); } while (rc != 0 && errno == EINTR);
		return rc == 0;
	}

	bool present(uint32_t fb) {
		if (atomicEnabled_) {
			drmModeAtomicReqPtr req = drmModeAtomicAlloc();
			if (!req) return false;
			int fence = -1;
			static constexpr uint32_t kGeomVals[8] = {
				0, 0, kWidth, kHeight, 0, 0, kWidth << 16, kHeight << 16
			};
			bool ok = drmModeAtomicAddProperty(req, plane_, propFb_, fb) >= 0 &&
					  drmModeAtomicAddProperty(req, plane_, propCrtc_, crtc_) >= 0;
			for (size_t i = 0; i < 8 && ok; ++i)
				ok = drmModeAtomicAddProperty(req, plane_, propGeom_[i], kGeomVals[i]) >= 0;
			ok = ok && drmModeAtomicAddProperty(req, crtc_, propFence_, reinterpret_cast<uintptr_t>(&fence)) >= 0;
			const int commitRc = ok ? drmModeAtomicCommit(fd_, req, DRM_MODE_ATOMIC_NONBLOCK, nullptr) : -1;
			drmModeAtomicFree(req);
			if (commitRc == 0) planeActive_ = true;
			if (commitRc < 0 || fence < 0) {
				if (fence >= 0) close(fence);
				return false;
			}
			pollfd pfd{fence, POLLIN, 0};
			int ready = 0;
			do { ready = poll(&pfd, 1, 1000); } while (ready < 0 && errno == EINTR);
			close(fence);
			const bool visible = ready > 0 && (pfd.revents & POLLIN);
			if (visible) pindi_osd_tick(&osd_);
			return visible;
		}
		if (drmModeSetPlane(fd_, plane_, crtc_, fb, 0, 0, 0, kWidth, kHeight,
							0, 0, kWidth << 16, kHeight << 16) < 0)
			return false;
		planeActive_ = true;
		const bool visible = waitVblank();
		if (visible) pindi_osd_tick(&osd_);
		return visible;
	}

	void disablePlane() {
		if (fd_ < 0 || !planeActive_) return;
		if (drmModeSetPlane(fd_, plane_, crtc_, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) == 0) {
			planeActive_ = false;
			waitVblank();
		}
	}

	void closeOutput() {
		if (fd_ < 0) return;
		pindi_osd_close(&osd_);
		disablePlane();
		clearImportedSlots();
		if (modeset_ && savedCrtc_) {
			drmModeSetCrtc(fd_, savedCrtc_->crtc_id, savedCrtc_->buffer_id,
						   savedCrtc_->x, savedCrtc_->y, &connector_, 1,
						   savedCrtc_->mode_valid ? &savedCrtc_->mode : nullptr);
		}
		if (savedCrtc_) {
			drmModeFreeCrtc(savedCrtc_);
			savedCrtc_ = nullptr;
		}
		if (bg_.map != MAP_FAILED) munmap(bg_.map, bg_.size);
		if (bg_.fb) drmModeRmFB(fd_, bg_.fb);
		if (bg_.handle) {
			drm_mode_destroy_dumb d{};
			d.handle = bg_.handle;
			drmIoctl(fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
		}
		bg_ = {};
		if (ownsMaster_) drmDropMaster(fd_);
		close(fd_);
		fd_ = -1;
		connector_ = crtc_ = plane_ = 0;
		ownsMaster_ = planeActive_ = modeset_ = atomicEnabled_ = false;
	}
};

struct AlignedBufferPool {
	struct Block {
		unsigned char* data = nullptr;
		size_t capacity = 0;
	};
	std::mutex mutex;
	std::vector<Block> freeBlocks;

	~AlignedBufferPool() {
		for (auto& b : freeBlocks) std::free(b.data);
	}

	Block acquire(size_t needed) {
		Block blk{};
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (!freeBlocks.empty()) {
				blk = freeBlocks.back();
				freeBlocks.pop_back();
			}
		}
		if (blk.capacity < needed) {
			std::free(blk.data);
			blk.data = nullptr;
			const size_t cap = std::max<size_t>(needed, 512 * 1024);
			if (posix_memalign(reinterpret_cast<void**>(&blk.data), 64, cap) != 0) {
				blk.data = nullptr;
				blk.capacity = 0;
				return blk;
			}
			blk.capacity = cap;
		}
		return blk;
	}

	void release(Block blk) {
		if (!blk.data) return;
		std::lock_guard<std::mutex> lock(mutex);
		if (freeBlocks.size() < 16) freeBlocks.push_back(blk);
		else std::free(blk.data);
	}
};

class V4l2DrmPipeline {
	static constexpr uint32_t kWidth = 1920;
	static constexpr uint32_t kHeight = 1080;
	static constexpr unsigned kOutBuffers = 4;
	static constexpr unsigned kCapBuffers = 8;
	static constexpr size_t kMaxPackets = 64;
	static constexpr size_t kMaxBytes = 8 * 1024 * 1024;
	static constexpr unsigned char kAud[6] = {0, 0, 0, 1, 9, 0xf0};

	struct QueuedAu {
		AlignedBufferPool::Block block{};
		size_t size = 0;
		// Opening HDMI for the first keyframe can outlast the queue budget.
		// Keep SDK arrival for frame age, queue entry for backlog detection.
		Clock::time_point received{};
		Clock::time_point queued{};
	};

	struct MmapBuffer {
		void* map = MAP_FAILED;
		uint32_t length = 0;
	};

	struct PresentItem {
		int slot = -1;
		uint32_t fb = 0;
		int64_t rxUs = 0;
		int64_t decodeUs = -1;
	};

	// Decode thread only: OUTPUT queue time per access unit, keyed by its V4L2 timestamp.
	struct InFlightAu {
		int64_t rxUs = 0;
		int64_t queuedUs = 0;
	};
	static constexpr size_t kMaxInFlight = 64;
	std::deque<InFlightAu> inFlight_;

	int v4lFd_ = -1;
	int wakeFd_ = -1;
	unsigned rateN_ = 30, rateD_ = 1;
	DrmNv12Output drm_;
	v4l2_pix_format_mplane capLayout_{};

	std::vector<MmapBuffer> outBufs_;
	std::deque<unsigned> freeOut_;
	bool outStreaming_ = false;
	bool capStreaming_ = false;
	unsigned capCount_ = 0;

	AlignedBufferPool pool_;
	std::mutex inMutex_;
	std::deque<QueuedAu> inQueue_;
	size_t inBytes_ = 0;
	std::atomic<unsigned> submittedCount_{0};

	std::mutex presentMutex_;
	std::condition_variable presentCv_;
	PresentItem mailbox_{};
	int activeSlot_ = -1;
	std::deque<int> retiredSlots_;
	bool presenterStop_ = false;
	bool presenterRunning_ = false;
	std::thread presenterThread_;
	std::thread decodeThread_;

	std::atomic<bool> stop_{false};
	std::atomic<int> fatalCode_{0}; // 0 = ok, 1 = runtime error, 3 = unsupported
	std::atomic<uint64_t> framesPresented_{0};
	std::atomic<uint64_t> droppedStale_{0};

	void wakeDecode() {
		if (wakeFd_ >= 0) {
			const uint64_t one = 1;
			const ssize_t ignored = write(wakeFd_, &one, sizeof(one));
			(void)ignored;
		}
	}

	void failWith(int code, const char* msg) {
		int expected = 0;
		if (fatalCode_.compare_exchange_strong(expected, code)) {
			std::fprintf(stderr, "direct_hx_error code=%d msg=%s errno=%d\n", code, msg, errno);
		}
		stop_.store(true);
		presentCv_.notify_all();
		wakeDecode();
	}

	static bool hasFormat(int fd, uint32_t bufType, uint32_t pixfmt) {
		for (uint32_t idx = 0; idx < 64; ++idx) {
			v4l2_fmtdesc desc{};
			desc.index = idx;
			desc.type = bufType;
			if (ioctl(fd, VIDIOC_ENUM_FMT, &desc) < 0) break;
			if (desc.pixelformat == pixfmt) return true;
		}
		return false;
	}

	static int openDecoderDevice() {
		int order[33];
		int count = 0;
		order[count++] = 10;
		for (int i = 0; i < 32; ++i) {
			if (i != 10) order[count++] = i;
		}
		for (int idx = 0; idx < count; ++idx) {
			const std::string dev = "/dev/video" + std::to_string(order[idx]);
			const int fd = open(dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0) continue;
			v4l2_capability cap{};
			if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
				const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
										  ? cap.device_caps
										  : cap.capabilities;
				if ((caps & V4L2_CAP_VIDEO_M2M_MPLANE) && (caps & V4L2_CAP_STREAMING) &&
					hasFormat(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_PIX_FMT_H264) &&
					hasFormat(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_PIX_FMT_NV12)) {
					std::fprintf(stderr, "DMABUF V4L2 decoder=%s card=%s\n",
								 dev.c_str(), reinterpret_cast<const char*>(cap.card));
					return fd;
				}
			}
			close(fd);
		}
		return -1;
	}

	void stopPresenter() {
		if (!presenterRunning_) return;
		{
			std::lock_guard<std::mutex> lock(presentMutex_);
			presenterStop_ = true;
		}
		presentCv_.notify_all();
		if (presenterThread_.joinable()) presenterThread_.join();
		presenterRunning_ = false;
		presenterStop_ = false;
	}

	void startPresenter() {
		presenterStop_ = false;
		presenterThread_ = std::thread([this] { presenterLoop(); });
		presenterRunning_ = true;
	}

	void teardownCapture() {
		stopPresenter();
		drm_.disablePlane();
		{
			std::lock_guard<std::mutex> lock(presentMutex_);
			mailbox_ = {};
			activeSlot_ = -1;
			retiredSlots_.clear();
		}
		if (capStreaming_) {
			uint32_t type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
			ioctl(v4lFd_, VIDIOC_STREAMOFF, &type);
			capStreaming_ = false;
		}
		drm_.clearImportedSlots();
		if (capCount_ > 0) {
			v4l2_requestbuffers req{};
			req.count = 0;
			req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
			req.memory = V4L2_MEMORY_MMAP;
			ioctl(v4lFd_, VIDIOC_REQBUFS, &req);
			capCount_ = 0;
		}
	}

	bool setupCapture(bool validateCrop) {
		v4l2_format fmt{};
		fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		if (ioctl(v4lFd_, VIDIOC_G_FMT, &fmt) < 0) return false;
		if (fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12) {
			fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
			if (ioctl(v4lFd_, VIDIOC_S_FMT, &fmt) < 0) return false;
			if (ioctl(v4lFd_, VIDIOC_G_FMT, &fmt) < 0) return false;
		}
		capLayout_ = fmt.fmt.pix_mp;
		if (capLayout_.pixelformat != V4L2_PIX_FMT_NV12 || capLayout_.num_planes != 1 ||
			capLayout_.width < kWidth || capLayout_.height < kHeight ||
			capLayout_.plane_fmt[0].bytesperline < capLayout_.width) {
			failWith(3, "unsupported V4L2 capture layout");
			return false;
		}
		if (validateCrop) {
			v4l2_selection crop{};
			crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
			crop.target = V4L2_SEL_TGT_COMPOSE;
			if (ioctl(v4lFd_, VIDIOC_G_SELECTION, &crop) == 0) {
				if (crop.r.left != 0 || crop.r.top != 0 ||
					crop.r.width != kWidth || crop.r.height != kHeight) {
					failWith(3, "unsupported V4L2 compose crop");
					return false;
				}
			}
		}
		v4l2_requestbuffers req{};
		req.count = kCapBuffers;
		req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		req.memory = V4L2_MEMORY_MMAP;
		if (ioctl(v4lFd_, VIDIOC_REQBUFS, &req) < 0 || req.count < 4) return false;
		capCount_ = req.count;
		for (unsigned i = 0; i < capCount_; ++i) {
			v4l2_plane plane{};
			v4l2_buffer b{};
			b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
			b.memory = V4L2_MEMORY_MMAP;
			b.index = i;
			b.length = 1;
			b.m.planes = &plane;
			if (ioctl(v4lFd_, VIDIOC_QUERYBUF, &b) < 0) return false;
			if (ioctl(v4lFd_, VIDIOC_QBUF, &b) < 0) return false;
		}
		uint32_t type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		if (ioctl(v4lFd_, VIDIOC_STREAMON, &type) < 0) return false;
		capStreaming_ = true;
		std::fprintf(stderr, "DMABUF mode NV12 %ux%u stride=%u buffers=%u\n",
					 capLayout_.width, capLayout_.height,
					 capLayout_.plane_fmt[0].bytesperline, capCount_);
		if (!presenterRunning_) startPresenter();
		return true;
	}

	bool queueCaptureIndex(int idx) {
		if (idx < 0 || static_cast<unsigned>(idx) >= capCount_) return true;
		v4l2_plane plane{};
		plane.length = capLayout_.plane_fmt[0].sizeimage;
		v4l2_buffer b{};
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = static_cast<uint32_t>(idx);
		b.length = 1;
		b.m.planes = &plane;
		return ioctl(v4lFd_, VIDIOC_QBUF, &b) == 0;
	}

	void presenterLoop() {
		pindi_rt_presentation_thread("[dmabuf]");
		const uint64_t frameNs = uint64_t(rateD_) * 1000000000ULL / rateN_;
		const bool pace = drm_.isAtomic() && drm_.pacePairs();
		if (pace) std::fprintf(stderr, "DMABUF cadence=2:1\n");
		uint64_t origin = 0, segFrames = 0, lastEnd = 0;
		std::unique_lock<std::mutex> lock(presentMutex_);
		for (;;) {
			presentCv_.wait(lock, [&] { return mailbox_.slot >= 0 || presenterStop_ || stop_.load(); });
			if (presenterStop_ || stop_.load()) break;
			PresentItem item = mailbox_;
			mailbox_ = {};
			lock.unlock();

			uint64_t startNs = 0;
			// At twice the source rate, avoid a one-refresh flash followed by
			// a three-refresh hold. Skip pacing on startup or during catch-up.
			if (pace && lastEnd && framesPresented_.load() >= 10 && item.rxUs > 0) {
				const uint64_t now = monotonicNs();
				const uint64_t earliest = lastEnd + frameNs / 2 + 500000;
				const int64_t ageUs = steadyUs(Clock::now()) - item.rxUs;
				if (now < earliest && ageUs >= 0 &&
					uint64_t(ageUs) * 1000 + earliest - now <= frameNs + 1000000)
					sleepUntilNs(earliest);
			}
			if (!drm_.isAtomic()) {
				const uint64_t now = monotonicNs();
				if (!origin) origin = now;
				const uint64_t ticks = segFrames++ * rateD_;
				uint64_t target = origin + ticks / rateN_ * 1000000000ULL +
								  (ticks % rateN_) * 1000000000ULL / rateN_;
				if (now > target + frameNs || target > now + 2 * frameNs) {
					origin = now;
					segFrames = 1;
					target = now;
				}
				if (target > now) sleepUntilNs(target);
			}
			startNs = monotonicNs();
			const bool ok = drm_.present(item.fb);
			const uint64_t endNs = monotonicNs();
			const int64_t doneSteadyUs = steadyUs(Clock::now());

			lock.lock();
			if (!ok) {
				retiredSlots_.push_back(item.slot);
				lock.unlock();
				failWith(1, "DRM plane commit failed");
				return;
			}
			if (activeSlot_ >= 0) retiredSlots_.push_back(activeSlot_);
			activeSlot_ = item.slot;
			const uint64_t n = ++framesPresented_;
			const int64_t ageUs = item.rxUs > 0 ? std::max<int64_t>(0, doneSteadyUs - item.rxUs) : -1;
			std::fprintf(stderr, "DMABUF,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRId64 ",%" PRId64 ",%" PRIu64 "\n",
						 n, lastEnd ? (endNs - lastEnd) : uint64_t(0), endNs - startNs, ageUs, item.decodeUs, droppedStale_.load());
			lastEnd = endNs;
			wakeDecode();
		}
	}

	void decodeLoop() {
		while (!stop_.load()) {
			// Return any capture buffers retired by the presenter thread.
			{
				std::deque<int> toRequeue;
				{
					std::lock_guard<std::mutex> lock(presentMutex_);
					toRequeue.swap(retiredSlots_);
				}
				for (int slot : toRequeue) {
					if (capStreaming_ && !queueCaptureIndex(slot)) {
						failWith(1, "failed to requeue V4L2 capture buffer");
						return;
					}
				}
			}

			// Reclaim finished H.264 OUTPUT buffers.
			while (outStreaming_) {
				v4l2_plane plane{};
				v4l2_buffer b{};
				b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
				b.memory = V4L2_MEMORY_MMAP;
				b.length = 1;
				b.m.planes = &plane;
				if (ioctl(v4lFd_, VIDIOC_DQBUF, &b) < 0) {
					if (errno == EAGAIN) break;
					failWith(1, "VIDIOC_DQBUF(OUTPUT) failed");
					return;
				}
				freeOut_.push_back(b.index);
			}

			// Feed queued H.264 access units into free V4L2 OUTPUT buffers.
			while (!freeOut_.empty()) {
				QueuedAu au{};
				{
					std::lock_guard<std::mutex> lock(inMutex_);
					if (inQueue_.empty()) break;
					au = inQueue_.front();
					inQueue_.pop_front();
					inBytes_ -= au.size;
				}
				const unsigned idx = freeOut_.front();
				freeOut_.pop_front();
				if (au.size > outBufs_[idx].length) {
					pool_.release(au.block);
					freeOut_.push_back(idx);
					failWith(1, "H.264 access unit exceeds V4L2 output buffer");
					return;
				}
				fast_copy::copy_wc_64b(outBufs_[idx].map, au.block.data, au.size);
				const int64_t rxUs = steadyUs(au.received);
				pool_.release(au.block);

				v4l2_plane plane{};
				plane.bytesused = static_cast<uint32_t>(au.size);
				plane.length = outBufs_[idx].length;
				v4l2_buffer b{};
				b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
				b.memory = V4L2_MEMORY_MMAP;
				b.index = idx;
				b.length = 1;
				b.m.planes = &plane;
				b.timestamp.tv_sec = static_cast<time_t>(rxUs / 1000000);
				b.timestamp.tv_usec = static_cast<suseconds_t>(rxUs % 1000000);
				const int64_t queuedUs = steadyUs(Clock::now());
				if (ioctl(v4lFd_, VIDIOC_QBUF, &b) < 0) {
					failWith(1, "VIDIOC_QBUF(OUTPUT) failed");
					return;
				}
				inFlight_.push_back(InFlightAu{rxUs, queuedUs});
				if (inFlight_.size() > kMaxInFlight) inFlight_.pop_front();
				++submittedCount_;
			}

			// Handle V4L2 events (resolution / format change).
			for (;;) {
				v4l2_event ev{};
				if (ioctl(v4lFd_, VIDIOC_DQEVENT, &ev) < 0) break;
				if (ev.type == V4L2_EVENT_SOURCE_CHANGE &&
					(ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION)) {
					teardownCapture();
					if (!setupCapture(true)) {
						if (!fatalCode_.load()) failWith(1, "V4L2 capture reconfiguration failed");
						return;
					}
				}
			}

			// Dequeue decoded NV12 CAPTURE buffers and hand off to the 1-slot DRM mailbox.
			while (capStreaming_) {
				v4l2_plane plane{};
				v4l2_buffer b{};
				b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
				b.memory = V4L2_MEMORY_MMAP;
				b.length = 1;
				b.m.planes = &plane;
				if (ioctl(v4lFd_, VIDIOC_DQBUF, &b) < 0) {
					if (errno == EAGAIN || errno == EPIPE) break;
					failWith(1, "VIDIOC_DQBUF(CAPTURE) failed");
					return;
				}
				const int64_t dequeuedUs = steadyUs(Clock::now());
				if ((b.flags & V4L2_BUF_FLAG_ERROR) || plane.bytesused == 0) {
					if (!(b.flags & V4L2_BUF_FLAG_LAST)) queueCaptureIndex(static_cast<int>(b.index));
					continue;
				}
				if (framesPresented_.load() == 0) {
					v4l2_selection crop{};
					crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
					crop.target = V4L2_SEL_TGT_COMPOSE;
					if (ioctl(v4lFd_, VIDIOC_G_SELECTION, &crop) == 0 &&
						(crop.r.left != 0 || crop.r.top != 0 ||
						 crop.r.width != kWidth || crop.r.height != kHeight)) {
						queueCaptureIndex(static_cast<int>(b.index));
						failWith(3, "unsupported decoded H.264 crop");
						return;
					}
				}
				uint32_t fb = 0;
				if (!drm_.ensureImported(v4lFd_, capLayout_, b, fb)) {
					queueCaptureIndex(static_cast<int>(b.index));
					failWith(1, "failed to import V4L2 DMA-BUF into DRM");
					return;
				}
				const int64_t rxUs = static_cast<int64_t>(b.timestamp.tv_sec) * 1000000 +
									 static_cast<int64_t>(b.timestamp.tv_usec);
				int64_t decodeUs = -1;
				for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
					if (it->rxUs == rxUs) {
						decodeUs = std::max<int64_t>(0, dequeuedUs - it->queuedUs);
						inFlight_.erase(it);
						break;
					}
				}
				int superseded = -1;
				{
					std::lock_guard<std::mutex> lock(presentMutex_);
					if (mailbox_.slot >= 0) {
						superseded = mailbox_.slot;
						++droppedStale_;
					}
					mailbox_ = PresentItem{static_cast<int>(b.index), fb, rxUs, decodeUs};
				}
				if (superseded >= 0 && !queueCaptureIndex(superseded)) {
					failWith(1, "failed to requeue superseded capture buffer");
					return;
				}
				presentCv_.notify_one();
			}

			bool wantOut = false;
			{
				std::lock_guard<std::mutex> lock(inMutex_);
				wantOut = !inQueue_.empty() && !freeOut_.empty();
			}
			if (wantOut) continue;

			short v4lEvents = POLLPRI;
			if (capStreaming_) v4lEvents |= POLLIN;
			{
				std::lock_guard<std::mutex> lock(inMutex_);
				if (!inQueue_.empty()) v4lEvents |= POLLOUT;
			}
			if (freeOut_.size() < outBufs_.size()) v4lEvents |= POLLOUT;

			pollfd pfds[2] = {
				{v4lFd_, v4lEvents, 0},
				{wakeFd_, POLLIN, 0},
			};
			const int rc = poll(pfds, 2, 50);
			if (rc > 0 && (pfds[1].revents & POLLIN)) {
				uint64_t val = 0;
				while (read(wakeFd_, &val, sizeof(val)) > 0) {}
			}
		}
	}

public:
	static int checkDevices() {
		const int decoder = openDecoderDevice();
		if (decoder < 0) {
			std::fputs("DRM probe: no streaming V4L2 H.264 decoder with NV12 capture\n", stderr);
			return 1;
		}
		close(decoder);
		DrmNv12Output output;
		if (output.openOutput(30, 1, true) != DrmNv12Output::OpenStatus::ok) {
			std::fputs("DRM probe: no compatible HDMI CRTC and NV12 plane with PRIME import\n", stderr);
			return 1;
		}
		return 0;
	}

	enum class SubmitResult { queued, full, failed };
	using Result = SubmitResult;

	~V4l2DrmPipeline() { shutdown(); }

	int init(unsigned rateN, unsigned rateD) {
		if (!rateN || rateN > 120000 || !rateD || rateD > 1001 || rateN < rateD || rateN > 120 * rateD)
			return 3;
		rateN_ = rateN;
		rateD_ = rateD;

		const auto drmStatus = drm_.openOutput(static_cast<int>(rateN), static_cast<int>(rateD));
		if (drmStatus == DrmNv12Output::OpenStatus::unsupported) return 3;
		if (drmStatus != DrmNv12Output::OpenStatus::ok) return 1;

		v4lFd_ = openDecoderDevice();
		if (v4lFd_ < 0) {
			drm_.closeOutput();
			return 1;
		}
		wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (wakeFd_ < 0) {
			shutdown();
			return 1;
		}

		v4l2_event_subscription sub{};
		sub.type = V4L2_EVENT_SOURCE_CHANGE;
		if (ioctl(v4lFd_, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) {
			shutdown();
			return 1;
		}
		v4l2_event_subscription eos{};
		eos.type = V4L2_EVENT_EOS;
		ioctl(v4lFd_, VIDIOC_SUBSCRIBE_EVENT, &eos);

		v4l2_format outFmt{};
		outFmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		outFmt.fmt.pix_mp.width = kWidth;
		outFmt.fmt.pix_mp.height = kHeight;
		outFmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
		outFmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
		outFmt.fmt.pix_mp.num_planes = 1;
		outFmt.fmt.pix_mp.plane_fmt[0].sizeimage = 2 * 1024 * 1024;
		if (ioctl(v4lFd_, VIDIOC_S_FMT, &outFmt) < 0) {
			shutdown();
			return 1;
		}

		v4l2_format capFmt{};
		capFmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		capFmt.fmt.pix_mp.width = kWidth;
		capFmt.fmt.pix_mp.height = kHeight;
		capFmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
		capFmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
		capFmt.fmt.pix_mp.num_planes = 1;
		ioctl(v4lFd_, VIDIOC_S_FMT, &capFmt);

		v4l2_requestbuffers req{};
		req.count = kOutBuffers;
		req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		req.memory = V4L2_MEMORY_MMAP;
		if (ioctl(v4lFd_, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
			shutdown();
			return 1;
		}
		outBufs_.resize(req.count);
		for (unsigned i = 0; i < req.count; ++i) {
			v4l2_plane plane{};
			v4l2_buffer b{};
			b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
			b.memory = V4L2_MEMORY_MMAP;
			b.index = i;
			b.length = 1;
			b.m.planes = &plane;
			if (ioctl(v4lFd_, VIDIOC_QUERYBUF, &b) < 0) {
				shutdown();
				return 1;
			}
			void* mapped = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE,
								MAP_SHARED, v4lFd_, plane.m.mem_offset);
			if (mapped == MAP_FAILED) {
				shutdown();
				return 1;
			}
			outBufs_[i] = MmapBuffer{mapped, plane.length};
			freeOut_.push_back(i);
		}

		uint32_t outType = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		if (ioctl(v4lFd_, VIDIOC_STREAMON, &outType) < 0) {
			shutdown();
			return 1;
		}
		outStreaming_ = true;
		if (!setupCapture(false)) {
			const int code = fatalCode_.load() ? fatalCode_.load() : 1;
			shutdown();
			return code;
		}
		decodeThread_ = std::thread([this] { decodeLoop(); });
		return 0;
	}

	bool failed() const { return fatalCode_.load() != 0; }
	int errorCode() const { return fatalCode_.load(); }
	unsigned writtenCount() const { return submittedCount_.load(); }

	size_t depth() {
		std::lock_guard<std::mutex> lock(inMutex_);
		return inQueue_.size();
	}

	Clock::duration oldestAge(Clock::time_point now) {
		std::lock_guard<std::mutex> lock(inMutex_);
		return inQueue_.empty() ? Clock::duration::zero() : (now - inQueue_.front().queued);
	}

	size_t flush() {
		std::deque<QueuedAu> dropped;
		{
			std::lock_guard<std::mutex> lock(inMutex_);
			dropped.swap(inQueue_);
			inBytes_ = 0;
		}
		const size_t n = dropped.size();
		for (auto& item : dropped) pool_.release(item.block);
		return n;
	}

	SubmitResult submit(const unsigned char* payload, size_t size,
						const unsigned char* extra, size_t extraSize,
						bool delimiter, Clock::time_point receivedAt) {
		if (failed()) return SubmitResult::failed;
		const size_t suffix = delimiter ? sizeof(kAud) : 0;
		if (size > kMaxBytes - suffix || extraSize > kMaxBytes - suffix - size)
			return SubmitResult::full;
		const size_t total = extraSize + size + suffix;
		{
			std::lock_guard<std::mutex> lock(inMutex_);
			if (inQueue_.size() >= kMaxPackets || total > kMaxBytes - inBytes_)
				return SubmitResult::full;
		}
		auto blk = pool_.acquire(total + 64);
		if (!blk.data) return SubmitResult::failed;
		if (extraSize) fast_copy::copy_nt_64b(blk.data, extra, extraSize);
		fast_copy::copy_nt_64b(blk.data + extraSize, payload, size);
		if (suffix) std::memcpy(blk.data + extraSize + size, kAud, suffix);
		{
			std::lock_guard<std::mutex> lock(inMutex_);
			if (failed()) {
				pool_.release(blk);
				return SubmitResult::failed;
			}
			if (inQueue_.size() >= kMaxPackets || total > kMaxBytes - inBytes_) {
				pool_.release(blk);
				return SubmitResult::full;
			}
			inQueue_.push_back(QueuedAu{blk, total, receivedAt, Clock::now()});
			inBytes_ += total;
		}
		wakeDecode();
		return SubmitResult::queued;
	}

	void shutdown() {
		stop_.store(true);
		presentCv_.notify_all();
		wakeDecode();
		if (decodeThread_.joinable()) decodeThread_.join();
		teardownCapture();
		if (v4lFd_ >= 0) {
			if (outStreaming_) {
				uint32_t type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
				ioctl(v4lFd_, VIDIOC_STREAMOFF, &type);
				outStreaming_ = false;
			}
			for (auto& b : outBufs_) {
				if (b.map != MAP_FAILED) munmap(b.map, b.length);
			}
			outBufs_.clear();
			freeOut_.clear();
			v4l2_requestbuffers req{};
			req.count = 0;
			req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
			req.memory = V4L2_MEMORY_MMAP;
			ioctl(v4lFd_, VIDIOC_REQBUFS, &req);
			close(v4lFd_);
			v4lFd_ = -1;
		}
		if (wakeFd_ >= 0) {
			close(wakeFd_);
			wakeFd_ = -1;
		}
		flush();
		if (framesPresented_.load() > 0 || drm_.fd() >= 0) {
			std::fprintf(stderr, "DMABUF presented=%" PRIu64 " unique_imports=%u dropped_stale=%" PRIu64 "\n",
						 framesPresented_.load(), drm_.importedCount(), droppedStale_.load());
		}
		drm_.closeOutput();
	}
};

} // namespace hx_direct
