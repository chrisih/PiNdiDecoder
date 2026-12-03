#pragma once
#include <arm_neon.h>
#include <cstddef>
#include <cstdint>

namespace uyvy_output {
// The SDK owns src. The DRM dumb buffer owns dst. Neither requires SIMD alignment.
enum class Packed { yuyv, yvyu, vyuy };

template<Packed order>
inline void shuffle_packed(const uint8_t* __restrict__ src, uint8_t* __restrict__ dst, size_t bytes) {
    // One group encodes U,Y0,V,Y1. The caller has validated an even width.
    constexpr uint8_t indices[16] = {
        2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15
    };
    constexpr uint8_t rotate[16] = {
        1,2,3,0, 5,6,7,4, 9,10,11,8, 13,14,15,12
    };
    const size_t bulk = bytes & ~size_t{15};
    for (size_t x = 0; x < bulk; x += 16) {
        const uint8x16_t input = vld1q_u8(src + x);
        uint8x16_t result;
        if constexpr (order == Packed::yuyv) {
            result = vrev16q_u8(input);
        } else {
            const uint8x16_t mask = vld1q_u8(order == Packed::yvyu ? rotate : indices);
#ifdef __aarch64__
            result = vqtbl1q_u8(input, mask);
#else
            const uint8x8x2_t table = {{vget_low_u8(input), vget_high_u8(input)}};
            result = vcombine_u8(vtbl2_u8(table, vget_low_u8(mask)), vtbl2_u8(table, vget_high_u8(mask)));
#endif
        }
        vst1q_u8(dst + x, result);
    }
    const auto* tail_src = src + bulk;
    auto* tail_dst = dst + bulk;
    for (size_t x = 0; x < (bytes & 15); x += 4) {
        if constexpr (order == Packed::yuyv) {
            tail_dst[x] = tail_src[x+1]; tail_dst[x+1] = tail_src[x]; tail_dst[x+2] = tail_src[x+3]; tail_dst[x+3] = tail_src[x+2];
        } else if constexpr (order == Packed::yvyu) {
            tail_dst[x] = tail_src[x+1]; tail_dst[x+1] = tail_src[x+2]; tail_dst[x+2] = tail_src[x+3]; tail_dst[x+3] = tail_src[x];
        } else {
            tail_dst[x] = tail_src[x+2]; tail_dst[x+1] = tail_src[x+1]; tail_dst[x+2] = tail_src[x]; tail_dst[x+3] = tail_src[x+3];
        }
    }
}

template<Packed order>
inline void copy_packed(const uint8_t* src, uint8_t* dst, size_t w, size_t h, size_t stride, size_t pitch) {
    const size_t bytes = 2 * w;
    if (stride == bytes && pitch == bytes) {
        shuffle_packed<order>(src, dst, bytes * h);
        return;
    }
    for (size_t y = 0; y < h; ++y)
        shuffle_packed<order>(src + y * stride, dst + y * pitch, bytes);
}
} // namespace uyvy_output
