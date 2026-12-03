/* spk_libraw_jxl_load_raw.inc — LibRaw 的 JPEG XL DNG 解码实现
 *
 * 背景：DNG 1.7 增加了 Compression = 52546（JPEG XL）的原始 IFD。LibRaw 0.22.2
 * 在 identify.cpp 里为这个压缩码挂的是 jxl_dng_load_raw_placeholder()，函数体
 * 只有一句 throw——真正的解码在 Adobe DNG SDK 里（dngsdk_glue.cpp，需要
 * USE_DNGSDK + qDNGSupportJXL）。本项目不构建 DNG SDK，所以这里用 libjxl
 * 自己把每个 TIFF tile 的 JXL codestream 解出来。
 *
 * 接入方式：engine/cmake/LibRaw.cmake 把 LibRaw 的 dng.cpp 复制到构建目录，
 * 把上面那个 placeholder 的整个定义体换成一行 #include "本文件"，再把原
 * dng.cpp 从源文件列表里剔除。deps 下的 LibRaw 源码保持原样（setup 脚本的
 * SHA256 校验照常通过），升级 LibRaw 时只需确认三处文本仍然匹配。
 *
 * 覆盖范围：LinearRaw + SamplesPerPixel=3 + 16 bit，无 margin——也就是
 * Lightroom「JPEG XL 无损」导出的拼接 DNG 这一种。其它组合沿用 LibRaw 的
 * UNSUPPORTED_FORMAT，而不是给出错误像素。
 *
 * 并行策略（2026-12-03）：tile 之间彼此独立，且每块只写 image 里互不重叠的
 * 矩形。因此分两段：先在调用线程把全部 tile 的压缩字节读进一块共享只读
 * buffer（ifp 不是线程安全的，集中读只做一遍 I/O），再起线程池并行解码 +
 * 写回。260 块 × 单线程约 15 ms，8 核可压到 0.5 s 量级。
 *
 * 为什么用 std::thread 而不是 OpenMP：OpenMP 并行区里抛异常在 MSVC 上直接
 * std::terminate。解坏 tile 必须能优雅失败（返回 -2 让上层报「解码失败」而
 * 不是崩进程），所以这里自己收集失败码，join 之后再抛。
 */

