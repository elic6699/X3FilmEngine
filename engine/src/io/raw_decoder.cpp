#include "raw_decoder.hpp"
#include "highlight_reconstruct.hpp"
#include "raw_headroom.hpp"

#include <libraw/libraw.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <iterator>
#include <memory>
#include <thread>
#include <utility>

namespace spk::io {
namespace {

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/* 16 bit 采样 → [0,1] 浮点的查表。直接写 `value / 65535.0` 会让每个元素做一次
 * 双精度除法——42MP 三通道就是 1.26 亿次，是整个 float 阶段的主要耗时。
 * 表项用**同一个表达式**预计算，所以结果与原写法逐位相同；65536 项 × 4 字节
 * = 256 KB，常驻二级缓存。
 * 函数内静态变量的初始化在 C++11 起是线程安全的，多线程首次并发调用也只会
 * 算一遍。 */
const float* unit16_table() {
    static const std::vector<float> table = [] {
        std::vector<float> t(65536);
        for (int i = 0; i < 65536; ++i)
            t[std::size_t(i)] = static_cast<float>(static_cast<double>(i) / 65535.0);
        return t;
    }();
    return table.data();
}

/* 把 [0,count) 切成若干段并行执行，每段只碰自己那一段，因此结果与串行逐位
 * 一致。数据量小或单核时直接串行，省掉线程启动开销。
 * 回调必须不抛异常：抛了会在线程里 std::terminate，而这里只有纯内存搬运。 */
template <typename Fn>
void run_chunks(std::size_t count, const Fn& fn) {
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned threads = std::min<unsigned>(hw ? hw : 1, 8);
    if (threads <= 1 || count < (std::size_t(1) << 20)) {
        fn(std::size_t(0), count);
        return;
    }
    std::vector<std::thread> pool;
    const std::size_t chunk = (count + threads - 1) / threads;
    for (unsigned t = 0; t < threads; ++t) {
        const std::size_t begin = std::size_t(t) * chunk;
        const std::size_t end = std::min<std::size_t>(count, begin + chunk);
        if (begin >= end) break;
        pool.emplace_back([&fn, begin, end] { fn(begin, end); });
    }
    for (auto& worker : pool) worker.join();
}

bool libraw_ok(int status, const char* stage, std::string& error) {
    if (status == LIBRAW_SUCCESS) return true;
    error = std::string(stage) + ": " + LibRaw::strerror(status) +
            " (" + std::to_string(status) + ")";
    return false;
}

bool supported_compression(LibRaw& raw, std::string& error) {
#if !defined(LIBRAW_VERSION) || (LIBRAW_VERSION < LIBRAW_MAKE_VERSION(0, 23, 0))
    const char* decoder = raw.unpack_function_name();
    if (decoder && std::strstr(decoder, "nikon_he_load_raw") != nullptr) {
        const auto& model = raw.imgdata.idata.model;
        error = "RAW unpack (" +
            std::string(std::begin(model), std::find(std::begin(model), std::end(model), '\0')) +
            "): Nikon HE/HE* compression is not supported by bundled LibRaw " +
            LibRaw::version() +
            "; use a lossless-compressed NEF or externally converted RAW DNG";
        return false;
    }
#else
    (void)raw;
    (void)error;
#endif
    return true;
}

void configure_compatible(libraw_output_params_t& params) {
    params.user_qual = 3;  // AHD (LibRaw still selects its native X-Trans path).
    params.half_size = 0;
    params.four_color_rgb = 0;
    params.output_color = 4;
    params.output_bps = 16;
    params.gamm[0] = params.gamm[1] = 1.0;
    params.no_auto_bright = 1;
    params.no_auto_scale = 0;
    params.adjust_maximum_thr = 0.0f;
    params.bright = 1.0f;
    params.use_camera_wb = 1;
    params.use_auto_wb = 0;
    params.use_camera_matrix = 1;
    std::fill(std::begin(params.user_mul), std::end(params.user_mul), 0.0f);
    params.user_black = -1;
    std::fill(std::begin(params.user_cblack), std::end(params.user_cblack), -1000001);
    params.user_sat = -1;
    params.user_flip = -1;
    params.highlight = 0;
    params.exp_correc = 0;
    params.exp_shift = 1.0f;
    params.exp_preser = 0.0f;
    params.threshold = 0.0f;
    params.med_passes = 0;
    params.fbdd_noiserd = 0;
    params.dcb_iterations = 0;
    params.dcb_enhance_fl = 0;
    params.no_interpolation = 0;
    params.output_profile = nullptr;
    params.camera_profile = nullptr;
}

bool capture_source_metadata(const LibRaw& raw, RawMetadata& metadata,
                             std::string& error) {
    const auto& data = raw.imgdata;
    // raw2image_start() restores this saved copy before postprocessing; rawpy
    // reads its source WB and white-level metadata from the same structure.
    const auto& color = data.rawdata.color;
    const auto& sizes = data.sizes;
    for (unsigned c = 0; c < 4; ++c) {
        const float wb = color.cam_mul[c];
        // LibRaw falls back to auto WB when red <= 1e-5, even if the value
        // is positive. Do not report that fallback as camera/as-shot WB.
        if (!std::isfinite(wb) || (c < 3 && wb <= 0.00001f)) {
            error = "RAW metadata: valid camera/as-shot RGB white balance is required";
            return false;
        }
        metadata.camera_whitebalance[c] = wb;
        const std::uint64_t black = std::uint64_t(color.black) + color.cblack[c];
        if (black > std::numeric_limits<std::uint32_t>::max()) {
            error = "RAW metadata: black level overflow";
            return false;
        }
        metadata.black_level_per_channel[c] = static_cast<std::uint32_t>(black);
        metadata.camera_white_level_per_channel[c] = color.linear_max[c];
    }
    metadata.libraw_version = LibRaw::version();
    metadata.libraw_capabilities = LibRaw::capabilities();
    metadata.make.assign(data.idata.make,
                         std::find(std::begin(data.idata.make), std::end(data.idata.make), '\0'));
    metadata.model.assign(data.idata.model,
                          std::find(std::begin(data.idata.model), std::end(data.idata.model), '\0'));
    metadata.sizes_before_postprocess = {
        sizes.raw_width, sizes.raw_height, sizes.width, sizes.height,
        sizes.iwidth, sizes.iheight, sizes.top_margin, sizes.left_margin,
        sizes.pixel_aspect};
    metadata.raw_flip = sizes.flip;
    metadata.as_shot_wb_applied = color.as_shot_wb_applied != 0;
    metadata.black = color.black;
    metadata.white_level = color.maximum;
    metadata.black_pattern_rows = color.cblack[4];
    metadata.black_pattern_cols = color.cblack[5];
    const std::uint64_t pattern_size =
        std::uint64_t(color.cblack[4]) * color.cblack[5];
    constexpr std::size_t pattern_capacity = sizeof(color.cblack) / sizeof(color.cblack[0]) - 6;
    if (pattern_size > pattern_capacity) {
        error = "RAW metadata: repeated black-level pattern exceeds storage";
        return false;
    }
    metadata.black_pattern.assign(color.cblack + 6,
                                  color.cblack + 6 + static_cast<std::size_t>(pattern_size));
    return true;
}

bool supported_headroom_source(LibRaw& raw, std::string& error) {
    const auto& data = raw.imgdata;
    if (data.idata.colors != 3 || data.idata.filters <= 1000 ||
        data.idata.is_foveon || raw.is_floating_point() ||
        raw.is_sraw() || raw.is_nikon_sraw() ||
        data.rawdata.color.as_shot_wb_applied ||
        raw.is_fuji_rotated() || data.sizes.pixel_aspect != 1.0 ||
        data.idata.cdesc[0] != 'R' || data.idata.cdesc[1] != 'G' ||
        data.idata.cdesc[2] != 'B') {
        error = "RAW headroom: only conventional three-colour Bayer RAW with unapplied "
                "as-shot WB and square pixels is supported; use compatible16 for this source";
        return false;
    }
    unsigned counts[3] = {};
    for (int row = 0; row < 8; ++row) {
        for (int col = 0; col < 2; ++col) {
            const int c = raw.FC(row, col);
            if (c != raw.FC(row % 2, col)) {
                error = "RAW headroom: a nonstandard Bayer pattern is unsupported";
                return false;
            }
            if (row < 2) ++counts[c == 3 ? 1 : c];
        }
    }
    // Two greens must occupy opposite corners, as in the four Bayer layouts.
    const auto channel = [&raw](int row, int col) {
        const int c = raw.FC(row, col);
        return c == 3 ? 1 : c;
    };
    if (counts[0] != 1 || counts[1] != 2 || counts[2] != 1 ||
        (channel(0, 0) == 1) != (channel(1, 1) == 1)) {
        error = "RAW headroom: a nonstandard Bayer pattern is unsupported";
        return false;
    }
    return true;
}

class HeadroomLibRaw final : public LibRaw {
public:
    HeadroomLibRaw() : LibRaw(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK) {}

