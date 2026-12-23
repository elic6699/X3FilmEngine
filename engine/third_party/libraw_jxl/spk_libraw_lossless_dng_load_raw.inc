/* spk_libraw_lossless_dng_load_raw.inc - parallel LibRaw lossless-JPEG DNG loader
 *
 * LibRaw's lossless_dng_load_raw() decodes every lossless-JPEG (SOF3) tile on
 * one thread through the shared LibRaw bit reader.  A Lightroom lossless DNG
 * exported from a 176 MP scanner strip (160x144 tiles, 7728 blocks) takes
 * ~14 s for one unpack.  Tiles are independent and write disjoint rectangles
 * of imgdata.image, so decode them with a worker pool.
 *
 * Fast path scope (anything else falls back to the original serial loop
 * verbatim):
 *   - tiled DNG, 3-component uncompressed-colour LinearRaw (filters == 0,
 *     colors == 3, tiff_samples == 3, no raw_image)
 *   - SOF3, 16-bit precision with point transform, 3 components, predictor
 *     1..7, no restart interval (DRI falls back), DHT tables 0..2
 *   - DNG version >= 1.1 (length-16 difference means -32768 without extra bits)
 *   - jh.wide == tile_width && jh.high == tile_length
 * Pixel reconstruction mirrors ljpeg_row_unrolled() and adobe_copy_pixel()
 * (including the curve[] lookup); output is bit-identical to the serial path.
 *
 * Input bytes are read through one FILE* per worker (path from LibRaw's
 * datastream), so no compressed copy is kept in memory.  SPK_DNG_THREADS=n
 * overrides the thread count (1 = one worker for A/B timing); SPK_DNG_DEBUG=1
 * prints [dng] tile/thread/timing information.
 *
 * Wired in by engine/cmake/LibRaw.cmake: the copied generated/libraw/dng.cpp
 * has lossless_dng_load_raw() replaced with an #include of this file.
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

/* var_defines.h maps fread() to the LibRaw datastream; our workers use a
 * private FILE* instead.  Restore the macro at the end of the include. */
#pragma push_macro("fread")
#undef fread

namespace
{

struct SpkDngHuffTable
{
  unsigned maxbits;
  std::vector<unsigned short> lookup; /* (len << 8) | symbol */
  SpkDngHuffTable() : maxbits(0) {}

  bool build(const unsigned char *counts, const unsigned char *values)
  {
    maxbits = 0;
    for (int len = 16; len >= 1; len--)
      if (counts[len])
      {
        maxbits = (unsigned)len;
        break;
      }
    if (!maxbits)
      return false;
    const size_t size = size_t(1) << maxbits;
    lookup.assign(size, 0);
    size_t h = 0;
    const unsigned char *p = values;
    for (unsigned len = 1; len <= maxbits; len++)
    {
      for (unsigned i = 0; i < counts[len]; i++, p++)
      {
        const unsigned short entry = (unsigned short)((len << 8) | *p);
        const unsigned rep = 1u << (maxbits - len);
        for (unsigned j = 0; j < rep && h < size; j++)
          lookup[h++] = entry;
      }
    }
    return h > 0;
  }
};

struct SpkDngBitReader
{
  const unsigned char *p;
  const unsigned char *end;
  unsigned long long buf;
  int bits;

  SpkDngBitReader(const unsigned char *data, size_t size)
      : p(data), end(data + size), buf(0), bits(0)
  {
  }

  void fill(int need)
  {
    while (bits < need)
    {
      unsigned int c = 0;
      if (p < end)
      {
        c = *p++;
        if (c == 0xff)
        {
          if (p < end && *p == 0x00)
            p++; /* byte stuffing: literal 0xff */
          else if (p < end)
          {
            p = end; /* marker (EOI/RST) reached: pad zeros like LibRaw reset */
            c = 0;
          }
          else
          {
            p = end;
            c = 0;
          }
        }
      }
      buf = (buf << 8) | c;
      bits += 8;
    }
  }