#include <jxl/decode.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace
{

/* 一块 tile 在共享 blob 里的位置（用偏移而不是裸指针：blob 后续还可能增长，
 * 指针会被 realloc 弄失效），以及它在整幅图里的左上角。 */
struct SpkJxlTile
{
  size_t blob_off;
  size_t blob_len;
  unsigned trow;
  unsigned tcol;
};

/* 解码结果用枚举回传，不用异常：异常要在线程间传递，代价和复杂度都不划算。 */
enum SpkJxlStatus
{
  SPK_JXL_OK = 0,
  SPK_JXL_ALLOC,
  SPK_JXL_CORRUPT,
  SPK_JXL_UNSUPPORTED,
  SPK_JXL_DECODE
};

/* 解一块 tile 到 out（RGB 交织、16 bit、行优先）。
 * fresh=true 表示 dec 是刚创建的，否则先 JxlDecoderReset 复用——保留内部的
 * 内存 arena，省掉每块 tile 一次的分配/释放。 */
SpkJxlStatus spk_jxl_decode_tile(JxlDecoder *dec, bool fresh,
                                 const unsigned char *src, size_t src_size,
                                 INT64 max_pixels,
                                 std::vector<unsigned short> &out,
                                 unsigned &xsize, unsigned &ysize)
{
  JxlPixelFormat fmt;
  fmt.num_channels = 3;
  fmt.data_type = JXL_TYPE_UINT16;
  fmt.endianness = JXL_NATIVE_ENDIAN;
  fmt.align = 0;

  if (!fresh)
    JxlDecoderReset(dec);

  /* 只能订阅 0x40 以上的“告知型”事件：NEED_IMAGE_OUT_BUFFER 是必须
   * 处理的流程事件（值 5），写进掩码会让 SubscribeEvents 直接返回 ERROR。 */
  if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) !=
      JXL_DEC_SUCCESS)
    return SPK_JXL_DECODE;

  if (JxlDecoderSetInput(dec, src, src_size) != JXL_DEC_SUCCESS)
    return SPK_JXL_DECODE;
  /* 输入已完整给到解码器：之后若还要更多字节，说明这块 tile 被截断。 */
  JxlDecoderCloseInput(dec);

  xsize = ysize = 0;
  bool full_image = false;

  for (;;)
  {
    const JxlDecoderStatus status = JxlDecoderProcessInput(dec);

    if (status == JXL_DEC_BASIC_INFO)
    {
      JxlBasicInfo info;
      if (JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS)
        return SPK_JXL_DECODE;
      if (info.num_color_channels != 3 || info.bits_per_sample > 16 ||
          info.xsize == 0 || info.ysize == 0)
        return SPK_JXL_UNSUPPORTED;
      /* 防御坏文件：单块 tile 不可能比整幅 raw 还大。 */
      if ((INT64)info.xsize * (INT64)info.ysize > max_pixels)
        return SPK_JXL_CORRUPT;
      xsize = info.xsize;
      ysize = info.ysize;
      out.resize((size_t)xsize * (size_t)ysize * 3u);
    }
    else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
    {
      size_t need = 0;
      if (out.empty() ||
          JxlDecoderImageOutBufferSize(dec, &fmt, &need) != JXL_DEC_SUCCESS ||
          need > out.size() * sizeof(out[0]))
        return SPK_JXL_DECODE;
      if (JxlDecoderSetImageOutBuffer(dec, &fmt, out.data(), need) != JXL_DEC_SUCCESS)
        return SPK_JXL_DECODE;
    }
    else if (status == JXL_DEC_FULL_IMAGE || status == JXL_DEC_SUCCESS)
    {
      full_image = true;
      break;
    }
    else if (status == JXL_DEC_NEED_MORE_INPUT)
    {
      /* CloseInput 之后还缺数据 = tile 被截断。 */
      return SPK_JXL_CORRUPT;
    }
    else
    {
      return SPK_JXL_DECODE;
    }
  }

  if (!full_image || xsize == 0 || ysize == 0)
    return SPK_JXL_DECODE;
  return SPK_JXL_OK;
}

} /* namespace */