    std::vector<float> converted;
    std::uint32_t converted_width = 0, converted_height = 0;
    std::array<float, 12> matrix{};
    double exposure_restore = 1.0;
    double conversion_ms = 0.0;
    bool conversion_finished = false;
    std::string conversion_error;
    // >0 时在颜色矩阵之前插入 inpaint-opposed 高光重建（见 highlight_reconstruct.hpp）。
    double highlight_reconstruct = 0.0;
    detail::ReconstructResult reconstruct_result;

protected:
    void convert_to_rgb_loop(float out_cam[3][4]) override {
        const auto start = Clock::now();
        if (libraw_internal_data.internal_output_params.raw_color ||
            imgdata.idata.colors != 3 || !imgdata.image) {
            conversion_error = "RAW headroom: no supported three-channel camera-to-ProPhoto transform";
            return;
        }
        std::array<float, 4> applied_wb{};
        std::copy(std::begin(imgdata.color.pre_mul), std::end(imgdata.color.pre_mul),
                  applied_wb.begin());
        if (!detail::headroom_exposure_restore(applied_wb, exposure_restore, conversion_error))
            return;
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 4; ++col)
                matrix[row * 4 + col] = out_cam[row][col];
        const auto& sizes = imgdata.sizes;
        if (highlight_reconstruct > 0.0) {
            // highlight=1 把白平衡归一化到最大乘数，于是每个通道的物理饱和点
            // 落在 65535 * pre_mul[c]；pre_mul 此时已是 max-normalised（<=1），
            // 直接按它逐通道缩放裁剪判据。
            std::array<float, 3> clips{};
            for (int c = 0; c < 3; ++c) {
                const float wb = std::clamp(applied_wb[std::size_t(c)], 1.0f / 32.0f, 1.0f);
                clips[std::size_t(c)] = detail::kHilightMagic * wb;
            }
            conversion_finished = detail::convert_camera_rgb_opposed(
                imgdata.image[0], std::size_t(sizes.width) * sizes.height,
                sizes.width, sizes.height, sizes.flip, matrix, exposure_restore, clips,
                highlight_reconstruct, converted, converted_width, converted_height,
                &reconstruct_result, conversion_error);
        } else {
            conversion_finished = detail::convert_camera_rgb_headroom(
                imgdata.image[0], std::size_t(sizes.width) * sizes.height,
                sizes.width, sizes.height, sizes.flip, matrix, exposure_restore,
                converted, converted_width, converted_height, conversion_error);
        }
        conversion_ms = elapsed_ms(start);
        // dcraw_process may continue its bookkeeping; no clipped uint16 output
        // is subsequently used, and the supported square-pixel Bayer inputs
        // require no post-conversion geometric resampling.
    }
};

// compatible16 约定的浮点出口：只在高光重建开启时使用。
//
// 与 HeadroomLibRaw 的差别只有白平衡归一化基准（这里保持 highlight=0，即
// scale_colors 以最小乘数为 1，compatible16 的既有口径）与输出不夹取。
// 之所以必须绕开 uint16：重建值常常高过白点，dcraw_make_mem_image 的 CLIP
// 会把它截回 65535，等于没重建。
class ReconstructCompatLibRaw final : public LibRaw {
public:
    explicit ReconstructCompatLibRaw(double strength)
        : LibRaw(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK), highlight_reconstruct(strength) {}