  unsigned peek(int n)
  {
    fill(n);
    return (unsigned)((buf >> (bits - n)) & ((1ull << n) - 1ull));
  }

  void drop(int n) { bits -= n; }

  unsigned get(int n)
  {
    if (n <= 0)
      return 0;
    const unsigned v = peek(n);
    drop(n);
    return v;
  }
};

int spk_dng_huff_symbol(SpkDngBitReader &br, const SpkDngHuffTable &table)
{
  const unsigned code = br.peek((int)table.maxbits);
  const unsigned short entry = table.lookup[code];
  const int len = entry >> 8;
  if (len <= 0)
    throw LIBRAW_EXCEPTION_IO_CORRUPT;
  br.drop(len);
  return entry & 0xff;
}

int spk_dng_huff_diff(SpkDngBitReader &br, const SpkDngHuffTable &table,
                      bool len16_minus32768)
{
  const int len = spk_dng_huff_symbol(br, table);
  if (len == 0)
    return 0;
  if (len == 16)
  {
    if (len16_minus32768)
      return -32768;
    /* Older DNG: the original ljpeg_diff() reads 16 bits and sign-extends. */
    int diff = (int)br.get(16);
    if ((diff & (1 << 15)) == 0)
      diff -= (1 << 16) - 1;
    return diff;
  }
  if (len > 16)
    throw LIBRAW_EXCEPTION_IO_CORRUPT;
  int diff = (int)br.get(len);
  if ((diff & (1 << (len - 1))) == 0)
    diff -= (1 << len) - 1;
  return diff;
}

/* Decode one interleaved 3-component SOF3 tile into row-major RGB samples. */
bool spk_dng_decode_lossless_tile(const unsigned char *data, size_t size,
                                  unsigned expect_w, unsigned expect_h,
                                  std::vector<unsigned short> &out,
                                  bool len16_minus32768)
{
  if (size < 4 || data[0] != 0xff || data[1] != 0xd8)
    return false;

  SpkDngHuffTable tables[20];
  bool have_table[20] = {false};
  bool have_sof = false;
  unsigned precision = 0, th = 0, tw = 0, tclrs = 0;
  int psv = -1;
  unsigned point_transform = 0;
  size_t scan_pos = 0;

  size_t pos = 2;
  while (pos + 2 <= size)
  {
    if (data[pos] != 0xff)
      return false;
    while (pos < size && data[pos] == 0xff)
      pos++;
    if (pos >= size)
      return false;
    const unsigned marker = data[pos++];
    if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7))
      continue;
    if (marker == 0xd9)
      return false;
    if (pos + 2 > size)
      return false;
    const unsigned len = ((unsigned)data[pos] << 8) | data[pos + 1];
    if (len < 2 || pos + len > size)
      return false;
    const unsigned char *seg = data + pos + 2;
    const size_t slen = (size_t)len - 2;
    pos += len;

