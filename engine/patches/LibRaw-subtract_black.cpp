/* -*- C++ -*-
 * Copyright 2019-2025 LibRaw LLC (info@libraw.org)
 *

 LibRaw is free software; you can redistribute it and/or modify
 it under the terms of the one of two licenses as you choose:

1. GNU LESSER GENERAL PUBLIC LICENSE version 2.1
   (See file LICENSE.LGPL provided in LibRaw distribution archive for details).

2. COMMON DEVELOPMENT AND DISTRIBUTION LICENSE (CDDL) Version 1.0
   (See file LICENSE.CDDL provided in LibRaw distribution archive for details).

 */

#include "../../internal/libraw_cxx_defs.h"

#include <algorithm>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
/* 2026-12-03 (X3Lumina): 这个文件里三条循环都是逐像素的纯内存活（42MP 就是
 * 4200 万像素 × 4 通道），单线程各占 100 ms 量级。按像素区间切段并行，
 * 每段只写自己那一段；最大值用「各段自己求、再取最大」合并——max 满足
 * 结合律，所以结果与串行逐位一致（这也是这里不动 OpenMP 的原因：编译单元
 * 里没有 omp.h，而 std::thread 在 Windows/POSIX 都不需要额外依赖）。 */
template <typename Fn>
void spk_for_each_range(int count, const Fn &fn)
{
  int threads = (int)std::thread::hardware_concurrency();
  if (threads <= 0)
    threads = 1;
  if (threads > 8)
    threads = 8;
  if (threads <= 1 || count < (1 << 20))
  {
    fn(0, count);
    return;
  }
  std::vector<std::thread> pool;
  const int chunk = (count + threads - 1) / threads;
  for (int t = 0; t < threads; t++)
  {
    const int begin = t * chunk;
    const int end = std::min(count, begin + chunk);
    if (begin >= end)
      break;
    pool.emplace_back([&fn, begin, end] { fn(begin, end); });
  }
  for (auto &worker : pool)
    worker.join();
}
} // namespace

int LibRaw::subtract_black()
{
  adjust_bl();
  return subtract_black_internal();
}

int LibRaw::subtract_black_internal()
{
  CHECK_ORDER_LOW(LIBRAW_PROGRESS_RAW2_IMAGE);

  try
  {
    if (!is_phaseone_compressed() &&
        (C.cblack[0] || C.cblack[1] || C.cblack[2] || C.cblack[3] ||
         (C.cblack[4] && C.cblack[5])))
    {
      int cblk[4], i;
      for (i = 0; i < 4; i++)
        cblk[i] = C.cblack[i];

      int size = S.iheight * S.iwidth;
      int dmax = 0;
      std::mutex dmax_mutex;
      const auto merge_dmax = [&dmax, &dmax_mutex](int local) {
        std::lock_guard<std::mutex> guard(dmax_mutex);
        if (dmax < local)
          dmax = local;
      };
      if (C.cblack[4] && C.cblack[5])
      {
        spk_for_each_range(size, [&](int begin, int end) {
          int local_max = 0;
          for (int q = begin; q < end; q++)
          {
            for (unsigned c = 0; c < 4; c++)
            {
              int val = imgdata.image[q][c];
              val -= C.cblack[6 + q / S.iwidth % C.cblack[4] * C.cblack[5] +
                              q % S.iwidth % C.cblack[5]];
              val -= cblk[c];
              imgdata.image[q][c] = CLIP(val);
              if (local_max < val) local_max = val;
            }
          }
          merge_dmax(local_max);
        });
      }
      else
      {
        spk_for_each_range(size, [&](int begin, int end) {
          int local_max = 0;
          for (int q = begin; q < end; q++)
          {
            for (unsigned c = 0; c < 4; c++)
            {
              int val = imgdata.image[q][c];
              val -= cblk[c];
              imgdata.image[q][c] = CLIP(val);
              if (local_max < val) local_max = val;
            }
          }
          merge_dmax(local_max);
        });
      }
      C.data_maximum = dmax & 0xffff;
      C.maximum -= C.black;
      ZERO(C.cblack); // Yeah, we used cblack[6+] values too!
      C.black = 0;
    }
    else
    {
      // Nothing to Do, maximum is already calculated, black level is 0, so no
      // change only calculate channel maximum;
      ushort *p = (ushort *)imgdata.image;
      const int total = S.iheight * S.iwidth * 4;
      int dmax = 0;
      std::mutex dmax_mutex;
      spk_for_each_range(total, [&](int begin, int end) {
        int local_max = 0;
        for (int idx = begin; idx < end; idx++)
          if (local_max < p[idx])
            local_max = p[idx];
        std::lock_guard<std::mutex> guard(dmax_mutex);
        if (dmax < local_max)
          dmax = local_max;
      });
      C.data_maximum = dmax;
    }
    return 0;
  }
  catch (const LibRaw_exceptions& err)
  {
    EXCEPTION_HANDLER(err);
  }
}