    std::vector<float> converted;
    std::uint32_t converted_width = 0, converted_height = 0;
    double conversion_ms = 0.0;
    bool conversion_finished = false;
    std::string conversion_error;
    double highlight_reconstruct = 0.0;
    detail::ReconstructResult reconstruct_result;

protected:
    void convert_to_rgb_loop(float out_cam[3][4]) override {
        const auto start = Clock::now();
        if (libraw_internal_data.internal_output_params.raw_color ||
            imgdata.idata.colors != 3 || !imgdata.image) {
            conversion_error =
                "RAW reconstruct: no supported three-channel camera-to-output transform";
            return;
        }
        std::array<float, 12> matrix{};
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 4; ++col)
                matrix[row * 4 + col] = out_cam[row][col];
        // highlight=0 的 scale_colors 以最小白平衡乘数为 1 归一化，三个通道撞
        // uint16 上限的位置因此不在同一物理点；但对重建来说判据只需要"值是否
        // 已经到顶、不再携带信息"，统一用 0.987 即可（逐通道 clip 只影响
        // soft-clip 渐入的起点，对识别无损）。
        const std::array<float, 3> clips{detail::kHilightMagic, detail::kHilightMagic,
                                         detail::kHilightMagic};
        const auto& sizes = imgdata.sizes;
        conversion_finished = detail::convert_camera_rgb_opposed(
            imgdata.image[0], std::size_t(sizes.width) * sizes.height, sizes.width,
            sizes.height, sizes.flip, matrix, 1.0, clips, highlight_reconstruct, converted,
            converted_width, converted_height, &reconstruct_result, conversion_error);
        conversion_ms = elapsed_ms(start);
    }
};

// 连续色调（LinearRaw）DNG 的浮点出口。
//
// 三通道 LinearRaw（Lightroom 的 JPEG XL 无损导出一类）在 compatible16 下
// 整条链是恒等的：gamma 1/1、bright 1、关闭 auto-bright、无翻转、无黑电平、
// pre_mul 全 1。真正有运算的只剩 convert_to_rgb_loop 里的 3×3 相机矩阵。
// 原流程把这个结果写回 image[] 的 16 bit，宿主导出时再整幅读出来换成浮点，
// 多出一趟 336 MB 写 + 336 MB 读（42MP 实测约 90 ms）。这里在矩阵循环里
// 直接写成浮点：先把矩阵结果按 CLIP 截成 16 bit 的整数，再查同一张
// 1/65535 表——与「写回 16 bit 后整幅转换」逐位相同。
//
// 条件不满足时原样交给基类，后面的 mem_image / 整幅转换照旧走。
class DirectCompatLibRaw final : public LibRaw {
public:
    DirectCompatLibRaw() : LibRaw(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK) {}