    if (marker == 0xc3) /* SOF3 */
    {
      if (slen < 6)
        return false;
      precision = seg[0];
      th = ((unsigned)seg[1] << 8) | seg[2];
      tw = ((unsigned)seg[3] << 8) | seg[4];
      tclrs = seg[5];
      if (tclrs != 3 || precision < 2 || precision > 16 || !tw || !th)
        return false;
      if (slen >= 8)
      {
        const unsigned sraw =
            (((seg[7] >> 4) * (seg[7] & 15)) - 1u) & 3u;
        if (sraw != 0)
          return false;
      }
      have_sof = true;
    }
    else if (marker == 0xc4) /* DHT */
    {
      size_t idx = 0;
      while (idx + 17 <= slen)
      {
        const unsigned id = seg[idx++];
        if (id >= 20)
          return false;
        unsigned char counts[17];
        counts[0] = 0;
        unsigned sum = 0;
        for (int l = 1; l <= 16; l++)
        {
          counts[l] = seg[idx++];
          sum += counts[l];
        }
        if (sum > 256 || idx + sum > slen)
          return false;
        if (!tables[id].build(counts, seg + idx))
          return false;
        have_table[id] = true;
        idx += sum;
      }
      if (idx != slen)
        return false;
    }
    else if (marker == 0xdd) /* DRI: restart handling left to the serial path */
    {
      return false;
    }
    else if (marker == 0xda) /* SOS */
    {
      if (!have_sof || slen < 4)
        return false;
      const unsigned ns = seg[0];
      if (ns != tclrs || slen < (size_t)(1 + 2 * ns + 3))
        return false;
      psv = (int)seg[1 + 2 * ns];
      point_transform = seg[3 + 2 * ns] & 15;
      scan_pos = pos;
      break;
    }
  }

  if (!have_sof || !scan_pos || !have_table[0] || psv < 1 || psv > 7)
    return false;
  if (tw != expect_w || th != expect_h)
    return false;
  if (point_transform >= precision)
    return false;
  const unsigned sample_bits = precision - point_transform;
  if (sample_bits < 1 || sample_bits > 16)
    return false;

  const SpkDngHuffTable *use_table[20];
  use_table[0] = &tables[0];
  for (int i = 1; i < 20; i++)
    use_table[i] = have_table[i] ? &tables[i] : use_table[i - 1];

  const size_t row_samples = (size_t)tw * tclrs;
  out.resize(row_samples * th);
  std::vector<unsigned short> rows[2];
  rows[0].assign(row_samples, 0);
  rows[1].assign(row_samples, 0);

  int vpred[3];
  for (unsigned c = 0; c < tclrs; c++)
    vpred[c] = 1 << (sample_bits - 1);

  SpkDngBitReader br(data + scan_pos, size - scan_pos);

  for (unsigned y = 0; y < th; y++)
  {
    unsigned short *cur = rows[y & 1].data();
    const unsigned short *prev = rows[(y + 1) & 1].data();

    for (unsigned c = 0; c < tclrs; c++)
    {
      const int diff = spk_dng_huff_diff(br, *use_table[c], len16_minus32768);
      const int pred = (vpred[c] += diff) - diff;
      const unsigned short v = (unsigned short)(pred + diff);
      if ((sample_bits < 16) && ((unsigned)v >> sample_bits))
        return false;
      cur[c] = v;
    }

    for (unsigned x = 1; x < tw; x++)
    {
      const size_t base = (size_t)x * tclrs;
      for (unsigned c = 0; c < tclrs; c++)
      {
        const int diff = spk_dng_huff_diff(br, *use_table[c], len16_minus32768);
        const size_t left_idx = base - tclrs + c;
        int pred;
        if (y == 0 || psv == 1)
        {
          pred = cur[left_idx];
        }
        else
        {
          const int left = cur[left_idx];
          const int top = prev[base + c];
          const int top_left = prev[left_idx];
          switch (psv)
          {
          case 2:
            pred = top;
            break;
          case 3:
            pred = top_left;
            break;
          case 4:
            pred = left + top - top_left;
            break;
          case 5:
            pred = left + ((top - top_left) >> 1);
            break;
          case 6:
            pred = top + ((left - top_left) >> 1);
            break;
          case 7:
            pred = (left + top) >> 1;
            break;
          default:
            pred = left;
            break;
          }
        }
        const unsigned short v = (unsigned short)(pred + diff);
        if ((sample_bits < 16) && ((unsigned)v >> sample_bits))
          return false;
        cur[base + c] = v;
      }
    }

    std::memcpy(out.data() + (size_t)y * row_samples, cur,
                row_samples * sizeof(unsigned short));
  }
  return true;
}

struct SpkLosslessDngTile
{
  INT64 offset;
  INT64 length;
  unsigned trow;
  unsigned tcol;
};

FILE *spk_lossless_dng_open(LibRaw_abstract_datastream *input)
{
  if (!input)
    return NULL;
#ifdef LIBRAW_WIN32_UNICODEPATHS
  const wchar_t *wide = input->wfname();
  if (wide && wide[0])
    return _wfopen(wide, L"rb");
#endif
  const char *narrow = input->fname();
  if (narrow && narrow[0])
    return fopen(narrow, "rb");
  return NULL;
}

} /* namespace */

