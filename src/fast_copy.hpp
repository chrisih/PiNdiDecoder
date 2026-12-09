#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace fast_copy {

// 64-byte streaming copy into Write-Combined DRM dumb buffers (MAP_DUMB / MT_NORMAL_NC).
// Fills an entire 64-byte Cortex-A53 write-merge buffer per iteration while streaming src into L1.
inline void copy_wc_64b(void* __restrict__ dst, const void* __restrict__ src, size_t bytes) {
#if defined(__aarch64__)
	if (((reinterpret_cast<uintptr_t>(dst) & 15u) == 0) && bytes >= 64) {
		auto* d = static_cast<uint8_t*>(dst);
		const auto* s = static_cast<const uint8_t*>(src);
		size_t blocks = bytes >> 6;
		asm volatile(
			"1:\n"
			"prfm pldl1strm, [%[s], #384]\n"
			"ldp q0, q1, [%[s]], #64\n"
			"ldp q2, q3, [%[s], #-32]\n"
			"stp q0, q1, [%[d]], #64\n"
			"stp q2, q3, [%[d], #-32]\n"
			"subs %[n], %[n], #1\n"
			"b.ne 1b\n"
			: [d] "+r"(d), [s] "+r"(s), [n] "+r"(blocks)
			:
			: "v0", "v1", "v2", "v3", "memory", "cc"
		);
		const size_t tail = bytes & 63u;
		if (tail) std::memcpy(d, s, tail);
		return;
	}
#endif
	if (bytes) std::memcpy(dst, src, bytes);
}

// 64-byte non-temporal copy into normal cached memory using AArch64 STNP (not available via GCC arm_neon.h).
// Aligns dst to 64-byte cache lines first so stores bypass Write-Allocate and keep the 512 KB L2 cache intact.
inline void copy_nt_64b(void* __restrict__ dst, const void* __restrict__ src, size_t bytes) {
#if defined(__aarch64__)
	auto* d = static_cast<uint8_t*>(dst);
	const auto* s = static_cast<const uint8_t*>(src);
	if (bytes >= 128) {
		const size_t misalign = reinterpret_cast<uintptr_t>(d) & 63u;
		if (misalign) {
			const size_t lead = 64u - misalign;
			std::memcpy(d, s, lead);
			d += lead;
			s += lead;
			bytes -= lead;
		}
		size_t blocks = bytes >> 6;
		if (blocks) {
			asm volatile(
				"1:\n"
				"prfm pldl1strm, [%[s], #384]\n"
				"ldp q0, q1, [%[s]], #64\n"
				"ldp q2, q3, [%[s], #-32]\n"
				"stnp q0, q1, [%[d]]\n"
				"stnp q2, q3, [%[d], #32]\n"
				"add %[d], %[d], #64\n"
				"subs %[n], %[n], #1\n"
				"b.ne 1b\n"
				: [d] "+r"(d), [s] "+r"(s), [n] "+r"(blocks)
				:
				: "v0", "v1", "v2", "v3", "memory", "cc"
			);
			const size_t copied = (bytes & ~size_t{63});
			bytes -= copied;
		}
	}
	if (bytes) std::memcpy(d, s, bytes);
#else
	if (bytes) std::memcpy(dst, src, bytes);
#endif
}

inline void copy_plane_wc(uint8_t* dst, int dstStride, const uint8_t* src, int srcStride, size_t rowBytes, size_t rows) {
	if (!rows || !rowBytes) return;
	if (dstStride == static_cast<int>(rowBytes) && srcStride == static_cast<int>(rowBytes)) {
		copy_wc_64b(dst, src, rowBytes * rows);
		return;
	}
	for (size_t y = 0; y < rows; ++y) {
		copy_wc_64b(dst + y * static_cast<size_t>(dstStride),
					src + y * static_cast<size_t>(srcStride),
					rowBytes);
	}
}

} // namespace fast_copy