    std::vector<float> converted;
    std::uint32_t converted_width = 0, converted_height = 0;
    double conversion_ms = 0.0;
    bool conversion_finished = false;

protected:
    void convert_to_rgb_loop(float out_cam[3][4]) override {
        const auto& sizes = imgdata.sizes;
        const auto& params = imgdata.params;
        const bool identity =
            !libraw_internal_data.internal_output_params.raw_color &&
            imgdata.idata.colors == 3 && imgdata.image != nullptr && sizes.flip == 0 &&
            params.gamm[0] == 1.0 && params.gamm[1] == 1.0 && params.bright == 1.0f &&
            params.no_auto_bright != 0 && std::getenv("SPK_RAW_NO_DIRECT") == nullptr;
        if (!identity) {
            LibRaw::convert_to_rgb_loop(out_cam);
            return;
        }
        const auto start = Clock::now();
        const std::size_t pixels = std::size_t(sizes.width) * sizes.height;
        converted_width = sizes.width;
        converted_height = sizes.height;
        converted.resize(pixels * 3);
        const ushort* src = imgdata.image[0];
        float* dst = converted.data();
        const float* lut = unit16_table();
        const float m00 = out_cam[0][0], m01 = out_cam[0][1], m02 = out_cam[0][2];
        const float m10 = out_cam[1][0], m11 = out_cam[1][1], m12 = out_cam[1][2];
        const float m20 = out_cam[2][0], m21 = out_cam[2][1], m22 = out_cam[2][2];
        run_chunks(pixels, [=](std::size_t begin, std::size_t end) {
            for (std::size_t n = begin; n < end; ++n) {
                const ushort* p = src + n * 4;
                const int r = int(m00 * p[0] + m01 * p[1] + m02 * p[2]);
                const int g = int(m10 * p[0] + m11 * p[1] + m12 * p[2]);
                const int b = int(m20 * p[0] + m21 * p[1] + m22 * p[2]);
                dst[n * 3 + 0] = lut[std::clamp(r, 0, 65535)];
                dst[n * 3 + 1] = lut[std::clamp(g, 0, 65535)];
                dst[n * 3 + 2] = lut[std::clamp(b, 0, 65535)];
            }
        });
        conversion_ms = elapsed_ms(start);
        conversion_finished = true;
    }
};

}  // namespace

bool decode_raw_compatible(const std::filesystem::path& source,
                           DecodedRaw& out, std::string& error) {
    return decode_raw_compatible(source, nullptr, out, error);
}

