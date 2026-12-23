# Pinned standalone LibRaw build; no download or Python at configure/runtime.
#
# 2026-11-16: 依赖源从上游 LibRaw 换成产品自有 fork（github.com/elic6699/LibRaw），
# 钉在 commit cf02d66e（= 上游 0.22.3 tag 的树，tree e1ff88e6）。fork 的意义是后续
# X3Lumina 需要的 LibRaw 侧改动直接提交在 fork 上，不再只靠 engine/patches 覆盖；
# 但覆盖机制暂时保留（见下），因为 OpenMP 那两处 pragma 还没进 fork。
set(SPEKTRALAB_LIBRAW_SOURCE "${SPEKTRALAB_DEPS_DIR}/LibRaw-2dba476" CACHE PATH "LibRaw source from the elic6699/LibRaw fork (0.22.3 base)")
if(NOT EXISTS "${SPEKTRALAB_LIBRAW_SOURCE}/libraw/libraw.h")
    message(FATAL_ERROR "Native RAW requires the pinned LibRaw (fork elic6699/LibRaw @ 0.22.3); run engine/setup-libraw.ps1 (Windows) or engine/setup-libraw.sh (POSIX) and set SPEKTRALAB_LIBRAW_SOURCE")
endif()

# 2026-11-14: LibRaw 的两个逐像素大循环（scale_colors_loop / convert_to_rgb_loop）
# 在原版是单线程，42MP 全幅各扫 1.27 亿像素 × 4 通道。开 /openmp 只对 AHD 去马赛克
# 生效（那部分在 demosaic/*.cpp），这两个 loop 需要显式加 pragma。改动以整文件
# 覆盖的方式保存在 engine/patches/ 下：configure 时若发现依赖树里的文件没打过标记，
# 就自动覆盖一次，这样重新解压 LibRaw 之后也不会静默退化回单线程。
#
# 补丁文件不带版本号：它在 0.22.0 / 0.22.2 / 0.22.3 之间逐字节一致（只多了那两个
# pragma），所以换版本不需要重做。⚠️ 一旦 fork 自己改了这些文件，覆盖会把它盖掉
# —— 到那时先把 fork 的改动摘出来，再决定留哪边。
#
# 2026-12-03: 以前只在「目标文件里没有 (X3Lumina) 标记」时才复制，结果改完补丁文件
# 之后必须手动 cp 才生效（已经踩过一次，改了补丁却跑的是旧代码）。改成每次
# configure 比对内容、不同就覆盖：幂等，且补丁文件的改动立刻进构建。
# 新增补丁：把文件名和它相对 LibRaw 根的路径按顺序追加到下面两个列表即可。
set(_spk_patch_names
    LibRaw-postprocessing_utils
    LibRaw-subtract_black
    LibRaw-raw2image)
set(_spk_patch_targets
    src/postprocessing/postprocessing_utils.cpp
    src/preprocessing/subtract_black.cpp
    src/preprocessing/raw2image.cpp)
list(LENGTH _spk_patch_names _spk_patch_count)
math(EXPR _spk_patch_last "${_spk_patch_count} - 1")
foreach(_spk_i RANGE ${_spk_patch_last})
    list(GET _spk_patch_names ${_spk_i} _spk_name)
    list(GET _spk_patch_targets ${_spk_i} _spk_target)
    set(_spk_patch_src "${CMAKE_CURRENT_LIST_DIR}/../patches/${_spk_name}.cpp")
    set(_spk_patch_dst "${SPEKTRALAB_LIBRAW_SOURCE}/${_spk_target}")
    if(NOT EXISTS "${_spk_patch_src}")
        message(FATAL_ERROR "LibRaw patch missing: ${_spk_patch_src}")
    endif()
    if(NOT EXISTS "${_spk_patch_dst}")
        message(FATAL_ERROR "LibRaw source missing: ${_spk_patch_dst}")
    endif()
    # 标记检查：补丁文件里必须留着 (X3Lumina)，否则说明它被整体回退成了上游版本，
    # 直接覆盖会把我们的改动悄悄抹掉。
    file(READ "${_spk_patch_src}" _spk_patch_head LIMIT 8192)
    string(FIND "${_spk_patch_head}" "(X3Lumina)" _spk_patch_marker)
    if(_spk_patch_marker EQUAL -1)
        message(FATAL_ERROR
            "${_spk_name}.cpp lost its (X3Lumina) marker; refusing to overwrite ${_spk_target}")
    endif()
    file(READ "${_spk_patch_src}" _spk_patch_text)
    file(READ "${_spk_patch_dst}" _spk_target_text)
    if(NOT _spk_patch_text STREQUAL _spk_target_text)
        file(WRITE "${_spk_patch_dst}" "${_spk_patch_text}")
        message(STATUS "LibRaw: overlay ${_spk_target} <- patches/${_spk_name}.cpp")
    endif()
    unset(_spk_patch_head)
    unset(_spk_patch_text)
    unset(_spk_target_text)
