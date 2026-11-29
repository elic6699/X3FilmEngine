// tone_equalizer.hpp — 引导滤波分区色调映射（通用 RAW host 版）
//
// 与 macOS `GenericToneEqualizer.swift`、Windows 外壳 `src/tone_equalizer.cpp`
// 的 X3L_ApplyToneEqualizer 是同一套数学、同一组常量：
//   · 线性无界 RGB → 曝光后 log2 图（Rec.709 Y 与 max-RGB 0.65/0.35 混合）
//   · 下采样长边 ~512px，自引导滤波（可分离盒式，eps=0.25 EV^2）
//   · 9 档 EV 节点 [-8.5..+2.5]，sigma=1.25 高斯平滑增益，exp2(deltaEV) 缩放线性 RGB
//   · shadow +1 → +2.4 EV / -1 → -1.6 EV；highlight +1 → -3.0 EV / -1 → +1.8 EV
//
// 输入必须是**线性 sRGB、允许越界**的浮点帧（与 Mac TE 的 buf 同域）；
// 调用方负责 ProPhoto ↔ sRGB 换域，以及施加后把 shadow/highlight 归零防重复。
//
// 零滑杆 / X3L_GENERIC_METAL_TE=0 / X3L_TONE_EQUALIZER=0 时不施加，返回 false。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "generic_develop.hpp"   // spkhost::graw::parallel_rows

namespace spkhost {
namespace tone_equalizer {

inline bool enabled() {
    const char *e1 = std::getenv("X3L_GENERIC_METAL_TE");
    if (e1 && std::strcmp(e1, "0") == 0) return false;
    const char *e2 = std::getenv("X3L_TONE_EQUALIZER");
    if (e2 && std::strcmp(e2, "0") == 0) return false;
    return true;
}

inline void make_band_gains(double shadow, double highlight, float gains[9]) {
    const float s = static_cast<float>(std::clamp(shadow, -1.0, 1.0));
    const float h = static_cast<float>(std::clamp(highlight, -1.0, 1.0));
    const float sScale = (s >= 0.0f) ? (s * 2.4f) : (s * 1.6f);
    static constexpr float sWeights[9] = {
        1.00f, 0.96f, 0.82f, 0.48f, 0.10f, 0.00f, 0.00f, 0.00f, 0.00f
    };
    const float hScale = (h >= 0.0f) ? (-h * 3.0f) : (-h * 1.8f);
    static constexpr float hWeights[9] = {
        0.00f, 0.00f, 0.00f, 0.02f, 0.10f, 0.42f, 0.78f, 0.94f, 1.00f
    };
    for (int i = 0; i < 9; ++i)
        gains[i] = sWeights[i] * sScale + hWeights[i] * hScale;
}

// O(1)/pixel 可分离盒式滤波（RG 双通道打包，长度 w*h*2）
inline void box_filter_rg(const std::vector<float> &src, std::vector<float> &tmp,
                          std::vector<float> &dst, int w, int h, int radius) {
    const int win = 2 * radius + 1;
    const float invWin = 1.0f / static_cast<float>(win);
    for (int y = 0; y < h; ++y) {
        const float *inRow = src.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 2;
        float *outRow = tmp.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 2;
        float sum0 = 0.0f, sum1 = 0.0f;
        for (int dx = -radius; dx <= radius; ++dx) {
            const int sx = std::clamp(dx, 0, w - 1);
            sum0 += inRow[sx * 2];
            sum1 += inRow[sx * 2 + 1];
        }
        outRow[0] = sum0 * invWin;
        outRow[1] = sum1 * invWin;
        for (int x = 1; x < w; ++x) {
            const int xRem = std::clamp(x - 1 - radius, 0, w - 1);
            const int xAdd = std::clamp(x + radius, 0, w - 1);
            sum0 += inRow[xAdd * 2] - inRow[xRem * 2];
            sum1 += inRow[xAdd * 2 + 1] - inRow[xRem * 2 + 1];
            outRow[x * 2] = sum0 * invWin;
            outRow[x * 2 + 1] = sum1 * invWin;
        }
    }
    const size_t rowStride = static_cast<size_t>(w) * 2;
    for (int x = 0; x < w; ++x) {
        const size_t xOff = static_cast<size_t>(x) * 2;
        float sum0 = 0.0f, sum1 = 0.0f;
        for (int dy = -radius; dy <= radius; ++dy) {
            const int sy = std::clamp(dy, 0, h - 1);
            const size_t idx = static_cast<size_t>(sy) * rowStride + xOff;
            sum0 += tmp[idx];
            sum1 += tmp[idx + 1];
        }
        dst[xOff] = sum0 * invWin;
        dst[xOff + 1] = sum1 * invWin;
        for (int y = 1; y < h; ++y) {
            const int yRem = std::clamp(y - 1 - radius, 0, h - 1);
            const int yAdd = std::clamp(y + radius, 0, h - 1);
            const size_t idxRem = static_cast<size_t>(yRem) * rowStride + xOff;
            const size_t idxAdd = static_cast<size_t>(yAdd) * rowStride + xOff;
            sum0 += tmp[idxAdd] - tmp[idxRem];
            sum1 += tmp[idxAdd + 1] - tmp[idxRem + 1];
            const size_t idxOut = static_cast<size_t>(y) * rowStride + xOff;
            dst[idxOut] = sum0 * invWin;
            dst[idxOut + 1] = sum1 * invWin;
        }
    }
}

// 在 linear sRGB 浮点帧（w*h*3，可越界）上施加分区色调映射。
// 返回 true 表示确实改写；linOut 与 linIn 等长。
inline bool apply(const float *linIn, int w, int h,
                  double shadow, double highlight, double exposure,
                  std::vector<float> &linOut) {
    if (!enabled() || !linIn || w <= 0 || h <= 0) return false;
    if (std::fabs(shadow) <= 1e-4 && std::fabs(highlight) <= 1e-4) return false;

    const size_t npix = static_cast<size_t>(w) * static_cast<size_t>(h);
    const float exposureEV = static_cast<float>(exposure);
    std::vector<float> logLum(npix);

    // 1. 线性无界 RGB → 曝光后 log2 曝光图
    graw::parallel_rows(static_cast<uint32_t>(h), [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(w);
            const float *src = linIn + rowBase * 3;
            float *dst = logLum.data() + rowBase;
            for (int x = 0; x < w; ++x) {
                const float r = std::max(src[x * 3], 0.0f);
                const float g = std::max(src[x * 3 + 1], 0.0f);
                const float b = std::max(src[x * 3 + 2], 0.0f);
                const float yRec = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                const float m = std::max({r, g, b});
                const float lum = 0.65f * yRec + 0.35f * m;
                const float ev = std::log2(std::max(lum, 1e-5f)) + exposureEV;
                dst[x] = std::clamp(ev, -12.0f, 8.0f);
            }
        }
    });