bool decode_raw_compatible(const std::filesystem::path& source, const std::array<float, 4>* user_mul,
                           DecodedRaw& out, std::string& error,
                           double highlight_reconstruct,
                           bool half_size) {
    error.clear();
    const auto total_start = Clock::now();
    try {
        if (source.empty()) {
            error = "RAW open: source path is empty";
            return false;
        }
        if (!std::isfinite(highlight_reconstruct) || highlight_reconstruct < 0.0 ||
            highlight_reconstruct > 1.0) {
            error = "RAW reconstruct: highlight reconstruction strength must be 0..1";
            return false;
        }
        // LibRaw carries substantial metadata; keep it off the Windows stack.
        std::unique_ptr<LibRaw> raw;
        ReconstructCompatLibRaw* reconstruct = nullptr;
        DirectCompatLibRaw* direct = nullptr;
        if (highlight_reconstruct > 0.0) {
            auto owned = std::make_unique<ReconstructCompatLibRaw>(highlight_reconstruct);
            reconstruct = owned.get();
            raw = std::move(owned);
        } else {
            auto owned = std::make_unique<DirectCompatLibRaw>();
            direct = owned.get();
            raw = std::move(owned);
        }
        configure_compatible(raw->imgdata.params);
        // c1e9921 preview fast path: LibRaw unpacks every 2x2 sensor block as
        // one pixel before demosaic. Only used when the requested preview long
        // edge is <= half the native sensor long edge.
        if (half_size) raw->imgdata.params.half_size = 1;
        if (user_mul) {
            // A caller-chosen white balance (the host's Temperature/Tint):
            // LibRaw's own user multipliers replace the as-shot ones, through
            // the same scale_colors() step.
            for (unsigned c = 0; c < 4; ++c) {
                if (!std::isfinite((*user_mul)[c]) || (*user_mul)[c] <= 0.0f) {
                    error = "RAW process: invalid user white-balance multiplier";
                    return false;
                }
                raw->imgdata.params.user_mul[c] = (*user_mul)[c];
            }
            raw->imgdata.params.use_camera_wb = 0;
        }
        DecodedRaw decoded;
        auto start = Clock::now();
        // filesystem::path::value_type is wchar_t on Windows, selecting
        // LibRaw's Unicode filename overload without an ANSI conversion.
        const int open_status = raw->open_file(source.c_str());
        decoded.timings.open_ms = elapsed_ms(start);
        if (!libraw_ok(open_status, "RAW open", error)) return false;
        /* 三通路线性 DNG（LinearRaw：扫描件、拼接全景、以及 Lightroom 导出的
         * 线性 TIFF-DNG）通常不带 AsShotNeutral——这类图不存在“相机白平衡”
         * 这回事。LibRaw 会留下全零 cam_mul，scale_colors() 随后报
         * BAD_CAMERA_WB 让整条链中断。按等权 1 处理：不改变像素比例，色彩矩阵
         * 照常作用，与扫描仪/拼接软件已经烘进去的平衡一致。 */
        if (!raw->imgdata.idata.filters && raw->imgdata.idata.colors == 3) {
            auto& cam_mul = raw->imgdata.color.cam_mul;
            /* 必须三个通道都有效才算「有 WB」。只写了一半的 DNG（这份 pano 是
             * 0,1,0,0）如果只补缺失通道，等于把 R/B 乘 0，整幅变黑。 */
            const bool has_wb =
                std::isfinite(cam_mul[0]) && cam_mul[0] > 0.00001f &&
                std::isfinite(cam_mul[1]) && cam_mul[1] > 0.00001f &&
                std::isfinite(cam_mul[2]) && cam_mul[2] > 0.00001f;
            if (!has_wb) {
                for (unsigned c = 0; c < 4; ++c) cam_mul[c] = 1.0f;
            }
        }
        if (!supported_compression(*raw, error)) return false;

        start = Clock::now();
        const int unpack_status = raw->unpack();
        decoded.timings.unpack_ms = elapsed_ms(start);
        if (!libraw_ok(unpack_status, "RAW unpack", error)) return false;
        if (raw->error_count() != 0) {
            error = "RAW unpack: decoder reported corrupt data";
            return false;
        }
        if (!capture_source_metadata(*raw, decoded.metadata, error)) return false;
        if (const char* name = raw->unpack_function_name()) decoded.metadata.decoder_name = name;

        start = Clock::now();
        const int process_status = raw->dcraw_process();
        decoded.timings.process_ms = elapsed_ms(start);
        if (!libraw_ok(process_status, "RAW process", error)) return false;
        if (raw->error_count() != 0) {
            error = "RAW process: decoder reported corrupt data";
            return false;
        }
        const auto& color = raw->imgdata.color;
        decoded.metadata.process_warnings = raw->imgdata.process_warnings;
        if (!user_mul && (decoded.metadata.process_warnings & LIBRAW_WARN_BAD_CAMERA_WB)) {
            error = "RAW process: LibRaw rejected camera/as-shot white balance";
            return false;
        }
        std::copy(std::begin(color.pre_mul), std::end(color.pre_mul),
                  decoded.metadata.post_scale_pre_mul.begin());
        for (unsigned c = 0; c < 4; ++c) {
            if (!std::isfinite(color.pre_mul[c]) || color.pre_mul[c] <= 0.0f) {
                error = "RAW process: invalid applied white-balance multiplier";
                return false;
            }
        }
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 4; ++col)
                decoded.metadata.rgb_cam[row * 4 + col] = color.rgb_cam[row][col];
        decoded.metadata.postprocess_black = color.black;
        decoded.metadata.postprocess_maximum = color.maximum;

        // Opt-in float exit (highlight reconstruction). dcraw_make_mem_image()
        // would CLIP the reconstructed values back to 65535, so the conversion
        // result captured inside convert_to_rgb_loop is used instead. The scale
        // is compatible16's: 1.0 is the white point, negatives from the matrix
        // are preserved, values above one are the reconstruction headroom.
        if (reconstruct) {
            if (!reconstruct->conversion_finished) {
                error = reconstruct->conversion_error.empty()
                            ? "RAW reconstruct: float colour conversion did not run"
                            : reconstruct->conversion_error;
                return false;
            }
            decoded.metadata.highlight_reconstruct = highlight_reconstruct;
            decoded.metadata.highlight_reconstruct_applied =
                reconstruct->reconstruct_result.any_clipped;
            decoded.metadata.highlight_clipped_pixels =
                reconstruct->reconstruct_result.clipped_pixels;
            decoded.width = reconstruct->converted_width;
            decoded.height = reconstruct->converted_height;
            decoded.rgb = std::move(reconstruct->converted);
            decoded.timings.convert_ms = reconstruct->conversion_ms;
            decoded.timings.process_ms = std::max(
                0.0, decoded.timings.process_ms - reconstruct->conversion_ms);
            decoded.timings.total_ms = elapsed_ms(total_start);
            out = std::move(decoded);
            return true;
        }

        /* 连续色调 DNG：convert_to_rgb_loop 已经在矩阵那一步直出浮点了
         * （见 DirectCompatLibRaw），后面整幅的 16 bit 位图和逐元素转换都不
         * 再需要。这条分支命中时 image[] 里留的是矩阵之前的值，不能再读。 */
        if (direct && direct->conversion_finished) {
            decoded.width = direct->converted_width;
            decoded.height = direct->converted_height;
            decoded.rgb = std::move(direct->converted);
            decoded.timings.mem_image_ms = 0.0;
            decoded.timings.convert_ms = direct->conversion_ms;
            decoded.timings.total_ms = elapsed_ms(total_start);
            if (const char* t = std::getenv("SPK_TIMING"); t && *t && *t != '0')
                std::fprintf(stderr,
                             "spektralab-host info: raw compat direct matrix+float=%.0fms "
                             "(%ux%u)\n",
                             direct->conversion_ms, decoded.width, decoded.height);
            out = std::move(decoded);
            return true;
        }

        /* dcraw_make_mem_image() 的 16bit 位图只为两件事存在：翻转，以及输出
         * 曲线查表。当曲线是恒等映射（gamm 1/1、bright 1、关闭 auto-bright）
         * 且 sizes.flip == 0 时，它逐元素做的就是 curve[x] → x（curves.cpp 的
         * gamma_curve 在 mode=2、imax=65536 下对 gamm 1/1 精确给出 curve[i]==i），
         * 于是整段 251 MB 中间位图可以省掉，直接从 imgdata.image 并行走一遍
         * 写成 float：省一次分配、一次 251 MB 写、一次 251 MB 读和一次
         * 502 MB 清零。42MP 实测这一段 ~840 ms → ~150 ms。 */
        const auto& sizes = raw->imgdata.sizes;
        const auto& params = raw->imgdata.params;
        /* SPK_RAW_NO_DIRECT=1 强制走 dcraw_make_mem_image()：只用于 A/B 对照
         * 这条快路径的实际收益（现场诊断/回归用，正常不该打开）。 */
        const bool direct_float =
            std::getenv("SPK_RAW_NO_DIRECT") == nullptr &&
            raw->imgdata.idata.colors == 3 && raw->imgdata.image && sizes.flip == 0 &&
            params.gamm[0] == 1.0 && params.gamm[1] == 1.0 && params.bright == 1.0f &&
            params.no_auto_bright != 0;

        start = Clock::now();
        double mem_image_ms = 0.0;
        if (direct_float) {
            const std::size_t pixels = std::size_t(sizes.width) * sizes.height;
            decoded.width = sizes.width;
            decoded.height = sizes.height;
            decoded.rgb.resize(pixels * 3);
            const ushort (*src)[4] = raw->imgdata.image;
            float* dst = decoded.rgb.data();
            const float* lut = unit16_table();
            run_chunks(pixels, [src, dst, lut](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    for (unsigned c = 0; c < 3; ++c) dst[i * 3 + c] = lut[src[i][c]];
                }
            });
        } else {
            // This also performs LibRaw's final orientation and identity gamma
            // lookup. Reading imgdata.image directly would omit those semantics.
            int image_status = LIBRAW_SUCCESS;
            using ImagePtr = std::unique_ptr<libraw_processed_image_t,
                                             decltype(&LibRaw::dcraw_clear_mem)>;
            ImagePtr image(raw->dcraw_make_mem_image(&image_status), &LibRaw::dcraw_clear_mem);
            mem_image_ms = elapsed_ms(start);
            if (!libraw_ok(image_status, "RAW output", error)) return false;
            if (!image || image->type != LIBRAW_IMAGE_BITMAP || image->bits != 16 ||
                image->colors != 3 || image->width == 0 || image->height == 0) {
                error = "RAW output: expected a non-empty 16-bit three-channel bitmap";
                return false;
            }
            const std::uint64_t samples = std::uint64_t(image->width) * image->height * 3;
            if (samples > std::numeric_limits<std::size_t>::max() / sizeof(float) ||
                samples * sizeof(std::uint16_t) != image->data_size) {
                error = "RAW output: inconsistent image byte count or unsupported dimensions";
                return false;
            }
            decoded.width = image->width;
            decoded.height = image->height;
            decoded.rgb.resize(static_cast<std::size_t>(samples));
            const unsigned char* bytes = image->data;
            float* dst = decoded.rgb.data();
            const float* lut = unit16_table();
            run_chunks(static_cast<std::size_t>(samples),
                       [bytes, dst, lut](std::size_t begin, std::size_t end) {
                           for (std::size_t i = begin; i < end; ++i) {
                               std::uint16_t value;
                               // LibRaw returns native-endian 16-bit samples. memcpy avoids
                               // imposing alignment or aliasing assumptions on its byte array.
                               std::memcpy(&value, bytes + i * sizeof(value), sizeof(value));
                               dst[i] = lut[value];
                           }
                       });
        }
        decoded.timings.mem_image_ms = mem_image_ms;
        decoded.timings.convert_ms = elapsed_ms(start);
        decoded.timings.total_ms = elapsed_ms(total_start);
        if (const char* t = std::getenv("SPK_TIMING"); t && *t && *t != '0')
            std::fprintf(stderr,
                         "spektralab-host info: raw compat mem_image=%.0fms "
                         "float=%.0fms (%s, flip=%d colors=%d gamm=%.2f/%.2f bright=%.2f "
                         "no_auto_bright=%d)\n",
                         mem_image_ms, decoded.timings.convert_ms,
                         direct_float ? "direct from imgdata.image"
                                      : "via dcraw_make_mem_image",
                         int(sizes.flip), int(raw->imgdata.idata.colors),
                         params.gamm[0], params.gamm[1], double(params.bright),
                         int(params.no_auto_bright));
        out = std::move(decoded);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("RAW decode: ") + exception.what();
        return false;
    } catch (...) {
        error = "RAW decode: unknown decoder exception";
        return false;
    }
}