endforeach()
unset(_spk_patch_names)
unset(_spk_patch_targets)
file(STRINGS "${SPEKTRALAB_LIBRAW_SOURCE}/libraw/libraw_version.h" libraw_version REGEX "^#define LIBRAW_(MAJOR|MINOR|PATCH)_VERSION")
list(FIND libraw_version "#define LIBRAW_MAJOR_VERSION 0" libraw_major)
list(FIND libraw_version "#define LIBRAW_MINOR_VERSION 23" libraw_minor_23)
list(FIND libraw_version "#define LIBRAW_MINOR_VERSION 22" libraw_minor_22)
if(libraw_major EQUAL -1 OR (libraw_minor_23 EQUAL -1 AND libraw_minor_22 EQUAL -1))
    message(FATAL_ERROR "This RAW integration is validated with LibRaw 0.22.x / 0.23.0-Snapshot202611 (fork elic6699/LibRaw) only")
endif()
file(GLOB_RECURSE libraw_sources CONFIGURE_DEPENDS "${SPEKTRALAB_LIBRAW_SOURCE}/src/*.cpp")
# *_ph.cpp are replacement placeholders for LibRaw's no-postprocessing build,
# not extra implementations. Including them beside the real processing units
# makes small metadata-only consumers fail with duplicate symbols.
list(FILTER libraw_sources EXCLUDE REGEX "/[^/]*_ph\\.cpp$")

# ── JPEG XL 原始 DNG（DNG 1.7，Compression = 52546）──────────────────────────
# LibRaw 把这个压缩码派给 jxl_dng_load_raw_placeholder()，函数体只有一句 throw；
# 真正的解码绑在 Adobe DNG SDK 上（需 USE_DNGSDK + qDNGSupportJXL），本项目不构建
# DNG SDK。这里改用 libjxl 自己解每块 TIFF tile 的 codestream，实现见
# engine/third_party/libraw_jxl/spk_libraw_jxl_load_raw.inc。
#
# 为了不动 deps 下的 LibRaw 源码（setup-libraw.ps1 的 SHA256 校验必须继续通过），
# 把 dng.cpp 复制到构建目录，只在副本里把 placeholder 的整个定义换成那一行
# #include，再把原文件从源列表里剔除。
set(SPEKTRALAB_JXL_ROOT "${SPEKTRALAB_DEPS_DIR}/libjxl-install" CACHE PATH
    "libjxl 0.11.1 prefix staged by engine/setup-libjxl.ps1 (include/jxl + lib/*.lib)")
if(NOT EXISTS "${SPEKTRALAB_JXL_ROOT}/include/jxl/decode.h")
    message(FATAL_ERROR
        "DNG JPEG XL support needs libjxl 0.11.1 in ${SPEKTRALAB_JXL_ROOT}.\n"
        "Run engine/setup-libjxl.ps1 (Windows) or engine/setup-libjxl.sh (POSIX).")
endif()