void LibRaw::lossless_dng_load_raw()
{
  int ss = shot_select;
  shot_select = libraw_internal_data.unpacker_data.dng_frames[LIM(ss, 0, (LIBRAW_IFD_MAXCOUNT * 2 - 1))] & 0xff;
  const INT64 entry_pos = ftell(ifp);

  bool parallel_done = false;
  const bool debug_timing = getenv("SPK_DNG_DEBUG") != NULL;
  const bool force_serial = getenv("SPK_DNG_SERIAL") != NULL;
  const char *skip_reason = force_serial ? "forced-serial" : "none";
  const std::chrono::steady_clock::time_point t_begin =
      std::chrono::steady_clock::now();

  const bool len16_minus32768 = (!dng_version || dng_version >= 0x1010000);

  if (!force_serial && tile_length < INT_MAX && tile_width > 0 && tile_length > 0 &&
      raw_width > 0 && raw_height > 0 && !filters && colors == 3 &&
      tiff_samples == 3 && !raw_image && shot_select == 0 &&
      len16_minus32768)
  {
    const unsigned tiles_x =
        (unsigned)((raw_width + tile_width - 1u) / tile_width);
    const unsigned tiles_y =
        (unsigned)((raw_height + tile_length - 1u) / tile_length);
    const size_t ntiles = (size_t)tiles_x * (size_t)tiles_y;
    int ifdindex = find_ifd_by_offset(data_offset);
    if (ifdindex < 0 || !tiff_ifd[ifdindex].strip_byte_counts ||
        tiff_ifd[ifdindex].strip_byte_counts_count != (int)ntiles)
    {
      ifdindex = -1;
      for (int fi = 0; fi < tiff_nifds && fi < LIBRAW_IFD_MAXCOUNT; fi++)
        if (tiff_ifd[fi].strip_byte_counts &&
            tiff_ifd[fi].strip_byte_counts_count == (int)ntiles)
        {
          ifdindex = fi;
          break;
        }
    }
    const bool have_counts =
        ifdindex >= 0 && tiff_ifd[ifdindex].strip_byte_counts &&
        tiff_ifd[ifdindex].strip_byte_counts_count == (int)ntiles;

    if (ntiles > 0 && ntiles <= (size_t)0x7fffffff)
    {
      std::vector<unsigned> offsets(ntiles);
      fseek(ifp, data_offset, SEEK_SET);
      bool offsets_ok = true;
      for (size_t k = 0; k < ntiles; k++)
      {
        offsets[k] = (unsigned)get4();
        if (!offsets[k])
        {
          offsets_ok = false;
          break;
        }
      }
      if (!offsets_ok)
        skip_reason = "zero-offset";

      if (offsets_ok)
      {
        const INT64 file_size = ifp->size();
        const INT64 kMaxTileBytes = INT64(16) << 20;
        std::vector<SpkLosslessDngTile> tiles(ntiles);
        bool tiles_ok = true;
        for (size_t k = 0; k < ntiles; k++)
        {
          const INT64 off = (INT64)offsets[k];
          INT64 len = have_counts ? tiff_ifd[ifdindex].strip_byte_counts[k] : 0;
          if (len <= 0)
          {
            if (k + 1 < ntiles && offsets[k + 1] > offsets[k])
              len = (INT64)offsets[k + 1] - off;
            else if (k + 1 == ntiles && file_size > off)
              len = file_size - off;
          }
          if (len > kMaxTileBytes)
            len = kMaxTileBytes;
          if (off <= 0 || off >= file_size || len <= 0 || off + len > file_size)
          {
            tiles_ok = false;
            skip_reason = "bad-tile-bounds";
            break;
          }
          SpkLosslessDngTile &t = tiles[k];
          t.offset = off;
          t.length = len;
          t.trow = (unsigned)(k / tiles_x) * (unsigned)tile_length;
          t.tcol = (unsigned)(k % tiles_x) * (unsigned)tile_width;
        }

        FILE *probe_fp = spk_lossless_dng_open(libraw_internal_data.internal_data.input);
        if (!probe_fp)
        {
          tiles_ok = false;
          skip_reason = "no-source-path";
        }
        else
          fclose(probe_fp);

        if (tiles_ok)
        {
          unsigned nthreads = std::thread::hardware_concurrency();
          if (nthreads == 0)
            nthreads = 4;
          if (nthreads > 16)
            nthreads = 16;
          if (const char *env_threads = getenv("SPK_DNG_THREADS"))
          {
            const int wanted = atoi(env_threads);
            if (wanted > 0 && (unsigned)wanted < nthreads)
              nthreads = (unsigned)wanted;
          }
          if ((size_t)nthreads > ntiles)
            nthreads = (unsigned)ntiles;

          std::atomic<size_t> cursor(0);
          std::atomic<int> failure(0); /* 0 ok, 1 exception, 2 open, 3 serial fallback */
          std::mutex error_mutex;
          std::exception_ptr thrown;
          const std::chrono::steady_clock::time_point t_decode =
              std::chrono::steady_clock::now();

          auto worker = [&]()
          {
            FILE *fp = spk_lossless_dng_open(libraw_internal_data.internal_data.input);
            if (!fp)
            {
              int expected = 0;
              failure.compare_exchange_strong(expected, 2);
              return;
            }
            setvbuf(fp, NULL, _IOFBF, 1 << 20);
            std::vector<unsigned char> bytes;
            std::vector<unsigned short> tile;
            try
            {
              for (;;)
              {
                const size_t k = cursor.fetch_add(1, std::memory_order_relaxed);
                if (k >= ntiles || failure.load(std::memory_order_relaxed))
                  break;
                const SpkLosslessDngTile &t = tiles[k];

                bytes.resize((size_t)t.length);
                if (_fseeki64(fp, t.offset, SEEK_SET) != 0)
                  throw LIBRAW_EXCEPTION_IO_CORRUPT;
                const size_t got = fread(bytes.data(), 1, (size_t)t.length, fp);
                if (got == 0)
                  throw LIBRAW_EXCEPTION_IO_CORRUPT;

                bool ok = false;
                try
                {
                  ok = spk_dng_decode_lossless_tile(
                      bytes.data(), got, (unsigned)tile_width,
                      (unsigned)tile_length, tile, len16_minus32768);
                }
                catch (...)
                {
                  ok = false;
                }
                if (!ok)
                {
                  int expected = 0;
                  failure.compare_exchange_strong(expected, 3);
                  break;
                }

                for (unsigned y = 0; y < (unsigned)tile_length; y++)
                {
                  checkCancel();
                  unsigned short *rp = tile.data() + (size_t)y * tile_width * 3;
                  for (unsigned x = 0; x < (unsigned)tile_width; x++)
                    adobe_copy_pixel(t.trow + y, t.tcol + x, &rp);
                }
              }
            }
            catch (...)
            {
              std::lock_guard<std::mutex> guard(error_mutex);
              if (!thrown)
                thrown = std::current_exception();
              failure.store(1, std::memory_order_relaxed);
            }
            fclose(fp);
          };

          std::vector<std::thread> pool;
          pool.reserve(nthreads > 1 ? nthreads - 1 : 0);
          try
          {
            for (unsigned ti = 1; ti < nthreads; ti++)
              pool.emplace_back(worker);
          }
          catch (...)
          {
          }
          worker();
          for (std::thread &th : pool)
            th.join();

          if (thrown)
          {
            shot_select = ss;
            std::rethrow_exception(thrown);
          }
          if (failure.load() == 2)
          {
            parallel_done = false;
            skip_reason = "worker-open-failed";
          }
          else if (failure.load() == 3)
          {
            parallel_done = false;
            skip_reason = "tile-format-fallback";
          }
          else
          {
            parallel_done = true;
            fseek(ifp, data_offset + (INT64)ntiles * 4, SEEK_SET);
            if (debug_timing)
            {
              const std::chrono::steady_clock::time_point t_end =
                  std::chrono::steady_clock::now();
              const double setup_ms =
                  std::chrono::duration<double, std::milli>(t_decode - t_begin).count();
              const double decode_ms =
                  std::chrono::duration<double, std::milli>(t_end - t_decode).count();
              fprintf(stderr,
                      "[dng] %ux%u tiles (%zu blocks), %u threads, setup %.0f ms, "
                      "decode+io %.0f ms, counts=%d\n",
                      tiles_x, tiles_y, ntiles, nthreads, setup_ms, decode_ms,
                      have_counts ? 1 : 0);
            }
          }
        }
      }
    }
  }

  if (!parallel_done)
  {
    if (debug_timing)
    {
      fprintf(stderr,
              "[dng] serial fallback: reason=%s raw=%ux%u tile=%ux%u colors=%u "
              "filters=%u samples=%u\n",
              skip_reason, raw_width, raw_height, tile_width, tile_length, colors,
              (unsigned)filters, tiff_samples);
    }
    fseek(ifp, entry_pos, SEEK_SET);

    /* Original single-threaded path, kept verbatim as the fallback. */
    unsigned trow = 0, tcol = 0, jwide, jrow, jcol, row, col, i, j;
    INT64 save;
    struct jhead jh;
    ushort *rp;

    while (trow < raw_height)
    {
      checkCancel();
      save = ftell(ifp);
      if (tile_length < INT_MAX)
        fseek(ifp, get4(), SEEK_SET);
      if (!ljpeg_start(&jh, 0))
        break;
      jwide = jh.wide;
      if (filters || colors == 1)
        jwide *= jh.clrs;

      if (filters && (tiff_samples == 2)) // Fuji Super CCD
        jwide /= 2;
      try
      {
        switch (jh.algo)
        {
        case 0xc1:
          if (tiff_samples > 1)
            throw LIBRAW_EXCEPTION_IO_CORRUPT;
          jh.vpred[0] = 16384;
          getbits(-1);
          for (jrow = 0; jrow + 7 < (unsigned)jh.high; jrow += 8)
          {
            checkCancel();
            for (jcol = 0; jcol + 7 < (unsigned)jh.wide; jcol += 8)
            {
              ljpeg_idct(&jh);
              rp = jh.idct;
              row = trow + jcol / tile_width + jrow * 2;
              col = tcol + jcol % tile_width;
              for (i = 0; i < 16; i += 2)
                for (j = 0; j < 8; j++)
                  adobe_copy_pixel(row + i, col + j, &rp);
            }
          }
          break;
        case 0xc3:
          for (row = col = jrow = 0; jrow < (unsigned)jh.high; jrow++)
          {
            checkCancel();
            rp = ljpeg_row(jrow, &jh);
            if (tiff_samples == 1 && jh.clrs > 1 && jh.clrs * jwide == raw_width)
              for (jcol = 0; jcol < jwide * jh.clrs; jcol++)
              {
                adobe_copy_pixel(trow + row, tcol + col, &rp);
                if (++col >= tile_width || col >= raw_width)
                  row += 1 + (col = 0);
              }
            else
              for (jcol = 0; jcol < jwide; jcol++)
              {
                adobe_copy_pixel(trow + row, tcol + col, &rp);
                if (++col >= tile_width || col >= raw_width)
                  row += 1 + (col = 0);
              }
          }
        }
      }
      catch (...)
      {
        ljpeg_end(&jh);
        shot_select = ss;
        throw;
      }
      fseek(ifp, save + 4, SEEK_SET);
      if ((tcol += tile_width) >= raw_width)
        trow += tile_length + (tcol = 0);
      ljpeg_end(&jh);
    }
  }

  shot_select = ss;
}

#pragma pop_macro("fread")