    // 2. 下采样到长边 ~512px：(I, I*I)
    const int maxDim = std::max(w, h);
    const int ds = std::clamp(maxDim / 512, 1, 8);
    const int smallW = std::max(1, (w + ds - 1) / ds);
    const int smallH = std::max(1, (h + ds - 1) / ds);
    const int fullRadius = std::clamp(static_cast<int>(maxDim * 0.03), 8, 64);
    const int smallRadius = std::clamp(fullRadius / ds, 3, 24);
    const size_t smallPix = static_cast<size_t>(smallW) * static_cast<size_t>(smallH);
    std::vector<float> smallA(smallPix * 2), smallB(smallPix * 2), smallC(smallPix * 2);

    for (int sy = 0; sy < smallH; ++sy) {
        const int y0 = (sy * h) / smallH;
        const int y1 = std::min(h, std::max(y0 + 1, ((sy + 1) * h) / smallH));
        for (int sx = 0; sx < smallW; ++sx) {
            const int x0 = (sx * w) / smallW;
            const int x1 = std::min(w, std::max(x0 + 1, ((sx + 1) * w) / smallW));
            float sumI = 0.0f, sumII = 0.0f;
            int cnt = 0;
            for (int y = y0; y < y1; ++y) {
                const float *row = logLum.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
                for (int x = x0; x < x1; ++x) {
                    const float v = row[x];
                    sumI += v;
                    sumII += v * v;
                    ++cnt;
                }
            }
            const float inv = (cnt > 0) ? (1.0f / static_cast<float>(cnt)) : 1.0f;
            const size_t o = (static_cast<size_t>(sy) * static_cast<size_t>(smallW) +
                              static_cast<size_t>(sx)) * 2;
            smallA[o] = sumI * inv;
            smallA[o + 1] = sumII * inv;
        }
    }