set(_spk_dng "${SPEKTRALAB_LIBRAW_SOURCE}/src/decoders/dng.cpp")
set(_spk_placeholder [=[void LibRaw::jxl_dng_load_raw_placeholder()
{
  // placeholder only, real decoding implemented in DNG SDK
  throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
}]=])
file(READ "${_spk_dng}" _spk_dng_text)
string(FIND "${_spk_dng_text}" "${_spk_placeholder}" _spk_placeholder_at)
if(_spk_placeholder_at EQUAL -1)
    message(FATAL_ERROR
        "LibRaw ${SPEKTRALAB_LIBRAW_SOURCE}: jxl_dng_load_raw_placeholder() no longer\n"
        "matches the expected stub, so the JPEG XL patch cannot be applied. Re-check\n"
        "engine/third_party/libraw_jxl/spk_libraw_jxl_load_raw.inc before bumping LibRaw.")
endif()
string(REPLACE "${_spk_placeholder}"
    "#include \"spk_libraw_jxl_load_raw.inc\"" _spk_dng_text "${_spk_dng_text}")
# 副本落在构建目录，原来的相对 include 会指错地方；spk_libraw 已经带了 LibRaw
# 根目录做 include 路径，改成自根目录起算即可。
string(REPLACE "#include \"../../internal/dcraw_defs.h\""
    "#include \"internal/dcraw_defs.h\"" _spk_dng_text "${_spk_dng_text}")
# Lossless JPEG DNG（Compression = 7，含 16-bit LinearRaw 扫描件）：LibRaw 原生
# lossless_dng_load_raw() 单线程逐 tile 解码，7728 个 tile 的 176 MP 文件要 ~14 s。
# 同样只在构建副本里把整个函数体换成并行实现（见 spk_libraw_lossless_dng_load_raw.inc）。
set(_spk_lossless_start [=[void LibRaw::lossless_dng_load_raw()
{
  unsigned trow = 0, tcol = 0, jwide, jrow, jcol, row, col, i, j;]=])
set(_spk_lossless_end [=[    ljpeg_end(&jh);
  }
  shot_select = ss;
}]=])
string(FIND "${_spk_dng_text}" "${_spk_lossless_start}" _spk_lossless_at)
string(FIND "${_spk_dng_text}" "${_spk_lossless_end}" _spk_lossless_end_at)
if(_spk_lossless_at EQUAL -1 OR _spk_lossless_end_at EQUAL -1 OR NOT _spk_lossless_end_at GREATER _spk_lossless_at)
    message(FATAL_ERROR
        "LibRaw ${SPEKTRALAB_LIBRAW_SOURCE}: lossless_dng_load_raw() no longer matches\n"
        "the expected source block, so the parallel lossless DNG patch cannot be applied.\n"
        "Re-check engine/third_party/libraw_jxl/spk_libraw_lossless_dng_load_raw.inc.")
endif()
string(LENGTH "${_spk_lossless_start}" _spk_lossless_start_len)
string(LENGTH "${_spk_lossless_end}" _spk_lossless_end_len)
math(EXPR _spk_lossless_replace_end "${_spk_lossless_end_at} + ${_spk_lossless_end_len}")
string(SUBSTRING "${_spk_dng_text}" 0 ${_spk_lossless_at} _spk_lossless_prefix)
string(SUBSTRING "${_spk_dng_text}" ${_spk_lossless_replace_end} -1 _spk_lossless_suffix)
set(_spk_dng_text
    "${_spk_lossless_prefix}#include \"spk_libraw_lossless_dng_load_raw.inc\"${_spk_lossless_suffix}")
set(_spk_dng_patched "${CMAKE_CURRENT_BINARY_DIR}/generated/libraw/dng.cpp")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/libraw")
file(WRITE "${_spk_dng_patched}" "${_spk_dng_text}")
list(REMOVE_ITEM libraw_sources "${_spk_dng}")
list(APPEND libraw_sources "${_spk_dng_patched}")

