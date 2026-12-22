#include "raw_decoder.hpp"
#include "raw_headroom.hpp"

#include <libraw/libraw.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <iterator>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace spk::io {
namespace {

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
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
        conversion_finished = detail::convert_camera_rgb_headroom(
            imgdata.image[0], std::size_t(sizes.width) * sizes.height,
            sizes.width, sizes.height, sizes.flip, matrix, exposure_restore,
            converted, converted_width, converted_height, conversion_error);
        conversion_ms = elapsed_ms(start);
        // dcraw_process may continue its bookkeeping; no clipped uint16 output
        // is subsequently used, and the supported square-pixel Bayer inputs
        // require no post-conversion geometric resampling.
    }
};

}  // namespace

bool decode_raw_compatible(const std::filesystem::path& source,
                           DecodedRaw& out, std::string& error) {
    return decode_raw_compatible(source, nullptr, out, error);
}

bool decode_raw_compatible(const std::filesystem::path& source, const std::array<float, 4>* user_mul,
                           DecodedRaw& out, std::string& error, int xtrans_quality,
                           bool half_size) {
    error.clear();
    const auto total_start = Clock::now();
    try {
        if (source.empty()) {
            error = "RAW open: source path is empty";
            return false;
        }
        // LibRaw carries substantial metadata; keep it off the Windows stack.
        auto raw = std::make_unique<LibRaw>(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK);
        configure_compatible(raw->imgdata.params);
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

        // X-Trans (Fujifilm) demosaic is CPU-bound and single-threaded in
        // LibRaw: 26 MP costs ~11 s at passes=3. For preview requests
        // (xtrans_quality < 3) use the deterministic fast pass count. The
        // check is gated on the sensor layout, so Bayer / headroom / mono and
        // every export (quality==3) keep byte-identical behaviour.
        if (xtrans_quality < 3 &&
            raw->imgdata.idata.filters == LIBRAW_XTRANS) {
            raw->imgdata.params.user_qual = xtrans_quality;
        }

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

        // This also performs LibRaw's final orientation and identity gamma
        // lookup. Reading imgdata.image directly would omit those semantics.
        start = Clock::now();
        int image_status = LIBRAW_SUCCESS;
        using ImagePtr = std::unique_ptr<libraw_processed_image_t,
                                         decltype(&LibRaw::dcraw_clear_mem)>;
        ImagePtr image(raw->dcraw_make_mem_image(&image_status), &LibRaw::dcraw_clear_mem);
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
        for (std::size_t i = 0; i < decoded.rgb.size(); ++i) {
            std::uint16_t value;
            // LibRaw returns native-endian 16-bit samples. memcpy avoids
            // imposing alignment or aliasing assumptions on its byte array.
            std::memcpy(&value, image->data + i * sizeof(value), sizeof(value));
            decoded.rgb[i] = static_cast<float>(static_cast<double>(value) / 65535.0);
        }
        decoded.timings.convert_ms = elapsed_ms(start);
        decoded.timings.total_ms = elapsed_ms(total_start);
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
                         DecodedRaw& out, std::string& error) {
    error.clear();
    const auto total_start = Clock::now();
    try {
        if (source.empty()) {
            error = "RAW open: source path is empty";
            return false;
        }
        auto raw = std::make_unique<HeadroomLibRaw>();
        configure_compatible(raw->imgdata.params);
        // LibRaw's Ignore mode prevents WB multipliers above one, but does not
        // reconstruct sensor saturation and still uses uint16 intermediates.
        raw->imgdata.params.highlight = 1;
        DecodedRaw decoded;
        auto start = Clock::now();
        const int open_status = raw->open_file(source.c_str());
        decoded.timings.open_ms = elapsed_ms(start);
        if (!libraw_ok(open_status, "RAW open", error)) return false;
        if (!supported_compression(*raw, error)) return false;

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

namespace {

using Mat3 = std::array<double, 9>;

Mat3 mul3(const Mat3& a, const Mat3& b) {
    Mat3 c{};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) {
            const double aik = a[r * 3 + k];
            for (int j = 0; j < 3; ++j) c[r * 3 + j] += aik * b[k * 3 + j];
        }
    }
    return c;
}

bool invert3(const Mat3& m, Mat3& inv) {
    const double a = m[0], b = m[1], c = m[2];
    const double d = m[3], e = m[4], f = m[5];
    const double g = m[6], h = m[7], i = m[8];
    const double c00 = e * i - f * h;
    const double c01 = -(d * i - f * g);
    const double c02 = d * h - e * g;
    const double det = a * c00 + b * c01 + c * c02;
    if (!std::isfinite(det) || std::fabs(det) < 1e-12) return false;
    const double inv_det = 1.0 / det;
    inv[0] = c00 * inv_det;
    inv[1] = -(b * i - c * h) * inv_det;
    inv[2] = (b * f - c * e) * inv_det;
    inv[3] = c01 * inv_det;
    inv[4] = (a * i - c * g) * inv_det;
    inv[5] = -(a * f - c * d) * inv_det;
    inv[6] = c02 * inv_det;
    inv[7] = -(a * h - b * g) * inv_det;
    inv[8] = (a * e - b * d) * inv_det;
    return true;
}

}  // namespace

static unsigned resolve_decode_threads() {
    unsigned cap = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    if (const char* env = std::getenv("X3L_DECODE_THREADS")) {
        const int v = std::atoi(env);
        if (v >= 1 && v <= 64) cap = std::min(cap, static_cast<unsigned>(v));
    }
    return std::max(1u, cap);
}

bool decode_raw_float_opposed(const std::filesystem::path& source,
                              const std::array<float, 4>* user_mul,
                              DecodedRaw& out, std::string& error,
                              int xtrans_quality,
                              bool half_size) {
    error.clear();
    const auto total_start = Clock::now();
    try {
        if (source.empty()) {
            error = "RAW open: source path is empty";
            return false;
        }
        auto raw = std::make_unique<LibRaw>(LIBRAW_OPTIONS_NO_DATAERR_CALLBACK);
        DecodedRaw decoded;

        auto start = Clock::now();
        const int open_status = raw->open_file(source.c_str());
        decoded.timings.open_ms = elapsed_ms(start);
        if (!libraw_ok(open_status, "RAW open", error)) return false;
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

        // Check Bayer 16-bit single-channel layout + valid rgb_cam; otherwise
        // fall back transparently to decode_raw_compatible (e.g. X-Trans, sRAW,
        // linear/float DNG, monochrome).
        std::string headroom_why;
        const auto& sizes = raw->imgdata.sizes;
        const auto& color = raw->imgdata.color;
        bool has_rgb_cam = false;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                if (std::isfinite(color.rgb_cam[r][c]) && std::fabs(color.rgb_cam[r][c]) > 1e-6f) {
                    has_rgb_cam = true;
                }
            }
        }
        const bool bayer_ok = supported_headroom_source(*raw, headroom_why) &&
                              raw->imgdata.rawdata.raw_image != nullptr &&
                              sizes.width > 4 && sizes.height > 4 &&
                              raw->imgdata.idata.filters != 0 &&
                              raw->imgdata.idata.filters != 9 &&
                              has_rgb_cam;
        if (!bayer_ok) {
            raw.reset();
            return decode_raw_compatible(source, user_mul, out, error, xtrans_quality, half_size);
        }

        const auto process_start = Clock::now();
        const int w = static_cast<int>(sizes.width);
        const int h = static_cast<int>(sizes.height);
        const int raw_w = static_cast<int>(sizes.raw_width);
        const int top_m = static_cast<int>(sizes.top_margin);
        const int left_m = static_cast<int>(sizes.left_margin);
        const uint16_t* raw_img = raw->imgdata.rawdata.raw_image;

        // 1. Black & white levels per CFA channel
        const float base_black = static_cast<float>(color.black);
        float chan_black[4];
        for (int c = 0; c < 4; ++c) {
            chan_black[c] = base_black + static_cast<float>(color.cblack[c]);
        }
        const unsigned cb_rows = color.cblack[4];
        const unsigned cb_cols = color.cblack[5];
        const bool has_2d_black = (cb_rows > 0 && cb_cols > 0);

        const float fallback_max = (color.maximum > 0) ? static_cast<float>(color.maximum) : 65535.0f;
        float chan_white[4];
        for (int c = 0; c < 4; ++c) {
            const float lm = static_cast<float>(color.linear_max[c]);
            chan_white[c] = (lm > chan_black[c] + 1.0f) ? lm : fallback_max;
        }

        // 2. White balance multipliers (normalize min channel to 1.0)
        float wb[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        if (user_mul != nullptr) {
            bool valid = true;
            for (int c = 0; c < 3; ++c) {
                if (!std::isfinite((*user_mul)[c]) || (*user_mul)[c] <= 0.0f) valid = false;
            }
            if (valid) {
                for (int c = 0; c < 4; ++c) wb[c] = (*user_mul)[c];
            }
        } else {
            for (int c = 0; c < 4; ++c) wb[c] = color.cam_mul[c];
        }
        if (!std::isfinite(wb[3]) || wb[3] <= 0.0f) wb[3] = wb[1];
        if (!std::isfinite(wb[0]) || wb[0] <= 0.0f ||
            !std::isfinite(wb[1]) || wb[1] <= 0.0f ||
            !std::isfinite(wb[2]) || wb[2] <= 0.0f) {
            wb[0] = wb[1] = wb[2] = wb[3] = 1.0f;
        }
        const float min_wb = std::min({wb[0], wb[1], wb[2]});
        const float wb_norm[3] = {wb[0] / min_wb, wb[1] / min_wb, wb[2] / min_wb};

        // Determine 2x2 Bayer pattern parity: pat[y&1][x&1] in {0=R, 1=G, 2=B}
        uint8_t pat3[2][2];
        uint8_t pat4[2][2];
        for (int py = 0; py < 2; ++py) {
            for (int px = 0; px < 2; ++px) {
                const int c4 = raw->COLOR(py, px) & 3;
                pat4[py][px] = static_cast<uint8_t>(c4);
                pat3[py][px] = static_cast<uint8_t>(c4 == 3 ? 1 : c4);
            }
        }

        // 3. Detect actual sensor saturation ceiling per CFA channel (Sony/Canon/Nikon
        //    often saturate 5-10% below color.maximum before dcraw_process() runs),
        //    then normalize to unbounded Float32 Bayer + WB + soft clip mask.
        const size_t npix = static_cast<size_t>(w) * static_cast<size_t>(h);
        uint16_t obs_max[4] = {0, 0, 0, 0};
        for (int y = 0; y < h; ++y) {
            const uint16_t* src_row = raw_img + static_cast<size_t>(y + top_m) * static_cast<size_t>(raw_w) + left_m;
            const int py = y & 1;
            for (int x = 0; x < w; ++x) {
                const int c4 = pat4[py][x & 1];
                const uint16_t v = src_row[x];
                if (v > obs_max[c4]) obs_max[c4] = v;
            }
        }
        size_t at_max_cnt[4] = {0, 0, 0, 0};
        for (int y = 0; y < h; ++y) {
            const uint16_t* src_row = raw_img + static_cast<size_t>(y + top_m) * static_cast<size_t>(raw_w) + left_m;
            const int py = y & 1;
            for (int x = 0; x < w; ++x) {
                const int c4 = pat4[py][x & 1];
                if (obs_max[c4] > 4 && src_row[x] >= obs_max[c4] - 4) ++at_max_cnt[c4];
            }
        }
        for (int c = 0; c < 4; ++c) {
            const float om = static_cast<float>(obs_max[c]);
            if (at_max_cnt[c] >= 16 && om >= 0.78f * chan_white[c] && om < chan_white[c] &&
                om > chan_black[c] + 16.0f) {
                chan_white[c] = om;
            }
        }

        // 4. Camera -> Linear ProPhoto 3x3 matrix (exact inverse of sRGB/ProPhoto D50)
        static constexpr Mat3 kSRGBToXYZD50 = {
            0.4360747, 0.3850649, 0.1430804,
            0.2225045, 0.7168786, 0.0606169,
            0.0139322, 0.0971045, 0.7141733
        };
        static constexpr Mat3 kProPhotoToXYZD50 = {
            0.7976749, 0.1351917, 0.0313534,
            0.2880402, 0.7118741, 0.0000857,
            0.0000000, 0.0000000, 0.8252100
        };
        Mat3 xyz_to_prophoto{};
        if (!invert3(kProPhotoToXYZD50, xyz_to_prophoto)) {
            raw.reset();
            return decode_raw_compatible(source, user_mul, out, error, xtrans_quality, half_size);
        }
        Mat3 rgb_cam_mat{};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                rgb_cam_mat[r * 3 + c] = static_cast<double>(color.rgb_cam[r][c]);
            }
        }
        const Mat3 cam_to_prophoto = mul3(xyz_to_prophoto, mul3(kSRGBToXYZD50, rgb_cam_mat));
        float M[9];
        for (int i = 0; i < 9; ++i) M[i] = static_cast<float>(cam_to_prophoto[i]);

        const float L[3] = {0.985f * wb_norm[0], 0.985f * wb_norm[1], 0.985f * wb_norm[2]};
        const float min_L = std::min({L[0], L[1], L[2]});
        auto smoothstep01 = [](float e0, float e1, float x) -> float {
            const float t = std::clamp((x - e0) / std::max(e1 - e0, 1e-6f), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };

        const int flip = sizes.flip;
        const unsigned hw_threads = resolve_decode_threads();

        // Fast 2x2 Bayer superpixel preview path: skips full-res bayer/clipped buffers
        // and 5x5 demosaic (~4x less memory and much lower CPU/kernel VM overhead).
        if (half_size && w >= 4 && h >= 4) {
            const int hw = w / 2;
            const int hh = h / 2;
            const int out_w = (flip & 4) ? hh : hw;
            const int out_h = (flip & 4) ? hw : hh;
            std::vector<float> rgb(static_cast<size_t>(hw) * static_cast<size_t>(hh) * 3);

            auto half_worker = [&](int hy0, int hy1) {
                for (int hy = hy0; hy < hy1; ++hy) {
                    const int y0 = hy * 2;
                    const uint16_t* row0 = raw_img + static_cast<size_t>(y0 + top_m) * static_cast<size_t>(raw_w) + left_m;
                    const uint16_t* row1 = raw_img + static_cast<size_t>(y0 + 1 + top_m) * static_cast<size_t>(raw_w) + left_m;
                    for (int hx = 0; hx < hw; ++hx) {
                        const int x0 = hx * 2;
                        float ch[3] = {0.0f, 0.0f, 0.0f};
                        int g_cnt = 0;
                        bool any_clip = false;
                        const uint16_t* rows[2] = {row0, row1};
                        for (int dy = 0; dy < 2; ++dy) {
                            for (int dx = 0; dx < 2; ++dx) {
                                const int c4 = pat4[dy][dx];
                                const int c3 = pat3[dy][dx];
                                float blk = chan_black[c4];
                                if (has_2d_black) {
                                    blk += static_cast<float>(color.cblack[6 +
                                        (static_cast<unsigned>(y0 + dy) % cb_rows) * cb_cols +
                                        (static_cast<unsigned>(x0 + dx) % cb_cols)]);
                                }
                                const float denom = std::max(chan_white[c4] - blk, 1.0f);
                                const float norm = (static_cast<float>(rows[dy][x0 + dx]) - blk) / denom;
                                if (norm >= 0.88f) any_clip = true;
                                const float val = norm * wb_norm[c3];
                                if (c3 == 1) { ch[1] += val; ++g_cnt; }
                                else         { ch[c3] = val; }
                            }
                        }
                        if (g_cnt > 1) ch[1] *= (1.0f / static_cast<float>(g_cnt));

                        const float max_ch = std::max({ch[0], ch[1], ch[2]});
                        if (any_clip || max_ch > 0.94f * min_L) {
                            const float over_t = smoothstep01(0.94f * min_L, 1.16f * min_L, max_ch);
                            if (over_t > 0.0f) {
                                const float rb_mid = 0.5f * (ch[0] + ch[2]);
                                if (rb_mid > ch[1]) {
                                    ch[1] = ch[1] + (0.82f * over_t) * (rb_mid - ch[1]);
                                }
                                const float desat_t = smoothstep01(1.15f * min_L, 2.15f * min_L, max_ch);
                                if (desat_t > 0.0f) {
                                    const float luma = 0.40f * ch[0] + 0.45f * ch[1] + 0.15f * ch[2];
                                    const float y_hi = 0.55f * std::max({ch[0], ch[1], ch[2]}) + 0.45f * luma;
                                    for (int c = 0; c < 3; ++c) {
                                        ch[c] = ch[c] + desat_t * (y_hi - ch[c]);
                                    }
                                }
                            }
                        }

                        const float R = ch[0], G = ch[1], B = ch[2];
                        const float pr = M[0] * R + M[1] * G + M[2] * B;
                        const float pg = M[3] * R + M[4] * G + M[5] * B;
                        const float pb = M[6] * R + M[7] * G + M[8] * B;

                        const int sy = (flip & 2) ? (hh - 1 - hy) : hy;
                        const int sx = (flip & 1) ? (hw - 1 - hx) : hx;
                        const int dr = (flip & 4) ? sx : sy;
                        const int dc = (flip & 4) ? sy : sx;
                        const size_t dst = (static_cast<size_t>(dr) * static_cast<size_t>(out_w) +
                                            static_cast<size_t>(dc)) * 3;
                        rgb[dst]     = pr;
                        rgb[dst + 1] = pg;
                        rgb[dst + 2] = pb;
                    }
                }
            };

            if (hw_threads <= 1 || hh < 64) {
                half_worker(0, hh);
            } else {
                std::vector<std::thread> threads;
                threads.reserve(hw_threads);
                const int chunk = (hh + static_cast<int>(hw_threads) - 1) / static_cast<int>(hw_threads);
                for (unsigned t = 0; t < hw_threads; ++t) {
                    const int hy0 = static_cast<int>(t) * chunk;
                    const int hy1 = std::min(hh, hy0 + chunk);
                    if (hy0 < hy1) threads.emplace_back(half_worker, hy0, hy1);
                }
                for (auto& th : threads) th.join();
            }

            decoded.timings.process_ms = elapsed_ms(process_start);
            std::copy(std::begin(wb_norm), std::end(wb_norm), decoded.metadata.post_scale_pre_mul.begin());
            decoded.metadata.post_scale_pre_mul[3] = wb_norm[1];
            for (unsigned row = 0; row < 3; ++row)
                for (unsigned col = 0; col < 4; ++col)
                    decoded.metadata.rgb_cam[row * 4 + col] = color.rgb_cam[row][col];
            decoded.metadata.postprocess_black = color.black;
            decoded.metadata.postprocess_maximum = color.maximum;
            decoded.metadata.headroom_enabled = true;
            decoded.metadata.white_balance_exposure_restore = 1.0f;
            for (int i = 0; i < 9; ++i) decoded.metadata.camera_to_output[i] = M[i];
            decoded.width = static_cast<uint32_t>(out_w);
            decoded.height = static_cast<uint32_t>(out_h);
            decoded.rgb = std::move(rgb);
            decoded.timings.total_ms = elapsed_ms(total_start);
            out = std::move(decoded);
            return true;
        }

        std::vector<float> bayer(npix);
        std::vector<uint8_t> clipped(npix, 0);
        size_t clipped_count = 0;

        for (int y = 0; y < h; ++y) {
            const uint16_t* src_row = raw_img + static_cast<size_t>(y + top_m) * static_cast<size_t>(raw_w) + left_m;
            const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(w);
            const int py = y & 1;
            for (int x = 0; x < w; ++x) {
                const int px = x & 1;
                const int c4 = pat4[py][px];
                const int c3 = pat3[py][px];
                float blk = chan_black[c4];
                if (has_2d_black) {
                    blk += static_cast<float>(color.cblack[6 + (static_cast<unsigned>(y) % cb_rows) * cb_cols +
                                                           (static_cast<unsigned>(x) % cb_cols)]);
                }
                const float denom = std::max(chan_white[c4] - blk, 1.0f);
                const float norm = (static_cast<float>(src_row[x]) - blk) / denom;
                bayer[row_off + static_cast<size_t>(x)] = norm * wb_norm[c3];
                // Mark soft clip margin (>= 0.88) so demosaic avoids negative-tap ringing near sun edges
                if (norm >= 0.88f) {
                    clipped[row_off + static_cast<size_t>(x)] = 1;
                    ++clipped_count;
                }
            }
        }

        // 5. Unbounded Float32 Demosaic (Malvar 5x5 on unclipped, positive-tap Bilinear near
        //    clipped edges to eliminate ringing) + Anti-Magenta Highlight Reconstruction &
        //    Smooth Neutral Convergence (no negative chrom injection, handles 1px specular
        //    glints where bilinear G is pulled down by dark neighbors) + Matrix + EXIF Flip.
        auto sample = [&](int y, int x) -> float {
            const int cy = std::clamp(y, 0, h - 1);
            const int cx = std::clamp(x, 0, w - 1);
            return bayer[static_cast<size_t>(cy) * static_cast<size_t>(w) + static_cast<size_t>(cx)];
        };

        const int out_w = (flip & 4) ? h : w;
        const int out_h = (flip & 4) ? w : h;
        std::vector<float> rgb(npix * 3);
        auto worker = [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int py = y & 1;
                const int ym1 = std::max(0, y - 1);
                const int yp1 = std::min(h - 1, y + 1);
                const uint8_t* cm1 = clipped.data() + static_cast<size_t>(ym1) * static_cast<size_t>(w);
                const uint8_t* c0  = clipped.data() + static_cast<size_t>(y)   * static_cast<size_t>(w);
                const uint8_t* cp1 = clipped.data() + static_cast<size_t>(yp1) * static_cast<size_t>(w);

                for (int x = 0; x < w; ++x) {
                    const int px = x & 1;
                    const int c3 = pat3[py][px];
                    const int xm1 = std::max(0, x - 1);
                    const int xp1 = std::min(w - 1, x + 1);

                    const bool near_clip = (clipped_count > 0) &&
                        (cm1[xm1] | cm1[x] | cm1[xp1] |
                         c0[xm1]  | c0[x]  | c0[xp1]  |
                         cp1[xm1] | cp1[x] | cp1[xp1]) != 0;

                    const float C  = sample(y, x);
                    const float N  = sample(y - 1, x);
                    const float S  = sample(y + 1, x);
                    const float W  = sample(y, x - 1);
                    const float E  = sample(y, x + 1);
                    const float NW = sample(y - 1, x - 1);
                    const float NE = sample(y - 1, x + 1);
                    const float SW = sample(y + 1, x - 1);
                    const float SE = sample(y + 1, x + 1);

                    float ch[3];
                    if (near_clip) {
                        // Positive-tap bilinear demosaic near clipped pixels: zero Gibbs ringing
                        if (c3 == 0) {
                            ch[0] = C;
                            ch[1] = 0.25f * (N + S + W + E);
                            ch[2] = 0.25f * (NW + NE + SW + SE);
                        } else if (c3 == 2) {
                            ch[2] = C;
                            ch[1] = 0.25f * (N + S + W + E);
                            ch[0] = 0.25f * (NW + NE + SW + SE);
                        } else {
                            ch[1] = C;
                            const float H = 0.5f * (W + E);
                            const float V = 0.5f * (N + S);
                            if (pat3[py][px ^ 1] == 0) { ch[0] = H; ch[2] = V; }
                            else                       { ch[0] = V; ch[2] = H; }
                        }
                    } else {
                        const float N2 = sample(y - 2, x);
                        const float S2 = sample(y + 2, x);
                        const float W2 = sample(y, x - 2);
                        const float E2 = sample(y, x + 2);
                        if (c3 == 0) {
                            ch[0] = C;
                            ch[1] = (4.0f * C + 2.0f * (N + S + E + W) - (N2 + S2 + E2 + W2)) * 0.125f;
                            ch[2] = (6.0f * C + 2.0f * (NW + NE + SW + SE) - 1.5f * (N2 + S2 + E2 + W2)) * 0.125f;
                        } else if (c3 == 2) {
                            ch[2] = C;
                            ch[1] = (4.0f * C + 2.0f * (N + S + E + W) - (N2 + S2 + E2 + W2)) * 0.125f;
                            ch[0] = (6.0f * C + 2.0f * (NW + NE + SW + SE) - 1.5f * (N2 + S2 + E2 + W2)) * 0.125f;
                        } else {
                            ch[1] = C;
                            const float H = (5.0f * C + 4.0f * (W + E) - (NW + NE + SW + SE + W2 + E2) +
                                             0.5f * (N2 + S2)) * 0.125f;
                            const float V = (5.0f * C + 4.0f * (N + S) - (NW + NE + SW + SE + N2 + S2) +
                                             0.5f * (W2 + E2)) * 0.125f;
                            if (pat3[py][px ^ 1] == 0) { ch[0] = H; ch[2] = V; }
                            else                       { ch[0] = V; ch[2] = H; }
                        }
                    }

                    // Color-safe highlight reconstruction & gentle neutral convergence:
                    // Avoid over-correcting warm sunset halos into bluish/cyan tones:
                    // 1) Gently lift Green (82% toward 0.5*(R+B)) above 0.94*min_L so harsh
                    //    purple-red glints are tamed while warm sunset edges keep a natural
                    //    slight pinkish glow.
                    // 2) Delay desaturation to 1.15..2.15*min_L (only deep blowouts) so
                    //    low Blue in warm sunset light is not prematurely boosted.
                    const float max_ch = std::max({ch[0], ch[1], ch[2]});
                    if (near_clip || max_ch > 0.94f * min_L) {
                        const float over_t = smoothstep01(0.94f * min_L, 1.16f * min_L, max_ch);
                        if (over_t > 0.0f) {
                            const float rb_mid = 0.5f * (ch[0] + ch[2]);
                            if (rb_mid > ch[1]) {
                                ch[1] = ch[1] + (0.82f * over_t) * (rb_mid - ch[1]);
                            }
                            const float desat_t = smoothstep01(1.15f * min_L, 2.15f * min_L, max_ch);
                            if (desat_t > 0.0f) {
                                const float luma = 0.40f * ch[0] + 0.45f * ch[1] + 0.15f * ch[2];
                                const float y_hi = 0.55f * std::max({ch[0], ch[1], ch[2]}) + 0.45f * luma;
                                for (int c = 0; c < 3; ++c) {
                                    ch[c] = ch[c] + desat_t * (y_hi - ch[c]);
                                }
                            }
                        }
                    }

                    const float R = ch[0], G = ch[1], B = ch[2];

                    // Unbounded Camera -> Linear ProPhoto (no clamp)
                    const float pr = M[0] * R + M[1] * G + M[2] * B;
                    const float pg = M[3] * R + M[4] * G + M[5] * B;
                    const float pb = M[6] * R + M[7] * G + M[8] * B;

                    // Apply EXIF flip on write
                    int sy = (flip & 2) ? (h - 1 - y) : y;
                    int sx = (flip & 1) ? (w - 1 - x) : x;
                    const int dr = (flip & 4) ? sx : sy;
                    const int dc = (flip & 4) ? sy : sx;
                    const size_t dst = (static_cast<size_t>(dr) * static_cast<size_t>(out_w) +
                                        static_cast<size_t>(dc)) * 3;
                    rgb[dst]     = pr;
                    rgb[dst + 1] = pg;
                    rgb[dst + 2] = pb;
                }
            }
        };

        if (hw_threads <= 1 || h < 64) {
            worker(0, h);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(hw_threads);
            const int chunk = (h + static_cast<int>(hw_threads) - 1) / static_cast<int>(hw_threads);
            for (unsigned t = 0; t < hw_threads; ++t) {
                const int y0 = static_cast<int>(t) * chunk;
                const int y1 = std::min(h, y0 + chunk);
                if (y0 < y1) threads.emplace_back(worker, y0, y1);
            }
            for (auto& th : threads) th.join();
        }

        decoded.timings.process_ms = elapsed_ms(process_start);
        std::copy(std::begin(wb_norm), std::end(wb_norm), decoded.metadata.post_scale_pre_mul.begin());
        decoded.metadata.post_scale_pre_mul[3] = wb_norm[1];
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 4; ++col)
                decoded.metadata.rgb_cam[row * 4 + col] = color.rgb_cam[row][col];
        decoded.metadata.postprocess_black = color.black;
        decoded.metadata.postprocess_maximum = color.maximum;
        decoded.metadata.headroom_enabled = true;
        decoded.metadata.white_balance_exposure_restore = 1.0f;
        for (int i = 0; i < 9; ++i) decoded.metadata.camera_to_output[i] = M[i];
        decoded.width = static_cast<uint32_t>(out_w);
        decoded.height = static_cast<uint32_t>(out_h);
        decoded.rgb = std::move(rgb);
        decoded.timings.total_ms = elapsed_ms(total_start);
        out = std::move(decoded);
        return true;
    } catch (const std::exception& exception) {
        error = std::string("RAW float_opposed decode: ") + exception.what();
        return false;
    } catch (...) {
        error = "RAW float_opposed decode: unknown decoder exception";
        return false;
    }
}

}  // namespace spk::io