    // 3. 盒式滤波 (mean_I, mean_II)
    box_filter_rg(smallA, smallB, smallC, smallW, smallH, smallRadius);
    // 4. 引导滤波系数 (a, b)，eps = 0.25 (EV^2)
    constexpr float kEps = 0.25f;
    for (size_t i = 0; i < smallPix; ++i) {
        const float meanI = smallC[i * 2];
        const float meanII = smallC[i * 2 + 1];
        const float varI = std::max(meanII - meanI * meanI, 0.0f);
        const float a = varI / (varI + kEps);
        const float b = meanI - a * meanI;
        smallA[i * 2] = a;
        smallA[i * 2 + 1] = b;
    }
    // 5. 盒式滤波 (mean_a, mean_b)
    box_filter_rg(smallA, smallB, smallC, smallW, smallH, smallRadius);

    // 6. 全分辨率双线性上采样 + 9 档 EV 曲线增益
    float gains[9];
    make_band_gains(shadow, highlight, gains);
    static constexpr float kCenters[9] = {
        -8.5f, -7.0f, -5.5f, -4.0f, -2.5f, -1.2f, 0.0f, 1.2f, 2.5f
    };
    constexpr float kInvTwoSigma2 = 1.0f / (2.0f * 1.25f * 1.25f);
    linOut.resize(npix * 3);
    const float sxRatio = static_cast<float>(smallW) / static_cast<float>(w);
    const float syRatio = static_cast<float>(smallH) / static_cast<float>(h);

    graw::parallel_rows(static_cast<uint32_t>(h), [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const float fy = (static_cast<float>(y) + 0.5f) * syRatio - 0.5f;
            const int iy0 = std::clamp(static_cast<int>(std::floor(fy)), 0, smallH - 1);
            const int iy1 = std::min(iy0 + 1, smallH - 1);
            const float ty = std::clamp(fy - static_cast<float>(iy0), 0.0f, 1.0f);
            const float *abRow0 = smallC.data() + static_cast<size_t>(iy0) * static_cast<size_t>(smallW) * 2;
            const float *abRow1 = smallC.data() + static_cast<size_t>(iy1) * static_cast<size_t>(smallW) * 2;
            const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(w);
            const float *evRow = logLum.data() + rowBase;
            const float *src = linIn + rowBase * 3;
            float *dst = linOut.data() + rowBase * 3;
            for (int x = 0; x < w; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f) * sxRatio - 0.5f;
                const int ix0 = std::clamp(static_cast<int>(std::floor(fx)), 0, smallW - 1);
                const int ix1 = std::min(ix0 + 1, smallW - 1);
                const float tx = std::clamp(fx - static_cast<float>(ix0), 0.0f, 1.0f);
                const float a00 = abRow0[ix0 * 2], b00 = abRow0[ix0 * 2 + 1];
                const float a10 = abRow0[ix1 * 2], b10 = abRow0[ix1 * 2 + 1];
                const float a01 = abRow1[ix0 * 2], b01 = abRow1[ix0 * 2 + 1];
                const float a11 = abRow1[ix1 * 2], b11 = abRow1[ix1 * 2 + 1];
                const float a = (a00 + (a10 - a00) * tx) * (1.0f - ty) +
                                (a01 + (a11 - a01) * tx) * ty;
                const float b = (b00 + (b10 - b00) * tx) * (1.0f - ty) +
                                (b01 + (b11 - b01) * tx) * ty;
                const float maskEV = a * evRow[x] + b;
                float num = 0.0f, den = 0.0f;
                for (int i = 0; i < 9; ++i) {
                    const float d = maskEV - kCenters[i];
                    const float wt = std::exp(-d * d * kInvTwoSigma2);
                    num += wt * gains[i];
                    den += wt;
                }
                const float deltaEV = (den > 1e-6f) ? (num / den) : 0.0f;
                const float scale = std::exp2(deltaEV);
                dst[x * 3]     = src[x * 3]     * scale;
                dst[x * 3 + 1] = src[x * 3 + 1] * scale;
                dst[x * 3 + 2] = src[x * 3 + 2] * scale;
            }
        }
    });
    return true;
}

}  // namespace tone_equalizer
}  // namespace spkhost
