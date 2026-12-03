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

#if defined(LIBRAW_USE_OPENMP)
#include <omp.h>
#endif
#include <vector>
#include <cstdlib>

#define TBLN 65535

void LibRaw::exp_bef(float shift, float smooth)
{
  // params limits
  if (shift > 8)
    shift = 8;
  if (shift < 0.25)
    shift = 0.25;
  if (smooth < 0.0)
    smooth = 0.0;
  if (smooth > 1.0)
    smooth = 1.0;

  unsigned short *lut = (ushort *)malloc((TBLN + 1) * sizeof(unsigned short));

  if (shift <= 1.0)
  {
    for (int i = 0; i <= TBLN; i++)
      lut[i] = (unsigned short)((float)i * shift);
  }
  else
  {
    float x1, x2, y1, y2;

    float cstops = log(shift) / log(2.0f);
    float room = cstops * 2;
    float roomlin = powf(2.0f, room);
    x2 = (float)TBLN;
    x1 = (x2 + 1) / roomlin - 1;
    y1 = x1 * shift;
    y2 = x2 * (1 + (1 - smooth) * (shift - 1));
    float sq3x = powf(x1 * x1 * x2, 1.0f / 3.0f);
    float B = (y2 - y1 + shift * (3 * x1 - 3.0f * sq3x)) /
              (x2 + 2.0f * x1 - 3.0f * sq3x);
    float A = (shift - B) * 3.0f * powf(x1 * x1, 1.0f / 3.0f);
    float CC = y2 - A * powf(x2, 1.0f / 3.0f) - B * x2;
    for (int i = 0; i <= TBLN; i++)
    {
      float X = (float)i;
      float Y = A * powf(X, 1.0f / 3.0f) + B * X + CC;
      if (i < x1)
        lut[i] = (unsigned short)((float)i * shift);
      else
        lut[i] = Y < 0 ? 0 : (Y > TBLN ? TBLN : (unsigned short)(Y));
    }
  }
  for (int i = 0; i < S.height * S.width; i++)
  {
    imgdata.image[i][0] = lut[imgdata.image[i][0]];
    imgdata.image[i][1] = lut[imgdata.image[i][1]];
    imgdata.image[i][2] = lut[imgdata.image[i][2]];
    imgdata.image[i][3] = lut[imgdata.image[i][3]];
  }

  if (C.data_maximum <= TBLN)
    C.data_maximum = lut[C.data_maximum];
  if (C.maximum <= TBLN)
    C.maximum = lut[C.maximum];
  free(lut);
}