// Monochrome sensor bypass. The caller has already decided the file has no
// CFA (factory monochrome bodies AND CFA-removed conversions alike; the latter
// still advertise colors=3 / RGBG, which is exactly why detection is left to
// the user). dcraw_process()/dcraw_make_mem_image() are intentionally skipped:
// they would demosaic, apply WB and run a colour matrix over data that is
// already a complete luminance sample at every pixel.
bool decode_raw_monochrome(const std::filesystem::path& source,
                           DecodedRaw& out, std::string& error) {
    error.clear();
    const auto total_start = Clock::now();
    try {
        if (source.empty()) {
            error = "RAW mono: source path is empty";
            return false;
        }
        auto raw = std::make_unique<LibRaw>(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK);
        auto start = Clock::now();
        const int open_status = raw->open_file(source.c_str());
        const double open_ms = elapsed_ms(start);
        if (!libraw_ok(open_status, "RAW mono open", error)) return false;
        if (!supported_compression(*raw, error)) return false;

        start = Clock::now();
        const int unpack_status = raw->unpack();
        const double unpack_ms = elapsed_ms(start);
        if (!libraw_ok(unpack_status, "RAW mono unpack", error)) return false;
        if (raw->error_count() != 0) {
            error = "RAW mono unpack: decoder reported corrupt data";
            return false;
        }

        const auto& data = raw->imgdata;
        const auto& sizes = data.sizes;
        // rawdata.color is the saved pre-postprocess copy (see
        // capture_source_metadata). No capture_source_metadata() call here: it
        // requires a valid three-channel camera WB, which monochrome bodies do
        // not necessarily provide.
        const auto& color = data.rawdata.color;
        const unsigned short* src = data.rawdata.raw_image;
        if (!src) {
            error = "RAW mono: no unpacked single-channel sensor data "
                    "(raw_image unavailable)";
            return false;
        }
        const std::uint32_t rw = sizes.raw_width, rh = sizes.raw_height;
        const std::uint32_t w = sizes.width, h = sizes.height;
        const std::uint32_t top = sizes.top_margin, left = sizes.left_margin;
        if (w == 0 || h == 0 || rw == 0 || rh == 0 ||
            std::uint64_t(top) + h > rh || std::uint64_t(left) + w > rw) {
            error = "RAW mono: inconsistent sensor dimensions";
            return false;
        }
        const double black = double(color.black) + double(color.cblack[0]);
        double white = double(color.maximum);
        if (white <= black) white = 65535.0;
        // Preserve below-black negatives and above-white highlights: no clamp.
        // The downstream C pipeline works in double and keeps out-of-range
        // linear headroom; cutting it here would violate the wide-gamut rule.
        const double scale = 1.0 / std::max(white - black, 1.0);

        DecodedRaw decoded;
        decoded.width = w;
        decoded.height = h;
        decoded.rgb.resize(std::size_t(w) * h * 3);
        for (std::uint32_t y = 0; y < h; ++y) {
            const unsigned short* row =
                src + (std::size_t(top + y) * rw + left);
            for (std::uint32_t x = 0; x < w; ++x) {
                const float v = static_cast<float>(
                    (double(row[x]) - black) * scale);
                const std::size_t i = (std::size_t(y) * w + x) * 3;
                decoded.rgb[i] = v;
                decoded.rgb[i + 1] = v;
                decoded.rgb[i + 2] = v;
            }
        }
        // LibRaw's dcraw_make_mem_image() would apply sizes.flip; we bypass
        // that stage. Monochrome conversions in the field report flip=0, but
        // record the value so a future rotation can be added without guessing.
        decoded.metadata.raw_flip = sizes.flip;
        decoded.metadata.libraw_version = LibRaw::version();
        decoded.metadata.make.assign(data.idata.make,
            std::find(std::begin(data.idata.make), std::end(data.idata.make), '\0'));
        decoded.metadata.model.assign(data.idata.model,
            std::find(std::begin(data.idata.model), std::end(data.idata.model), '\0'));
        if (const char* name = raw->unpack_function_name())
            decoded.metadata.decoder_name = name;
        decoded.metadata.black = color.black;
        decoded.metadata.white_level = color.maximum;
        decoded.metadata.sizes_before_postprocess = {
            sizes.raw_width, sizes.raw_height, sizes.width, sizes.height,
            sizes.iwidth, sizes.iheight, sizes.top_margin, sizes.left_margin,
            sizes.pixel_aspect};
        decoded.timings.open_ms = open_ms;
        decoded.timings.unpack_ms = unpack_ms;
        decoded.timings.total_ms = elapsed_ms(total_start);
        out = std::move(decoded);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("RAW mono decode: ") + exception.what();
        return false;
    } catch (...) {
        error = "RAW mono decode: unknown decoder exception";
        return false;
    }
}