foreach(_spk_jxl_lib jxl jxl_threads jxl_cms hwy brotlidec brotlicommon)
    find_library(SPEKTRALAB_JXL_LIB_${_spk_jxl_lib} NAMES ${_spk_jxl_lib}
        PATHS "${SPEKTRALAB_JXL_ROOT}/lib" NO_DEFAULT_PATH)
    if(NOT SPEKTRALAB_JXL_LIB_${_spk_jxl_lib})
        message(FATAL_ERROR "libjxl install tree is incomplete: ${_spk_jxl_lib}.lib not found under ${SPEKTRALAB_JXL_ROOT}/lib")
    endif()
endforeach()

add_library(spk_libraw STATIC ${libraw_sources})
target_include_directories(spk_libraw PUBLIC "${SPEKTRALAB_LIBRAW_SOURCE}")
target_include_directories(spk_libraw PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libraw_jxl"
    "${SPEKTRALAB_JXL_ROOT}/include")
# jxl_export.h 会把 JXL_EXPORT 展开成 __declspec(dllimport)，除非显式声明静态库；
# 少了它 JxlDecoder* 会变成 __imp_ 符号，静态 jxl.lib 满足不了。
target_compile_definitions(spk_libraw PRIVATE JXL_STATIC_DEFINE)
# 静态 libjxl：JPEG XL 解码器、线程池、skcms 色彩管理，以及它自带的两项依赖
# （highway 的 SIMD kernel、brotli）。
target_link_libraries(spk_libraw PRIVATE
    "${SPEKTRALAB_JXL_LIB_jxl}"
    "${SPEKTRALAB_JXL_LIB_jxl_threads}"
    "${SPEKTRALAB_JXL_LIB_jxl_cms}"
    "${SPEKTRALAB_JXL_LIB_hwy}"
    "${SPEKTRALAB_JXL_LIB_brotlidec}"
    "${SPEKTRALAB_JXL_LIB_brotlicommon}")
target_compile_definitions(spk_libraw PUBLIC LIBRAW_NODLL PRIVATE LIBRAW_NOTHREADS)
target_compile_features(spk_libraw PUBLIC cxx_std_11)
set_target_properties(spk_libraw PROPERTIES POSITION_INDEPENDENT_CODE ON)

# 2026-11-14: AHD / X-Trans 去马赛克是通用 RAW 链里最贵的一段。LibRaw 自带
# tile 级 OpenMP（src/demosaic/ahd_demosaic.cpp、xtrans_demosaic.cpp 的
# `#pragma omp parallel for schedule(dynamic)`，还有 raw2image / postprocessing_aux），
# 但只有编译器开了 /openmp 才会定义 _OPENMP，libraw_types.h 依赖它自动
# define LIBRAW_USE_OPENMP；不开就整段退化成单线程（之前一直是单线程）。
# 全幅 7968x5320 AHD 单线程约 8.6 s，这里是主要瓶颈。
find_package(OpenMP QUIET COMPONENTS CXX)
if(OpenMP_CXX_FOUND)
    target_compile_options(spk_libraw PRIVATE ${OpenMP_CXX_FLAGS})
    target_link_libraries(spk_libraw PUBLIC OpenMP::OpenMP_CXX)
    message(STATUS "LibRaw: OpenMP demosaic enabled (${OpenMP_CXX_FLAGS})")
else()
    message(STATUS "LibRaw: OpenMP not found, demosaic stays single-threaded")
endif()
if(WIN32)
    target_link_libraries(spk_libraw PUBLIC ws2_32)
else()
    target_link_libraries(spk_libraw PUBLIC m)
endif()
# LibRaw's own sources are not ours to warn about.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(spk_libraw PRIVATE -w)
endif()
# Select the LGPL-2.1 option offered by the LibRaw dual license.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/third-party/LibRaw")
foreach(notice LICENSE.LGPL COPYRIGHT)
    configure_file("${SPEKTRALAB_LIBRAW_SOURCE}/${notice}" "third-party/LibRaw/${notice}" COPYONLY)
endforeach()