void LibRaw::jxl_dng_load_raw_placeholder()
{
  if (!image || !ifp)
    throw LIBRAW_EXCEPTION_IO_CORRUPT;

  /* 三通道 LinearRaw 才走 imgdata.image 的写回路径（与 lossy_dng_load_raw
   * 相同）。CFA / 单通道 / 非 16bit 的组合没有验证过的写回语义，直接拒绝。 */
  if (tiff_samples != 3 || tiff_bps != 16)
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;

  /* 处理流程按 width 索引 imgdata.image，而 tile 网格按 raw_width 铺。
   * LinearRaw 的 active area 就是整幅图；一旦出现 margin 就必须换算，这里
   * 不做未经验证的猜测。 */
  if (width != raw_width || height != raw_height)
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;

  if (tile_width <= 0 || tile_length <= 0)
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;

  /* 这份 40 MB 的 pano 里单块 tile 压缩后约 150 KB；给 8 MB 上限足够覆盖
   * 大尺寸 tile，又不会为了读一块把整份文件读进内存。JXL 码流自带结束标记，
   * 多读进来的后续 tile 字节不会被误解。 */
  const INT64 kMaxTileBytes = INT64(8) << 20;

  const unsigned tiles_x =
      (unsigned)((raw_width + (unsigned)tile_width - 1u) / (unsigned)tile_width);
  const unsigned tiles_y =
      (unsigned)((raw_height + (unsigned)tile_length - 1u) / (unsigned)tile_length);
  const size_t ntiles = (size_t)tiles_x * (size_t)tiles_y;
  if (!ntiles)
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;

  checkCancel();

  const bool debug_timing = getenv("SPK_JXL_DEBUG") != NULL;
  const std::chrono::steady_clock::time_point t_begin = std::chrono::steady_clock::now();

  /* 与 packed_tiled_dng_load_raw 同一套定位约定：unpack 把 ifp 停在
   * TileOffsets 数组的首项上，每项 4 字节、按行优先顺序排列。这里一次读完，
   * 之后 ifp 只用来按偏移取数据，不再依赖读取位置。 */
  std::vector<unsigned> offsets(ntiles);
  for (size_t i = 0; i < ntiles; i++)
    offsets[i] = get4();

  const INT64 file_size = ifp->size();

  /* TileByteCounts 没有留在 tiff_ifd 里，但 offsets 数组本身是有序的：
   * 下一块 tile 的起点减当前起点就是这一块的长度。最后一块退到文件尾。 */
  std::vector<unsigned char> blob;
  blob.reserve((size_t)(file_size > 0 ? file_size : 0));
  std::vector<SpkJxlTile> tiles(ntiles);

  for (size_t i = 0; i < ntiles; i++)
  {
    const INT64 tile_pos = (INT64)offsets[i];
    if (tile_pos <= 0 || tile_pos >= file_size)
      throw LIBRAW_EXCEPTION_IO_CORRUPT;

    INT64 span = file_size - tile_pos;
    if (i + 1 < ntiles)
    {
      const INT64 next_pos = (INT64)offsets[i + 1];
      if (next_pos > tile_pos && next_pos - tile_pos < span)
        span = next_pos - tile_pos;
    }
    if (span > kMaxTileBytes)
      span = kMaxTileBytes;

    const size_t begin = blob.size();
    blob.resize(begin + (size_t)span);
    fseek(ifp, tile_pos, SEEK_SET);
    const size_t got = (size_t)fread(blob.data() + begin, 1, (size_t)span, ifp);
    if (got == 0)
      throw LIBRAW_EXCEPTION_IO_CORRUPT;
    blob.resize(begin + got);

    SpkJxlTile &t = tiles[i];
    t.blob_off = begin;
    t.blob_len = got;
    /* 行优先铺放：tile 序号 i 对应第 i/tiles_x 行、第 i%tiles_x 列。 */
    t.trow = (unsigned)(i / tiles_x) * (unsigned)tile_length;
    t.tcol = (unsigned)(i % tiles_x) * (unsigned)tile_width;
  }

  /* ── 并行解码 ──────────────────────────────────────────────────────────
   * 每块 tile 只写 image[(trow+row)*width + tcol ...] 这一小段，矩形两两不
   * 重叠，所以多线程直接写同一块 image 不需要加锁（最多在 tile 边界上共享
   * 一条 cache line，代价可以忽略）。 */
  const INT64 max_pixels = (INT64)raw_width * (INT64)raw_height;
  const std::chrono::steady_clock::time_point t_read = std::chrono::steady_clock::now();

  unsigned nthreads = std::thread::hardware_concurrency();
  if (nthreads == 0)
    nthreads = 4;
  if (nthreads > 16)
    nthreads = 16; /* 再往上收益递减，而每个解码器都要一份工作内存 */
  /* 现场诊断用：SPK_JXL_THREADS=1 可退回单线程对照耗时。 */
  if (const char *env_threads = getenv("SPK_JXL_THREADS"))
  {
    const int wanted = atoi(env_threads);
    if (wanted > 0 && (unsigned)wanted < nthreads)
      nthreads = (unsigned)wanted;
  }
  if ((size_t)nthreads > ntiles)
    nthreads = (unsigned)ntiles;

  std::atomic<size_t> cursor(0);
  std::atomic<int> failure(0);
  std::mutex error_mutex;
  std::exception_ptr thrown;

  auto worker = [&]()
  {
    try
    {
      std::vector<unsigned short> tile;
      JxlDecoder *dec = JxlDecoderCreate(NULL);
      if (!dec)
      {
        int expected = 0;
        failure.compare_exchange_strong(expected, (int)SPK_JXL_ALLOC);
        return;
      }

      bool fresh = true;
      for (;;)
      {
        /* 动态取号：各块耗时受画面复杂度影响，静态切分容易尾部拖长。 */
        const size_t i = cursor.fetch_add(1, std::memory_order_relaxed);
        if (i >= ntiles || failure.load(std::memory_order_relaxed))
          break;

        const SpkJxlTile &t = tiles[i];
        unsigned xsize = 0, ysize = 0;
        const SpkJxlStatus rc = spk_jxl_decode_tile(
            dec, fresh, blob.data() + t.blob_off, t.blob_len, max_pixels,
            tile, xsize, ysize);
        fresh = false;
        if (rc != SPK_JXL_OK)
        {
          /* 只保留第一个失败原因，后面的线程尽快退出。 */
          int expected = 0;
          failure.compare_exchange_strong(expected, (int)rc);
          break;
        }

        /* 按 libjxl 实际吐出的 tile 尺寸裁边：最后一行/列通常不足一个完整 tile。 */
        for (unsigned row = 0; row < ysize && t.trow + row < raw_height; row++)
        {
          const unsigned short *s = &tile[(size_t)row * xsize * 3];
          ushort(*d)[4] = image + (size_t)(t.trow + row) * width + t.tcol;
          unsigned col = 0;
          for (; col < xsize && t.tcol + col < raw_width; col++, d++, s += 3)
          {
            d[0][0] = s[0];
            d[0][1] = s[1];
            d[0][2] = s[2];
          }
          if (col == 0)
            break;
        }
      }

      JxlDecoderDestroy(dec);
    }
    catch (...)
    {
      /* bad_alloc 之类：记下来，join 之后在主线程重抛。 */
      std::lock_guard<std::mutex> guard(error_mutex);
      if (!thrown)
        thrown = std::current_exception();
      failure.store((int)SPK_JXL_DECODE, std::memory_order_relaxed);
    }
  };

  /* 主线程也当 worker：少创建一条线程，且单核机器上 nthreads==1 也能直接跑。
   * 线程创建失败（资源耗尽）不算错误——已经起来的线程照旧 join，剩下的活由
   * 主线程从同一个游标里取，只是慢一点。 */
  std::vector<std::thread> pool;
  pool.reserve(nthreads > 1 ? nthreads - 1 : 0);
  try
  {
    for (unsigned i = 1; i < nthreads; i++)
      pool.emplace_back(worker);
  }
  catch (...)
  {
  }
  worker();
  for (std::thread &th : pool)
    th.join();

  if (thrown)
    std::rethrow_exception(thrown);

  if (debug_timing)
  {
    const std::chrono::steady_clock::time_point t_end = std::chrono::steady_clock::now();
    const double read_ms =
        std::chrono::duration<double, std::milli>(t_read - t_begin).count();
    const double decode_ms =
        std::chrono::duration<double, std::milli>(t_end - t_read).count();
    fprintf(stderr,
            "[jxl] %ux%u tiles (%zu blocks), %u threads, read %.0f ms, "
            "decode+blit %.0f ms, %.1f MB compressed\n",
            tiles_x, tiles_y, ntiles, nthreads, read_ms, decode_ms,
            (double)blob.size() / (1024.0 * 1024.0));
  }

  switch (failure.load())
  {
  case SPK_JXL_OK:
    break;
  case SPK_JXL_ALLOC:
    throw LIBRAW_EXCEPTION_ALLOC;
  case SPK_JXL_CORRUPT:
    throw LIBRAW_EXCEPTION_IO_CORRUPT;
  case SPK_JXL_UNSUPPORTED:
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
  default:
    throw LIBRAW_EXCEPTION_DECODE_JPEG;
  }

  maximum = 0xffff;
}
