#pragma once
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace uyvy_output {
// The SDK owns src. The DRM dumb buffer owns dst. Neither requires SIMD alignment.
enum class Packed { yuyv, yvyu, vyuy };

#if defined(__ARM_NEON) || defined(__aarch64__)
template<Packed order>
inline uint8x16_t shuffle_vec(uint8x16_t input, uint8x16_t mask) {
    if constexpr (order == Packed::yuyv) {
        (void)mask;
        return vrev16q_u8(input);
    } else {
#ifdef __aarch64__
        return vqtbl1q_u8(input, mask);
#else
        const uint8x8x2_t table = {{vget_low_u8(input), vget_high_u8(input)}};
        return vcombine_u8(vtbl2_u8(table, vget_low_u8(mask)), vtbl2_u8(table, vget_high_u8(mask)));
#endif
    }
}
#endif

template<Packed order>
inline void shuffle_packed(const uint8_t* __restrict__ src, uint8_t* __restrict__ dst, size_t bytes) {
    // One group encodes U,Y0,V,Y1. The caller has validated an even width.
    size_t done = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    constexpr uint8_t indices[16] = {
        2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15
    };
    constexpr uint8_t rotate[16] = {
        1,2,3,0, 5,6,7,4, 9,10,11,8, 13,14,15,12
    };
    const uint8x16_t mask = vld1q_u8(order == Packed::yvyu ? rotate : indices);
    const size_t wide = bytes & ~size_t{63};
    for (; done < wide; done += 64) {
        __builtin_prefetch(src + done + 384, 0, 0);
        const uint8x16_t r0 = shuffle_vec<order>(vld1q_u8(src + done), mask);
        const uint8x16_t r1 = shuffle_vec<order>(vld1q_u8(src + done + 16), mask);
        const uint8x16_t r2 = shuffle_vec<order>(vld1q_u8(src + done + 32), mask);
        const uint8x16_t r3 = shuffle_vec<order>(vld1q_u8(src + done + 48), mask);
        vst1q_u8(dst + done, r0);
        vst1q_u8(dst + done + 16, r1);
        vst1q_u8(dst + done + 32, r2);
        vst1q_u8(dst + done + 48, r3);
    }
    const size_t bulk = bytes & ~size_t{15};
    for (; done < bulk; done += 16) {
        vst1q_u8(dst + done, shuffle_vec<order>(vld1q_u8(src + done), mask));
    }
#endif
    const auto* tail_src = src + done;
    auto* tail_dst = dst + done;
    for (size_t x = 0; x + 4 <= bytes - done; x += 4) {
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

// Converts BGRA/BGRX directly into UYVY (BT.709 for >=720p, BT.601 for SD).
inline void convert_bgra_to_uyvy(const uint8_t* __restrict__ src, int srcStride,
                                 uint8_t* __restrict__ dst, int dstStride,
                                 int width, int height) {
    const bool hd = height >= 720;
    const int rY = hd ? 47 : 66, gY = hd ? 157 : 129, bY = hd ? 16 : 25;
    const int rU = hd ? -26 : -38, gU = hd ? -87 : -74;
    const int gV = hd ? -102 : -94, bV = hd ? -10 : -18;
    const auto byte = [](int value) { return static_cast<uint8_t>(std::clamp(value, 0, 255)); };
#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x8_t coeffRY = vdup_n_u8(static_cast<uint8_t>(rY));
    const uint8x8_t coeffGY = vdup_n_u8(static_cast<uint8_t>(gY));
    const uint8x8_t coeffBY = vdup_n_u8(static_cast<uint8_t>(bY));
    const uint16x8_t yBias = vdupq_n_u16(16 * 256 + 128);
    const int32x4_t uvBias = vdupq_n_s32(128 * 512 + 256);
#endif
    for (int y = 0; y < height; ++y) {
        const auto* rowSrc = src + static_cast<size_t>(y) * srcStride;
        auto* rowDst = dst + static_cast<size_t>(y) * dstStride;
        int x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (; x + 16 <= width; x += 16) {
            __builtin_prefetch(rowSrc + static_cast<size_t>(x) * 4 + 384, 0, 0);
            const uint8x16x4_t bgra = vld4q_u8(rowSrc + static_cast<size_t>(x) * 4);
            uint16x8_t yLo16 = vmlal_u8(yBias, vget_low_u8(bgra.val[2]), coeffRY);
            yLo16 = vmlal_u8(yLo16, vget_low_u8(bgra.val[1]), coeffGY);
            yLo16 = vmlal_u8(yLo16, vget_low_u8(bgra.val[0]), coeffBY);
            uint16x8_t yHi16 = vmlal_u8(yBias, vget_high_u8(bgra.val[2]), coeffRY);
            yHi16 = vmlal_u8(yHi16, vget_high_u8(bgra.val[1]), coeffGY);
            yHi16 = vmlal_u8(yHi16, vget_high_u8(bgra.val[0]), coeffBY);
            const uint8x16_t y16 = vcombine_u8(vshrn_n_u16(yLo16, 8), vshrn_n_u16(yHi16, 8));

            const int16x8_t bPair = vreinterpretq_s16_u16(vpaddlq_u8(bgra.val[0]));
            const int16x8_t gPair = vreinterpretq_s16_u16(vpaddlq_u8(bgra.val[1]));
            const int16x8_t rPair = vreinterpretq_s16_u16(vpaddlq_u8(bgra.val[2]));

            int32x4_t uLo = vmlal_n_s16(uvBias, vget_low_s16(rPair), static_cast<int16_t>(rU));
            uLo = vmlal_n_s16(uLo, vget_low_s16(gPair), static_cast<int16_t>(gU));
            uLo = vmlal_n_s16(uLo, vget_low_s16(bPair), 112);
            int32x4_t uHi = vmlal_n_s16(uvBias, vget_high_s16(rPair), static_cast<int16_t>(rU));
            uHi = vmlal_n_s16(uHi, vget_high_s16(gPair), static_cast<int16_t>(gU));
            uHi = vmlal_n_s16(uHi, vget_high_s16(bPair), 112);
            const uint8x8_t u8 = vqmovun_s16(vcombine_s16(vshrn_n_s32(uLo, 9), vshrn_n_s32(uHi, 9)));

            int32x4_t vLo = vmlal_n_s16(uvBias, vget_low_s16(rPair), 112);
            vLo = vmlal_n_s16(vLo, vget_low_s16(gPair), static_cast<int16_t>(gV));
            vLo = vmlal_n_s16(vLo, vget_low_s16(bPair), static_cast<int16_t>(bV));
            int32x4_t vHi = vmlal_n_s16(uvBias, vget_high_s16(rPair), 112);
            vHi = vmlal_n_s16(vHi, vget_high_s16(gPair), static_cast<int16_t>(gV));
            vHi = vmlal_n_s16(vHi, vget_high_s16(bPair), static_cast<int16_t>(bV));
            const uint8x8_t v8 = vqmovun_s16(vcombine_s16(vshrn_n_s32(vLo, 9), vshrn_n_s32(vHi, 9)));

            const uint8x8x2_t uvPair = vzip_u8(u8, v8);
            const uint8x16_t uv16 = vcombine_u8(uvPair.val[0], uvPair.val[1]);
            const uint8x16x2_t uyvy = vzipq_u8(uv16, y16);
            vst1q_u8(rowDst + static_cast<size_t>(x) * 2, uyvy.val[0]);
            vst1q_u8(rowDst + static_cast<size_t>(x) * 2 + 16, uyvy.val[1]);
        }
#endif
        const auto* s = rowSrc + static_cast<size_t>(x) * 4;
        auto* d = rowDst + static_cast<size_t>(x) * 2;
        for (; x < width; x += 2, s += 8, d += 4) {
            const int b = s[0] + s[4], g = s[1] + s[5], r = s[2] + s[6];
            d[0] = byte((128 * 512 + rU * r + gU * g + 112 * b + 256) / 512);
            d[2] = byte((128 * 512 + 112 * r + gV * g + bV * b + 256) / 512);
            d[1] = byte(16 + (rY * s[2] + gY * s[1] + bY * s[0] + 128) / 256);
            d[3] = byte(16 + (rY * s[6] + gY * s[5] + bY * s[4] + 128) / 256);
        }
    }
}
} // namespace uyvy_output