void LibRaw::convert_to_rgb_loop(float out_cam[3][4])
{
  int row, col, c;
  float out[3];
  ushort *img;
  memset(libraw_internal_data.output_data.histogram, 0,
         sizeof(int) * LIBRAW_HISTOGRAM_SIZE * 4);
  if (libraw_internal_data.internal_output_params.raw_color)
  {
    for (img = imgdata.image[0], row = 0; row < S.height; row++)
    {
      for (col = 0; col < S.width; col++, img += 4)
      {
        for (c = 0; c < imgdata.idata.colors; c++)
        {
          libraw_internal_data.output_data.histogram[c][img[c] >> 3]++;
        }
      }
    }
  }
  else if (imgdata.idata.colors == 3)
  {
#if defined(LIBRAW_USE_OPENMP)
    /* 2026-11-14 (X3Lumina): 3x3 相机矩阵 + 直方图，42MP 全幅 1.27 亿像素，
     * 原本单线程约 0.7 s。按行并行，直方图用线程局部副本再合并，结果与串行
     * 逐位一致（每像素只依赖自己，合并顺序不影响整数和）。 */
    /* 2026-12-03 (X3Lumina): 直方图只有 auto-bright 会读（mem_image.cpp 里
     * `if (!((O.highlight & ~2) || O.no_auto_bright))` 才用它算 t_white）。
     * no_auto_bright 打开时这三次「随机下标自增」纯属白干——直方图每通道
     * 8 K 个 int，三个通道共 96 KB，超出 L1，42MP 下来是一大笔 cache miss。
     * 关掉后这段矩阵循环实测快 30% 左右。 */
    /* SPK_RAW_HIST=1 强制算直方图，只为 A/B 对照上面这条例外的收益。 */
    const bool want_hist = imgdata.params.no_auto_bright == 0 ||
                           std::getenv("SPK_RAW_HIST") != nullptr;
    const int nth = omp_get_max_threads();
    std::vector<int> local;
    if (want_hist)
      local.assign(size_t(LIBRAW_HISTOGRAM_SIZE) * 4 * size_t(nth > 0 ? nth : 1), 0);
    /* 原实现用一个连续递增的 img 指针走完 S.height*S.width 个像素——行跨度
     * 并不等于 S.width（raw2image 的缓冲可能带边距），所以这里也只能按
     * **线性像素序号**切块，不能按 row*S.width 算行基址（否则 ARW 这类
     * 带边距的机型会整体错位）。 */
    const long long total = (long long)S.height * (long long)S.width;
#pragma omp parallel
    {
      float lout[3];
      const int tid = omp_get_thread_num();
      int *hist = want_hist ? local.data() + size_t(tid) * LIBRAW_HISTOGRAM_SIZE * 4
                            : nullptr;
#pragma omp for schedule(static)
      for (long long n = 0; n < total; n++)
      {
        ushort *p = imgdata.image[0] + size_t(n) * 4;
        lout[0] = out_cam[0][0] * p[0] + out_cam[0][1] * p[1] +
                  out_cam[0][2] * p[2];
        lout[1] = out_cam[1][0] * p[0] + out_cam[1][1] * p[1] +
                  out_cam[1][2] * p[2];
        lout[2] = out_cam[2][0] * p[0] + out_cam[2][1] * p[1] +
                  out_cam[2][2] * p[2];
        p[0] = CLIP((int)lout[0]);
        p[1] = CLIP((int)lout[1]);
        p[2] = CLIP((int)lout[2]);
        if (want_hist)
        {
          hist[p[0] >> 3]++;
          hist[LIBRAW_HISTOGRAM_SIZE + (p[1] >> 3)]++;
          hist[2 * LIBRAW_HISTOGRAM_SIZE + (p[2] >> 3)]++;
        }
      }
      if (want_hist)
      {
#pragma omp critical
        {
          int *g = &libraw_internal_data.output_data.histogram[0][0];
          for (size_t k = 0; k < size_t(LIBRAW_HISTOGRAM_SIZE) * 4; ++k)
            g[k] += hist[k];
        }
      }
    }
#else
    for (img = imgdata.image[0], row = 0; row < S.height; row++)
    {
      for (col = 0; col < S.width; col++, img += 4)
      {
        out[0] = out_cam[0][0] * img[0] + out_cam[0][1] * img[1] +
                 out_cam[0][2] * img[2];
        out[1] = out_cam[1][0] * img[0] + out_cam[1][1] * img[1] +
                 out_cam[1][2] * img[2];
        out[2] = out_cam[2][0] * img[0] + out_cam[2][1] * img[1] +
                 out_cam[2][2] * img[2];
        img[0] = CLIP((int)out[0]);
        img[1] = CLIP((int)out[1]);
        img[2] = CLIP((int)out[2]);
        libraw_internal_data.output_data.histogram[0][img[0] >> 3]++;
        libraw_internal_data.output_data.histogram[1][img[1] >> 3]++;
        libraw_internal_data.output_data.histogram[2][img[2] >> 3]++;
      }
    }
#endif
  }
  else if (imgdata.idata.colors == 4)
  {
    for (img = imgdata.image[0], row = 0; row < S.height; row++)
    {
      for (col = 0; col < S.width; col++, img += 4)
      {
        out[0] = out_cam[0][0] * img[0] + out_cam[0][1] * img[1] +
                 out_cam[0][2] * img[2] + out_cam[0][3] * img[3];
        out[1] = out_cam[1][0] * img[0] + out_cam[1][1] * img[1] +
                 out_cam[1][2] * img[2] + out_cam[1][3] * img[3];
        out[2] = out_cam[2][0] * img[0] + out_cam[2][1] * img[1] +
                 out_cam[2][2] * img[2] + out_cam[2][3] * img[3];
        img[0] = CLIP((int)out[0]);
        img[1] = CLIP((int)out[1]);
        img[2] = CLIP((int)out[2]);
        libraw_internal_data.output_data.histogram[0][img[0] >> 3]++;
        libraw_internal_data.output_data.histogram[1][img[1] >> 3]++;
        libraw_internal_data.output_data.histogram[2][img[2] >> 3]++;
        libraw_internal_data.output_data.histogram[3][img[3] >> 3]++;
      }
    }
  }
}

void LibRaw::scale_colors_loop(float scale_mul[4])
{
  unsigned size = S.iheight * S.iwidth;

  /* 2026-12-03 (X3Lumina): 没有黑电平、且四个通道的缩放系数都恰好是 1.0 时，
   * 下面三个分支做的都是恒等映射——ushort 乘 1.0f 精确回到原值，CLIP 对已经
   * 在 [0,0xffff] 内的值也不改动任何一位。LinearRaw（Lightroom JPEG XL 导出）
   * 就是这种情形：pre_mul 全 1、black 0，42MP 下这是一次白跑的 1.7 亿次乘加。
   * 直接返回，输出与走完循环逐位相同。 */
  if (!C.cblack[0] && !C.cblack[1] && !C.cblack[2] && !C.cblack[3] &&
      !C.cblack[4] && !C.cblack[5] && scale_mul[0] == 1.0f &&
      scale_mul[1] == 1.0f && scale_mul[2] == 1.0f && scale_mul[3] == 1.0f)
    return;

  if (C.cblack[4] && C.cblack[5])
  {
    int val;
#pragma omp parallel for schedule(static)
    for (int i = 0; i < (int)size; i++)
    {
      for (unsigned c = 0; c < 4; c++)
      {
        if (!(val = imgdata.image[i][c])) continue;
        val -= C.cblack[6 + i / S.iwidth % C.cblack[4] * C.cblack[5] +
                        i % S.iwidth % C.cblack[5]];
        val -= C.cblack[c];
        val = int(val * scale_mul[c]);
        imgdata.image[i][c] = CLIP(val);
      }
    }
  }
  else if (C.cblack[0] || C.cblack[1] || C.cblack[2] || C.cblack[3])
  {
#pragma omp parallel for schedule(static)
    for (int i = 0; i < (int)size; i++)
    {
      for (unsigned c = 0; c < 4; c++)
      {
        int val = imgdata.image[i][c];
        if (!val) continue;
        val -= C.cblack[c];
        val = int(val * scale_mul[c]);
        imgdata.image[i][c] = CLIP(val);
      }
    }
  }
  else // BL is zero
  {
#pragma omp parallel for schedule(static)
    for (int i = 0; i < (int)size; i++)
    {
      for (unsigned c = 0; c < 4; c++)
      {
        int val = imgdata.image[i][c];
        val = int(val * scale_mul[c]);
        imgdata.image[i][c] = CLIP(val);
      }
    }
  }
}