bool decode_raw_headroom(const std::filesystem::path& source,
                         DecodedRaw& out, std::string& error,
                         double highlight_reconstruct,
                         const std::array<float, 4>* user_mul,
                         bool half_size) {
    error.clear();
    const auto total_start = Clock::now();
    try {
        if (source.empty()) {
            error = "RAW open: source path is empty";
            return false;
        }
        if (!std::isfinite(highlight_reconstruct) || highlight_reconstruct < 0.0 ||
            highlight_reconstruct > 1.0) {
            error = "RAW reconstruct: highlight reconstruction strength must be 0..1";
            return false;
        }
        auto raw = std::make_unique<HeadroomLibRaw>();
        configure_compatible(raw->imgdata.params);
        // c1e9921 preview fast path (headroom is the Windows float_opposed
        // carrier): half_size makes LibRaw collapse each 2x2 sensor block.
        if (half_size) raw->imgdata.params.half_size = 1;
        // LibRaw's Ignore mode prevents WB multipliers above one, but does not
        // reconstruct sensor saturation and still uses uint16 intermediates.
        raw->imgdata.params.highlight = 1;
        raw->highlight_reconstruct = highlight_reconstruct;
        if (user_mul) {
            // Same contract as the compatible16 overload: caller-chosen
            // multipliers replace the as-shot ones and scale_colors()
            // max-normalises them, which is exactly what
            // headroom_exposure_restore() expects.
            for (unsigned c = 0; c < 4; ++c) {
                if (!std::isfinite((*user_mul)[c]) || (*user_mul)[c] <= 0.0f) {
                    error = "RAW process: invalid user white-balance multiplier";
                    return false;
                }
                raw->imgdata.params.user_mul[c] = (*user_mul)[c];
            }
            raw->imgdata.params.use_camera_wb = 0;
        }
        DecodedRaw decoded;
        auto start = Clock::now();
        const int open_status = raw->open_file(source.c_str());
        decoded.timings.open_ms = elapsed_ms(start);
        if (!libraw_ok(open_status, "RAW open", error)) return false;
        /* 三通路线性 DNG（LinearRaw：扫描件、拼接全景、以及 Lightroom 导出的
         * 线性 TIFF-DNG）通常不带 AsShotNeutral——这类图不存在“相机白平衡”
         * 这回事。LibRaw 会留下全零 cam_mul，scale_colors() 随后报
         * BAD_CAMERA_WB 让整条链中断。按等权 1 处理：不改变像素比例，色彩矩阵
         * 照常作用，与扫描仪/拼接软件已经烘进去的平衡一致。 */
        if (!raw->imgdata.idata.filters && raw->imgdata.idata.colors == 3) {
            auto& cam_mul = raw->imgdata.color.cam_mul;
            /* 必须三个通道都有效才算「有 WB」。只写了一半的 DNG（这份 pano 是
             * 0,1,0,0）如果只补缺失通道，等于把 R/B 乘 0，整幅变黑。 */
            const bool has_wb =
                std::isfinite(cam_mul[0]) && cam_mul[0] > 0.00001f &&
                std::isfinite(cam_mul[1]) && cam_mul[1] > 0.00001f &&
                std::isfinite(cam_mul[2]) && cam_mul[2] > 0.00001f;
            if (!has_wb) {
                for (unsigned c = 0; c < 4; ++c) cam_mul[c] = 1.0f;
            }
        }
        if (!supported_compression(*raw, error)) return false;
        /* LinearRaw / non-Bayer sources are rejected by supported_headroom_source()
         * after unpack(), but the shell asks for float_opposed (headroom) first and
         * falls back to compatible16 on the error.  The 176 MP lossy DNG paid a
         * full 14 s unpack twice because of that.  filters/colors are already
         * known from open_file(), so fail fast before touching pixel data. */
        if (raw->imgdata.idata.filters <= 1000 || raw->imgdata.idata.colors != 3) {
            error = "RAW headroom: only conventional three-colour Bayer RAW with unapplied "
                    "as-shot WB and square pixels is supported; use compatible16 for this source";
            return false;
        }

        start = Clock::now();
        const int unpack_status = raw->unpack();
        decoded.timings.unpack_ms = elapsed_ms(start);
        if (!libraw_ok(unpack_status, "RAW unpack", error)) return false;
        if (raw->error_count() != 0) {
            error = "RAW unpack: decoder reported corrupt data";
            return false;
        }
        if (!capture_source_metadata(*raw, decoded.metadata, error) ||
            !supported_headroom_source(*raw, error)) return false;
        if (const char* name = raw->unpack_function_name()) decoded.metadata.decoder_name = name;

        start = Clock::now();
        const int process_status = raw->dcraw_process();
        const double process_and_conversion_ms = elapsed_ms(start);
        decoded.timings.process_ms = std::max(0.0, process_and_conversion_ms - raw->conversion_ms);
        decoded.timings.convert_ms = raw->conversion_ms;
        if (!libraw_ok(process_status, "RAW process", error)) return false;
        if (raw->error_count() != 0) {
            error = "RAW process: decoder reported corrupt data";
            return false;
        }
        decoded.metadata.process_warnings = raw->imgdata.process_warnings;
        if (decoded.metadata.process_warnings & LIBRAW_WARN_BAD_CAMERA_WB) {
            error = "RAW process: LibRaw rejected camera/as-shot white balance";
            return false;
        }
        if (!raw->conversion_finished) {
            error = raw->conversion_error.empty()
                ? "RAW headroom: float colour conversion did not run" : raw->conversion_error;
            return false;
        }
        const auto& color = raw->imgdata.color;
        std::copy(std::begin(color.pre_mul), std::end(color.pre_mul),
                  decoded.metadata.post_scale_pre_mul.begin());
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 4; ++col)
                decoded.metadata.rgb_cam[row * 4 + col] = color.rgb_cam[row][col];
        decoded.metadata.postprocess_black = color.black;
        decoded.metadata.postprocess_maximum = color.maximum;
        decoded.metadata.headroom_enabled = true;
        decoded.metadata.white_balance_exposure_restore = raw->exposure_restore;
        decoded.metadata.camera_to_output = raw->matrix;
        decoded.metadata.highlight_reconstruct = highlight_reconstruct;
        decoded.metadata.highlight_reconstruct_applied = raw->reconstruct_result.any_clipped;
        decoded.metadata.highlight_clipped_pixels = raw->reconstruct_result.clipped_pixels;
        decoded.width = raw->converted_width;
        decoded.height = raw->converted_height;
        decoded.rgb = std::move(raw->converted);
        decoded.timings.total_ms = elapsed_ms(total_start);
        out = std::move(decoded);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("RAW headroom decode: ") + exception.what();
        return false;
    } catch (...) {
        error = "RAW headroom decode: unknown decoder exception";
        return false;
    }
}

}  // namespace spk::io
