/*
 * 
 * Cantops captureBin.cpp support
 * 
 * Copyright (C)2023 Cantops, Inc. All rights reserved.
 * 
 * Author:
 *   jhw <hwjo@cantops.biz>, 2023/09/18
 * 
 * Description:
 */

#include "captureBin.h"
#include "parser.h"
#include "tcpServer.h"
#include "g2dCrop.h"
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <stdio.h>
#include <stdlib.h>
#include <openssl/md5.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

static gboolean init_compressor(CaptureData *info) {
    if (!info->tjCompressor) {
        __LOG(LOG_NOTICE, "[%s][%s:%d] %s", CAP_LOG_KEY, _FILE_, __LINE__, __FUNCTION__);
        info->tjCompressor = tjInitCompress();
        if (!info->tjCompressor) {
            __LOG(LOG_ERR, "[%s][%s:%d] Failed to initialize TurboJPEG: %s", CAP_LOG_KEY, _FILE_, __LINE__, tjGetErrorStr());
            return FALSE;
        }
    }
    return TRUE;
}

static void destroy_compressor(CaptureData *info) {
    if (info->tjCompressor) {
        __LOG(LOG_NOTICE, "[%s][%s:%d] %s", CAP_LOG_KEY, _FILE_, __LINE__, __FUNCTION__);
        tjDestroy(info->tjCompressor);
        info->tjCompressor = NULL;
    }
}

// #156: videocrop 이 있을 때 G2D 는 입력과 같은 크기·형식(RGBx)을 그대로 넘겼다. G2D 가 채널을
// 잘라낼 때는 입력(2배 폭)과 출력의 크기가 달라 G2D 가 형식과 화소 비율을 새로 협상하므로,
// 지금까지 인코더에 들어가던 형식(RGBx)과 화소 비율(1:1)을 capsfilter 에 고정해 저장 결과를 같게 한다.
static void capture_g2d_crop_pin_caps(GstCaps *caps)
{
    gst_caps_set_simple(caps, "format", G_TYPE_STRING, "RGBx",
                        "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
}

// cap.subsampling(444/422/420)을 TurboJPEG 상수로 바꾼다 (#153). check_arg() 가 값을 걸러 주고,
// 그 밖의 값은 기본값으로 둔다. 기본값을 여기에 한 번 더 적지 않고 parser.h 의 정의를 따른다 (#160).
G_STATIC_ASSERT(DEFAULT_CAPTURE_SUBSAMPLING == 444 || DEFAULT_CAPTURE_SUBSAMPLING == 422 ||
                DEFAULT_CAPTURE_SUBSAMPLING == 420);
static int capture_subsampling_to_tjsamp(gint subsampling)
{
    switch (subsampling) {
    case 444: return TJSAMP_444;
    case 422: return TJSAMP_422;
    case 420: return TJSAMP_420;
    default:  return capture_subsampling_to_tjsamp(DEFAULT_CAPTURE_SUBSAMPLING);
    }
}

// #171: 카메라 YUY2 는 제한 범위(밝기 16~235, 색차 16~240) 값이다. JPEG(JFIF)는 YCbCr 을 전체 범위로
// 읽으므로 그대로 담으면 검정이 뜨고 채도가 낮아 보인다. G2D 경로(RGBx 로 바꾼 뒤 압축)와 같은 값이
// 되도록 평면으로 나누면서 넓힌다: 밝기 (Y-16)*255/219, 색차 (C-128)*255/224+128. 표 대신 고정소수
// (149/128, 146/128)로 곱해 반올림·포화하므로 NEON 경로가 16화소씩 같은 식을 쓴다. 이상값과의 차이는
// 1 이하이고, NEON 과 나머지 화소의 스칼라 결과는 비트까지 같다(test/run-capture-yuv-range-test.sh).
static inline guint8 capture_range_y(guint8 y)
{
    const gint t = ((y > 16 ? y - 16 : 0) * 149 + 64) >> 7;
    return (guint8)(t > 255 ? 255 : t);
}

static inline guint8 capture_range_c(guint8 c)
{
    gint t = ((c - 128) * 146 + 64) >> 7;   // 음수도 산술 자리이동(내림)이라 NEON 의 반올림 자리이동과 같다
    t = t < -128 ? -128 : (t > 127 ? 127 : t);
    return (guint8)(t + 128);
}

#ifdef __aarch64__
static inline uint8x16_t capture_range_y_q(uint8x16_t y)
{
    const uint8x16_t d = vqsubq_u8(y, vdupq_n_u8(16));
    const uint16x8_t lo = vmull_u8(vget_low_u8(d), vdup_n_u8(149));
    const uint16x8_t hi = vmull_high_u8(d, vdupq_n_u8(149));
    return vqrshrn_high_n_u16(vqrshrn_n_u16(lo, 7), hi, 7);
}

static inline uint8x16_t capture_range_c_q(uint8x16_t c)
{
    const uint8x16_t bias = vdupq_n_u8(128);
    int16x8_t lo = vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(c), vget_low_u8(bias)));
    int16x8_t hi = vreinterpretq_s16_u16(vsubl_high_u8(c, bias));
    lo = vrshrq_n_s16(vmulq_n_s16(lo, 146), 7);
    hi = vrshrq_n_s16(vmulq_n_s16(hi, 146), 7);
    const int8x16_t s = vqmovn_high_s16(vqmovn_s16(lo), hi);
    return veorq_u8(vreinterpretq_u8_s8(s), bias);   // s8 에 128 을 더한 u8
}
#endif

// #158: YUY2 한 줄을 밝기·색차 평면의 한 줄씩으로 푼다(cw = 한 줄의 색차 개수 = 폭 / 2).
// #171: 푸는 김에 값을 전체 범위로 넓힌다.
static inline void capture_yuy2_row(const guint8 *p, gint cw, guint8 *y, guint8 *u, guint8 *v)
{
    gint x = 0;
#ifdef __aarch64__
    for (; x + 16 <= cw; x += 16) {
        uint8x16x4_t q = vld4q_u8(p + 4 * x);   // 0 = 짝수 화소 Y, 1 = U, 2 = 홀수 화소 Y, 3 = V
        uint8x16x2_t yy = {{capture_range_y_q(q.val[0]), capture_range_y_q(q.val[2])}};
        vst2q_u8(y + 2 * x, yy);
        vst1q_u8(u + x, capture_range_c_q(q.val[1]));
        vst1q_u8(v + x, capture_range_c_q(q.val[3]));
    }
#endif
    for (; x < cw; x++) {
        y[2 * x] = capture_range_y(p[4 * x]);
        u[x] = capture_range_c(p[4 * x + 1]);
        y[2 * x + 1] = capture_range_y(p[4 * x + 2]);
        v[x] = capture_range_c(p[4 * x + 3]);
    }
}

// #158: YUY2 두 줄을 풀면서 색차는 두 줄의 반올림 평균으로 한 줄을 만든다(4:2:0).
// #171: 밝기는 화소마다, 색차는 평균을 낸 뒤 전체 범위로 넓힌다(식이 선형이라 순서는 결과를 바꾸지 않는다).
static inline void capture_yuy2_rows_420(const guint8 *p0, const guint8 *p1, gint cw,
                                         guint8 *y0, guint8 *y1, guint8 *u, guint8 *v)
{
    gint x = 0;
#ifdef __aarch64__
    for (; x + 16 <= cw; x += 16) {
        uint8x16x4_t a = vld4q_u8(p0 + 4 * x), b = vld4q_u8(p1 + 4 * x);
        uint8x16x2_t ya = {{capture_range_y_q(a.val[0]), capture_range_y_q(a.val[2])}};
        uint8x16x2_t yb = {{capture_range_y_q(b.val[0]), capture_range_y_q(b.val[2])}};
        vst2q_u8(y0 + 2 * x, ya);
        vst2q_u8(y1 + 2 * x, yb);
        vst1q_u8(u + x, capture_range_c_q(vrhaddq_u8(a.val[1], b.val[1])));
        vst1q_u8(v + x, capture_range_c_q(vrhaddq_u8(a.val[3], b.val[3])));
    }
#endif
    for (; x < cw; x++) {
        y0[2 * x] = capture_range_y(p0[4 * x]);
        y0[2 * x + 1] = capture_range_y(p0[4 * x + 2]);
        y1[2 * x] = capture_range_y(p1[4 * x]);
        y1[2 * x + 1] = capture_range_y(p1[4 * x + 2]);
        u[x] = capture_range_c((guint8)((p0[4 * x + 1] + p1[4 * x + 1] + 1) >> 1));
        v[x] = capture_range_c((guint8)((p0[4 * x + 3] + p1[4 * x + 3] + 1) >> 1));
    }
}

// #158: 직접 압축. 표본의 캡스는 RGB16 이지만 내용은 카메라의 YUY2(4:2:2) 그대로다 - G2D 는 이 채널
// 절반을 변환 없이 복사만 했다. Y·U·V 평면으로 나눠 tjCompressFromYUVPlanes 로 압축한다(RGB 변환 없음).
// 나누면서 제한 범위 값을 전체 범위로 넓힌다(#171, capture_range_y/capture_range_c).
// 화질과 DCT 선택은 compress_frame_to_jpeg 의 tjCompress2 와 같고, 반환 버퍼도 호출한 쪽이 tjFree 한다.
static unsigned char *compress_yuy2_to_jpeg(GstSample *sample, long *jpeg_size, CaptureData *info)
{
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstCaps *caps = gst_sample_get_caps(sample);
    GstVideoInfo vinfo;

    if (!buffer || !caps || !gst_video_info_from_caps(&vinfo, caps) ||
        GST_VIDEO_INFO_FORMAT(&vinfo) != GST_VIDEO_FORMAT_RGB16) {
        gchar *desc = caps ? gst_caps_to_string(caps) : NULL;
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d direct yuv: RGB16-labelled YUY2 sample expected, got %s",
              CAP_LOG_KEY, _FILE_, __LINE__, info->ch, desc ? desc : "(none)");
        g_free(desc);
        return NULL;
    }

    // 4:4:4 요청은 init 에서 4:2:2 로 바꿔 두었다(원본이 4:2:2 라 4:4:4 는 만들 수 없다).
    const int subsamp = info->subsamp;
    // G2D 출력 버퍼는 높이가 16의 배수로 채워져 있다(1080 -> 1088). 캡스의 높이만큼만 읽는다.
    const gint w = GST_VIDEO_INFO_WIDTH(&vinfo);
    const gint h = GST_VIDEO_INFO_HEIGHT(&vinfo);
    gsize offset = GST_VIDEO_INFO_PLANE_OFFSET(&vinfo, 0);
    gint stride = GST_VIDEO_INFO_PLANE_STRIDE(&vinfo, 0);
    GstVideoMeta *vm = gst_buffer_get_video_meta(buffer);
    if (vm) {
        offset = vm->offset[0];
        stride = vm->stride[0];
    }
    if ((subsamp != TJSAMP_422 && subsamp != TJSAMP_420) || w <= 0 || h <= 0 || (w % 2) != 0 ||
        (gint64)stride < (gint64)w * 2) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d direct yuv: unsupported frame %dx%d stride %d subsamp %d",
              CAP_LOG_KEY, _FILE_, __LINE__, info->ch, w, h, stride, subsamp);
        return NULL;
    }

    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to map buffer", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);
        return NULL;
    }

    // #152 와 같은 이유로, 읽을 마지막 줄의 끝까지가 버퍼 안에 있을 때만 압축한다.
    const gsize need = (gsize)stride * (gsize)(h - 1) + (gsize)w * 2;
    if (offset > map.size || map.size - offset < need) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d buffer too small for YUY2 %dx%d stride %d offset %zu: %zu",
              CAP_LOG_KEY, _FILE_, __LINE__, info->ch, w, h, stride, (size_t)offset, (size_t)map.size);
        gst_buffer_unmap(buffer, &map);
        return NULL;
    }

    // 평면은 라이브러리가 읽는 크기만큼 잡는다. 4:2:0 은 밝기 평면을 짝수 줄까지 읽으므로
    // 높이가 홀수면 채움 줄을 하나 둔다. 버퍼는 채널마다 하나를 다시 쓴다.
    const gboolean is420 = (subsamp == TJSAMP_420);
    const gint cw = w / 2;
    const gint yh = is420 ? h + (h & 1) : h;
    const gint chh = is420 ? (h + 1) / 2 : h;
    const gsize ysize = (gsize)w * (gsize)yh;
    const gsize csize = (gsize)cw * (gsize)chh;
    if (info->yuv_planes_size < ysize + 2 * csize) {
        g_free(info->yuv_planes);
        info->yuv_planes = (guint8 *)g_try_malloc(ysize + 2 * csize);
        info->yuv_planes_size = info->yuv_planes ? ysize + 2 * csize : 0;
        if (!info->yuv_planes) {
            __LOG(LOG_ERR, "[%s][%s:%d] ch%d direct yuv: plane buffer allocation failed (%zu bytes)",
                  CAP_LOG_KEY, _FILE_, __LINE__, info->ch, (size_t)(ysize + 2 * csize));
            gst_buffer_unmap(buffer, &map);
            return NULL;
        }
    }
    guint8 *py = info->yuv_planes;
    guint8 *pu = py + ysize;
    guint8 *pv = pu + csize;

    const guint8 *src = map.data + offset;
    if (!is420) {
        for (gint r = 0; r < h; r++)
            capture_yuy2_row(src + (gsize)r * stride, cw, py + (gsize)r * w, pu + (gsize)r * cw,
                             pv + (gsize)r * cw);
    } else {
        for (gint r = 0; r < h; r += 2) {
            const guint8 *p0 = src + (gsize)r * stride;
            guint8 *y0 = py + (gsize)r * w;
            guint8 *u = pu + (gsize)(r / 2) * cw;
            guint8 *v = pv + (gsize)(r / 2) * cw;
            if (r + 1 < h) {
                capture_yuy2_rows_420(p0, p0 + stride, cw, y0, y0 + w, u, v);
            } else {
                capture_yuy2_row(p0, cw, y0, u, v);
                memcpy(y0 + w, y0, w);   // 홀수 높이의 채움 줄
            }
        }
    }
    gst_buffer_unmap(buffer, &map);

    if (!init_compressor(info)) {
        return NULL;
    }

    unsigned char *jpeg_buf = NULL;
    const unsigned char *planes[3] = {py, pu, pv};
    const int strides[3] = {w, cw, cw};
    int ret = tjCompressFromYUVPlanes(info->tjCompressor, planes, w, strides, h, subsamp,
                                      &jpeg_buf, (unsigned long *)jpeg_size, info->quality,
                                      TJFLAG_FASTDCT);
    if (ret != 0) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d JPEG compression failed: %s", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, tjGetErrorStr());
        if (jpeg_buf) tjFree(jpeg_buf);
        return NULL;
    }

    return jpeg_buf;
}

unsigned char *compress_frame_to_jpeg(GstSample *sample, long *jpeg_size, CaptureData *info) {
    // #158: 직접 압축 구성은 RGBx 가 아니라 G2D 가 복사한 YUY2 를 받는다.
    if (info->direct_yuv) return compress_yuy2_to_jpeg(sample, jpeg_size, info);
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstCaps *caps = gst_sample_get_caps(sample);
    GstStructure *s = gst_caps_get_structure(caps, 0);

    int width, height;
    const gchar *format;

    gst_structure_get_int(s, "width", &width);
    gst_structure_get_int(s, "height", &height);
    format = gst_structure_get_string(s, "format");
    //__LOG(LOG_NOTICE, "[%s][%s:%d] format: %s, width: %d, height: %d", CAP_LOG_KEY, _FILE_, __LINE__, format, width, height);
    if (g_strcmp0(format, "RGBx") != 0) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d Only RGB format supported here. Current format: %s", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, format);
        return NULL;
    }

    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to map buffer", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);
        return NULL;
    }

    // #152: 선언된 캡스와 실제 버퍼가 어긋나면 tjCompress2 가 버퍼 밖을 읽는다.
    // RGBx 한 장(width*4*height)보다 작은 버퍼는 압축하지 않는다.
    if (map.size < (gsize)width * 4 * (gsize)height) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d buffer too small for RGBx %dx%d: %zu < %zu",
              CAP_LOG_KEY, _FILE_, __LINE__, info->ch, width, height, (size_t)map.size,
              (size_t)width * 4 * (size_t)height);
        gst_buffer_unmap(buffer, &map);
        return NULL;
    }

    if (!init_compressor(info)) {
        gst_buffer_unmap(buffer, &map);
        return NULL;
    }

    unsigned char *jpeg_buf = NULL;
    int pixel_format = TJPF_RGBX;
    int jpeg_quality = info->quality; // 1~100
    int subsamp = info->subsamp; // TJSAMP_444 / TJSAMP_422 / TJSAMP_420

    //__LOG(LOG_NOTICE, "[%s][%s:%d] tjCompress2", CAP_LOG_KEY, _FILE_, __LINE__);
    int ret = tjCompress2(
        info->tjCompressor,
        map.data, width, width*4, height, pixel_format,
        &jpeg_buf, (unsigned long *)jpeg_size,
        subsamp, jpeg_quality,
        TJFLAG_FASTDCT
    );
    //__LOG(LOG_NOTICE, "[%s][%s:%d] gst_buffer_unmap", CAP_LOG_KEY, _FILE_, __LINE__);
    gst_buffer_unmap(buffer, &map);

    if (ret != 0) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d JPEG compression failed: %s", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, tjGetErrorStr());
        if (jpeg_buf) tjFree(jpeg_buf);
        return NULL;
    }

    return jpeg_buf;
}

// Async capture task structure
struct _AsyncCaptureTask {
    GstSample *sample;
    CaptureData *info;
    gchar *file_path;
    gint capture_index;

    // Timing from sample
    GstClockTime pts;
    GstClockTime running_time;

    // Linked Request
    std::shared_ptr<CaptureRequest> request;

    gboolean g2d_zero_copy;   // sample 이 G2D 풀 버퍼를 그대로 쥐고 있다 (#156)
};

// #156: 작업이 쥔 표본을 놓는다. 복사 없이 넘긴 G2D 표본이었으면 "쥐고 있음" 표시도 지운다.
// 작업을 버리는 자리는 모두 이 함수를 쓴다. 표시가 남으면 그 채널은 이후 모든 프레임을 복사한다.
static void capture_task_release_sample(AsyncCaptureTask *task)
{
    if (!task) return;
    if (task->sample) {
        gst_sample_unref(task->sample);
        task->sample = NULL;
    }
    if (task->g2d_zero_copy && task->info) {
        g_atomic_int_set(&task->info->g2d_zc_busy, 0);
        task->g2d_zero_copy = FALSE;
    }
}

// #156: G2D 가 잘라낸 표본을 작업에 넘기기 전에 부른다.
//   G2D 출력 풀은 작다(이 BSP 에서 3개). 압축이 밀려 앞 표본을 작업이 아직 쥐고 있는데 다음 표본도
//   그대로 넘기면 풀이 바닥나 G2D 가 멈추고, 그동안 녹화와 같이 쓰는 묶음 버퍼가 캡처 쪽에 쌓여
//   녹화 입력이 캡처 압축 속도로 떨어진다(보드에서 30fps -> 18fps 로 확인).
//   그래서 앞 표본이 살아 있으면 이 표본은 일반 메모리로 복사하고 G2D 버퍼를 바로 놓는다.
//   밀리지 않을 때는 복사가 없고, 밀릴 때는 videocrop 경로처럼 대기열(queue_size)까지 쌓인 뒤 버려진다.
//   appsink 는 표본 객체 하나를 다시 쓰므로(1.18) 표본에 해제 알림을 다는 방식은 쓸 수 없다.
//   반환: 작업에 넘길 표본. *zero_copy 가 TRUE 면 복사 없이 넘긴 것이고, 놓을 때 표시를 지워야 한다.
static GstSample *capture_g2d_detach_if_busy(CaptureData *info, GstSample *sample, gboolean *zero_copy)
{
    *zero_copy = FALSE;
    if (g_atomic_int_compare_and_exchange(&info->g2d_zc_busy, 0, 1)) {
        *zero_copy = TRUE;
        return sample;
    }

    GstBuffer *src = gst_sample_get_buffer(sample);
    GstBuffer *copy = src ? gst_buffer_copy_deep(src) : NULL;
    if (!copy) {
        return sample;   // 복사 실패: 풀 버퍼를 쥔 채로 넘긴다
    }
    GstSample *detached = gst_sample_new(copy, gst_sample_get_caps(sample), gst_sample_get_segment(sample), NULL);
    gst_buffer_unref(copy);
    gst_sample_unref(sample);
    return detached;
}

// #156: 요청이 끝날 때(완료 또는 시간 초과) 복사 집계를 남긴다.
//   요청마다의 숫자는 DEBUG 다(배포 로그 수준은 NOTICE 라 장비에서는 보이지 않는다).
//   운영자가 볼 줄은 상태가 바뀔 때만 한 번 남긴다: 요청의 절반 넘게 복사했으면 "밀림", 아니면 "따라감".
//   완료는 압축 스레드에서, 시간 초과는 다른 스레드에서 부르므로 마지막으로 알린 상태는 채널마다 원자적으로 둔다.
static void capture_g2d_report_request(CaptureData *info, CaptureRequest *req)
{
    if (!info || !req || !info->g2d_out) return;

    const gint zero_copy = (gint)req->g2dZeroCopyCnt.load();
    const gint copied = (gint)req->g2dCopyCnt.load();
    __LOG(LOG_DEBUG, "[%s][%s:%d] ch%d g2d crop samples: zero-copy %d, copied %d",
          CAP_LOG_KEY, _FILE_, __LINE__, info->ch, zero_copy, copied);

    const gint behind = (copied > zero_copy) ? 1 : 0;
    if (!g_atomic_int_compare_and_exchange(&info->g2d_behind_reported, behind ? 0 : 1, behind)) {
        return;   // 알린 상태와 같다
    }
    if (behind) {
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture compression fell behind the frame rate: g2d crop samples are being copied (zero-copy %d, copied %d in this request)",
              CAP_LOG_KEY, _FILE_, __LINE__, info->ch, zero_copy, copied);
    } else {
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture compression keeps up again: g2d crop samples pass without a copy (zero-copy %d, copied %d in this request)",
              CAP_LOG_KEY, _FILE_, __LINE__, info->ch, zero_copy, copied);
    }
}

// Forward declarations for buffered capture helpers
static void clear_buffering_buffers(CaptureData *info);
static gpointer buffering_feeder_thread(gpointer user_data);

static GstClockTime get_pipeline_running_time()
{
    if (!pipeline) return GST_CLOCK_TIME_NONE;
    GstClock *clock = gst_element_get_clock(pipeline);
    if (!clock) return GST_CLOCK_TIME_NONE;

    GstClockTime now = gst_clock_get_time(clock);
    gst_object_unref(clock);

    GstClockTime base = gst_element_get_base_time(pipeline);
    if (now <= base) return 0;
    return now - base;
}

// Callback data for idle handler
typedef struct {
    CaptureCompleteCallback callback;
    guint8 ch;
    gint completed_count;
    gpointer user_data;
} CallbackIdleData;

// Idle callback to invoke completion callback in main thread
static gboolean invoke_complete_callback_idle(gpointer user_data)
{
    CallbackIdleData *data = (CallbackIdleData *)user_data;
    if(data && data->callback) {
        data->callback(data->ch, data->completed_count, data->user_data);
    }
    g_free(data);
    return G_SOURCE_REMOVE;  // One-time callback
}

// Global timeout callback wrapper
static gboolean timeout_check_func(gpointer user_data)
{
    CaptureBin *bin = (CaptureBin *)user_data;
    return bin->checkTimeout();
}

// Worker thread for async file I/O
static gpointer capture_worker_thread(gpointer user_data)
{
    CaptureData *info = (CaptureData *)user_data;

    __LOG(LOG_INFO, "[%s][%s:%d] ch%d worker thread started", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);

    while(info->worker_running.load() || g_async_queue_length(info->task_queue) > 0)
    {
        // Wait for task with 100ms timeout
        AsyncCaptureTask *task = (AsyncCaptureTask *)g_async_queue_timeout_pop(info->task_queue, 100000);
        if(!task) continue;

        if (task->request && task->request->timed_out.load()) {
            capture_task_release_sample(task);
            if (task->file_path) g_free(task->file_path);
            g_free(task);
            continue;
        }

        GstBuffer *buffer = NULL;
        FILE *fp = NULL;
        GstMapInfo map;
        gboolean success = FALSE;
        gsize written_bytes = 0;

        do {
            if(task->info->enc_type == CAP_ENC_TURBO)
            {
                long jpeg_size = 0;
                unsigned char *jpeg_buf = compress_frame_to_jpeg(task->sample, &jpeg_size, task->info);
                if(jpeg_buf && jpeg_size > 0) {
                    fp = fopen(task->file_path, "wb");
                    if(fp) {
                        written_bytes = fwrite(jpeg_buf, 1, jpeg_size, fp);
                        fclose(fp);
                        success = (written_bytes == (gsize)jpeg_size);
                        if (success) {
                            __LOG(LOG_INFO, "[%s][%s:%d] ch%d Saved JPEG to %s (%ld bytes)", CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, task->file_path, jpeg_size);
                        } else {
                            __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to write complete file %s (%zu/%ld bytes written)",
                                  CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, task->file_path, (size_t)written_bytes, jpeg_size);
                        }
                    }
                    else {
                        __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to open file %s for writing", CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, task->file_path);
                    }
                    tjFree(jpeg_buf);
                }
                else {
                    __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed jpeg_size : %ld", CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, jpeg_size);
                }
            }
            else
            {
                buffer = gst_sample_get_buffer(task->sample);
                if(!buffer) {
                    __LOG(LOG_ERR, "[%s][%s:%d] ch%d buffer cannot get from sample", CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch);
                    break;
                }

                if(!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                    __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to map buffer", CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch);
                    break;
                }

                fp = fopen(task->file_path, "wb");
                if(fp) {
                    written_bytes = fwrite(map.data, 1, map.size, fp);
                    fclose(fp);
                    success = (written_bytes == map.size);
                    if (!success) {
                        __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to write complete file %s (%zu/%zu bytes written)",
                              CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, task->file_path, (size_t)written_bytes, (size_t)map.size);
                    }
                }
                else {
                    __LOG(LOG_ERR, "[%s][%s:%d] ch%d Failed to open file %s for writing", CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, task->file_path);
                }
                gst_buffer_unmap(buffer, &map);
            }
        } while(0);

        // Per-file completion logging (keep it lightweight):
        // - Always log the first file of the request
        // - Log the last file when we know maxCnt
        if (success && task->request) {
            const gint last_index = task->request->maxCnt - 1;
            if (task->capture_index == 0 || (last_index >= 0 && task->capture_index == last_index)) {
                __LOG(LOG_INFO, "[%s][%s:%d] ch%d Saved frame idx=%d/%d: %s (%zu bytes)",
                      CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch,
                      task->capture_index, task->request->maxCnt, task->file_path, (size_t)written_bytes);
            }

            if (task->info->debug) {
                GstClockTime pts = task->pts;
                GstClockTime rt = task->running_time;
                GstClockTime delta = GST_CLOCK_TIME_NONE;
                GstClockTime latency = GST_CLOCK_TIME_NONE;

                if (GST_CLOCK_TIME_IS_VALID(pts) && GST_CLOCK_TIME_IS_VALID(task->info->last_saved_pts)) {
                    if (pts >= task->info->last_saved_pts) {
                        delta = pts - task->info->last_saved_pts;
                    }
                }
                if (GST_CLOCK_TIME_IS_VALID(rt) && GST_CLOCK_TIME_IS_VALID(pts)) {
                    if (rt >= pts) {
                        latency = rt - pts;
                    } else {
                        latency = 0;
                    }
                }

                __LOG(LOG_NOTICE,
                      "[%s][%s:%d] ch%d CAP sample: idx=%d/%d pts=%" GST_TIME_FORMAT " delta=%" GST_TIME_FORMAT " pipe=%" GST_TIME_FORMAT,
                      CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch,
                      task->capture_index, task->request->maxCnt,
                      GST_TIME_ARGS(pts), GST_TIME_ARGS(delta), GST_TIME_ARGS(latency));

                if (GST_CLOCK_TIME_IS_VALID(pts)) {
                    task->info->last_saved_pts = pts;
                }
            }
        }

        // Increment counter only after successful write (atomic operation)
        if(success && task->request) {
            // Increment WRITTEN count in request
            gint new_count = g_atomic_int_add(&task->request->captureCnt, 1) + 1;

            // Check if all captures for this request are complete
            if(new_count >= task->request->maxCnt) {
                gint64 elapsed_ms = (g_get_monotonic_time() - task->request->startTime) / 1000;
                // Atomic compare-and-swap to prevent double callback (timeout vs completion race)
                bool expected = false;
                if (task->request->responseSent.compare_exchange_strong(expected, true) &&
                    task->info->complete_callback) {
                    CallbackIdleData *cb_data = g_new0(CallbackIdleData, 1);
                    cb_data->callback = task->info->complete_callback;
                    cb_data->ch = task->info->ch;
                    cb_data->completed_count = new_count;
                    cb_data->user_data = task->request->userData; // Pass request context

                    g_idle_add(invoke_complete_callback_idle, cb_data);
                    __LOG(LOG_INFO, "[%s][%s:%d] ch%d capture complete callback triggered (%d/%d)",
                          CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, new_count, task->request->maxCnt);
                }

                __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d Capture request DONE: %s (written %d/%d, dropped %d, elapsed %ld ms)",
                      CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch,
                      task->request->filePath ? task->request->filePath : "(null)",
                      new_count, task->request->maxCnt, (gint)task->request->droppedCnt.load(), elapsed_ms);
                capture_g2d_report_request(task->info, task->request.get());

                // Start buffered collection for next pending request (PNG only)
                {
                    std::lock_guard<std::mutex> lock(*task->info->queue_mutex);
                    if (task->info->enc_type == CAP_ENC_PNG &&
                        !task->info->buffering_active &&
                        !task->info->current_request &&
                        task->info->request_queue &&
                        !task->info->request_queue->empty()) {
                        std::shared_ptr<CaptureRequest> next = task->info->request_queue->front();
                        clear_buffering_buffers(task->info);
                        task->info->buffering_active = TRUE;
                        task->info->buffering_req = next;
                        task->info->buffering_first_pts = GST_CLOCK_TIME_NONE;
                        task->info->buffering_next_pts = GST_CLOCK_TIME_NONE;
                        task->info->buffering_period = (task->info->fps > 0) ? (GST_SECOND / task->info->fps) : (GST_SECOND / 1);
                        if (task->info->valve) {
                            g_object_set(task->info->valve, "drop", FALSE, NULL);
                        }
                        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d buffered capture enabled for next request: fps=%d cnt=%d",
                              CAP_LOG_KEY, _FILE_, __LINE__, task->info->ch, task->info->fps, next->maxCnt);
                    }
                }

                // Request object managed by shared_ptr, will be deleted when last reference gone
            }
        }

        // Cleanup
        capture_task_release_sample(task);
        if(task->file_path) g_free(task->file_path);
        g_free(task);
    }

    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d worker thread stopped", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);
    return NULL;
}

static void clear_buffering_buffers(CaptureData *info)
{
    if (!info) return;
    for (auto *b : info->buffering_buffers) {
        if (b) gst_buffer_unref(b);
    }
    info->buffering_buffers.clear();
}

static gpointer buffering_feeder_thread(gpointer user_data)
{
    CaptureData *info = (CaptureData *)user_data;
    if (!info) return NULL;

    while (info->buffering_feeder_running.load()) {
        GstBuffer *buf = NULL;
        {
            std::lock_guard<std::mutex> lock(*info->queue_mutex);
            if (info->buffering_buffers.empty()) {
                break;
            }
            buf = info->buffering_buffers.front();
            info->buffering_buffers.pop_front();
        }

        GstFlowReturn ret;
        g_signal_emit_by_name(info->appsrc, "push-buffer", buf, &ret);
        if (ret != GST_FLOW_OK) {
            __LOG(LOG_ERR, "[%s][%s:%d] ch%d buffered push-buffer failed: %d", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, ret);
            // On failure, appsrc may not have taken ownership.
            gst_buffer_unref(buf);
            break;
        }
    }

    // Cleanup any remaining buffers (if we bailed early)
    {
        std::lock_guard<std::mutex> lock(*info->queue_mutex);
        clear_buffering_buffers(info);
        info->buffering_req = nullptr;
    }

    info->buffering_feeder_running.store(false);
    return NULL;
}

static inline void tiny_sleep_ns(long ns) {
    struct timespec ts; ts.tv_sec = ns / 1000000000L; ts.tv_nsec = ns % 1000000000L;
    nanosleep(&ts, NULL);
}

static bool is_safe_prefix(const gchar *prefix)
{
    if (!prefix) return true;
    if (strstr(prefix, "..") != NULL) return false;
    if (strchr(prefix, '/') != NULL || strchr(prefix, '\\') != NULL) return false;
    return true;
}

static gchar *build_capture_base_dir()
{
    // If capture.dir is provided, it must be an absolute path.
    if (cmdArg.cap.dir && cmdArg.cap.dir[0] == '/') {
        return g_strdup(cmdArg.cap.dir);
    }
    return g_strdup_printf("%s/%s", cmdArg.mntDir, cmdArg.cap.path);
}

static void eos_callback(GstAppSink *appsink, gpointer user_data) 
{
    CaptureData *info = (CaptureData *)user_data;

    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d %s", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, __FUNCTION__);
    is_interrupted = TRUE;
}

// #152: 한 묶음에서 한 채널만 켠 구성(비-crop)은 영상 경로가 화소 형식을 고정하지 않는다
// (videoBin 의 비-crop 캡스에는 format 이 없고 변환 요소도 없다). 그래서 appsrc 가 선언할
// 캡스를 실제로 들어온 스트림에서 가져온다. framerate 만 캡처 fps 로 둔다 - 뒤의
// capsfilter 가 그 값을 요구한다. crop 구성은 init 에서 정한 캡스를 그대로 쓴다.
// 첫 버퍼를 appsrc 에 넣기 전에 한 번만 한다(init 이 다시 불리면 다시 한다).
// #158: 직접 압축 구성은 crop 이지만 변환 앞의 카메라 프레임(YUY2, 2배 폭)을 받으므로 여기서 캡스를 정한다.
// G2D 는 YUV 를 내보내지 못하므로 같은 크기의 16비트 RGB(RGB16)라고 알려 변환 없이 이 채널 절반을
// 복사만 하게 한다. 색 정보(colorimetry)는 YUV 의 것이라 RGB 캡스와 맞지 않아 뺀다.
static void capture_sync_src_caps(CaptureData *cd, GstCaps *real)
{
    if (!cd || (cd->crop_en && !cd->direct_yuv && !cd->g2d_copy) || !cd->appsrc || !real) return;
    if (g_atomic_int_get(&cd->src_caps_set)) return;

    GstCaps *caps = gst_caps_copy(real);
    gst_caps_set_simple(caps, "framerate", GST_TYPE_FRACTION, cd->fps, 1, NULL);
    if (cd->direct_yuv) {
        const gchar *real_format = gst_structure_get_string(gst_caps_get_structure(caps, 0), "format");
        if (g_strcmp0(real_format, "YUY2") != 0)
            __LOG(LOG_ERR, "[%s][%s:%d] ch%d direct yuv: the camera stream is %s, not YUY2 - saved pictures will be wrong",
                  CAP_LOG_KEY, _FILE_, __LINE__, cd->ch, real_format ? real_format : "(none)");
        gst_caps_set_simple(caps, "format", G_TYPE_STRING, "RGB16", NULL);
        gst_structure_remove_field(gst_caps_get_structure(caps, 0), "colorimetry");
    } else if (cd->g2d_copy) {
        // #168: 영상 묶음의 G2D 가 카메라 YUY2 를 RGB16 표기로 복사만 했다. 표기를 YUY2 로 되돌리면 캡처 G2D 가
        // 지금까지 묶음 단계가 하던 YUY2 -> RGBx 변환을 이 채널 절반에만 한다. 나머지 필드(크기·색 정보)는 스트림 것을 그대로 쓴다.
        const gchar *real_format = gst_structure_get_string(gst_caps_get_structure(caps, 0), "format");
        if (g_strcmp0(real_format, "RGB16") != 0)
            __LOG(LOG_ERR, "[%s][%s:%d] ch%d g2d copy: the stream is %s, not YUY2 labelled RGB16 - saved pictures will be wrong",
                  CAP_LOG_KEY, _FILE_, __LINE__, cd->ch, real_format ? real_format : "(none)");
        gst_caps_set_simple(caps, "format", G_TYPE_STRING, "YUY2", NULL);
    }
    gst_app_src_set_caps(GST_APP_SRC(cd->appsrc), caps);
    gchar *desc = gst_caps_to_string(caps);
    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture src caps follow the stream: %s",
          CAP_LOG_KEY, _FILE_, __LINE__, cd->ch, desc ? desc : "(null)");
    g_free(desc);
    gst_caps_unref(caps);
    g_atomic_int_set(&cd->src_caps_set, 1);
}

static GstFlowReturn on_new_sample_from_sink(GstElement *sink, gpointer userData)
{
    GstSample *sample;
    GstBuffer *buffer;
    GstFlowReturn ret;
    CaptureData *info = (CaptureData *)userData;

    /* appsink1에서 샘플 가져오기 */
    g_signal_emit_by_name(sink, "pull-sample", &sample);
    if (!sample) {
        return GST_FLOW_ERROR;
    }
    
    // We trust the valve. If we got a sample, we forward it.
    // Removed legacy mode and count check.

    buffer = gst_sample_get_buffer(sample);
    if (!buffer) {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d buffer cannot get from sample", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);
        gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }
    
    // #152: 버퍼링 분기를 포함해 어느 경로로든 appsrc 에 넣기 전에 캡스를 맞춘다.
    capture_sync_src_caps(info, gst_sample_get_caps(sample));

    // Buffered capture mode for PNG:
    // - Collect buffers first at a fixed PTS cadence (1/fps)
    // - Then feed them to appsrc later (encode/write can be slow without affecting PTS spacing)
    if (info->buffering_active && info->buffering_req) {
        GstClockTime pts = GST_BUFFER_PTS(buffer);
        gboolean fallback_to_streaming = FALSE;
        bool accept = false;
        {
            std::lock_guard<std::mutex> lock(*info->queue_mutex);

            if (info->buffering_period == 0) {
                // fps may be invalid; avoid division by zero
                info->buffering_period = (info->fps > 0) ? (GST_SECOND / info->fps) : (GST_SECOND / 1);
            }

            if (!GST_CLOCK_TIME_IS_VALID(info->buffering_first_pts) && GST_CLOCK_TIME_IS_VALID(pts)) {
                info->buffering_first_pts = pts;
                info->buffering_next_pts = pts;
            }

            if (!GST_CLOCK_TIME_IS_VALID(pts)) {
                // No timestamp; accept until we reach count
                accept = true;
            } else if (!GST_CLOCK_TIME_IS_VALID(info->buffering_next_pts)) {
                accept = true;
                info->buffering_next_pts = pts;
            } else if (pts + (info->buffering_period / 10) >= info->buffering_next_pts) {
                // Allow small jitter tolerance (10% of period)
                accept = true;
            }

            if (accept) {
                // IMPORTANT: Do NOT keep references to upstream buffers here.
                // v4l2src often uses a small buffer pool; holding GstBuffer refs can
                // starve the pool and trip the upstream watchdog.
                GstBuffer *stored = gst_buffer_copy_deep(buffer);
                if (!stored) {
                    // Fallback to manual copy
                    GstMapInfo map;
                    if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                        stored = gst_buffer_new_allocate(NULL, map.size, NULL);
                        if (stored) {
                            gst_buffer_fill(stored, 0, map.data, map.size);
                            GST_BUFFER_PTS(stored) = pts;
                            GST_BUFFER_DTS(stored) = GST_BUFFER_DTS(buffer);
                            GST_BUFFER_DURATION(stored) = GST_BUFFER_DURATION(buffer);
                        }
                        gst_buffer_unmap(buffer, &map);
                    }
                }

                if (!stored) {
                    __LOG(LOG_ERR, "[%s][%s:%d] ch%d buffered copy failed; disabling buffering", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);
                    info->buffering_active = FALSE;
                    info->buffering_req = nullptr;
                    clear_buffering_buffers(info);
                    fallback_to_streaming = TRUE;
                } else {
                    info->buffering_buffers.push_back(stored);
                }
                if (GST_CLOCK_TIME_IS_VALID(pts)) {
                    info->buffering_next_pts = pts + info->buffering_period;
                }

                if ((gint)info->buffering_buffers.size() >= info->buffering_req->maxCnt) {
                    // Done collecting. Stop upstream flow and start feeding encoder.
                    info->buffering_active = FALSE;
                    if (info->valve) {
                        g_object_set(info->valve, "drop", TRUE, NULL);
                    }

                    if (!info->buffering_feeder_running.load()) {
                        info->buffering_feeder_running.store(true);
                        info->buffering_feeder_thread = g_thread_new("cap-buffer-feed", buffering_feeder_thread, info);
                        __LOG(LOG_INFO, "[%s][%s:%d] ch%d buffered capture: collected %d frames, start feeding", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, info->buffering_req->maxCnt);
                    }
                }
            }
        }

        if (fallback_to_streaming) {
            // Keep streaming behavior for this buffer so capture remains functional.
            GstBuffer *b2 = gst_buffer_ref(buffer);
            g_signal_emit_by_name(info->appsrc, "push-buffer", b2, &ret);
            if (ret != GST_FLOW_OK) {
                __LOG(LOG_ERR, "[%s][%s:%d] ch%d Error pushing buffer to appsrc: %d", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, ret);
            }
        }

        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    // [Crash 방지] appsrc 또는 필수 컴포넌트가 NULL이면 즉시 리턴
    if (!info || !info->appsrc) {
        if (sample) gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }

    // Default behavior: forward every sample to appsrc
    g_signal_emit_by_name(info->appsrc, "push-buffer", buffer, &ret);
    if (ret != GST_FLOW_OK)
    {
        __LOG(LOG_ERR, "[%s][%s:%d] ch%d Error pushing buffer to appsrc: %d", CAP_LOG_KEY, _FILE_, __LINE__, info->ch, ret);
        gst_sample_unref(sample);
        return ret;
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

static GstFlowReturn on_new_sample_to_file(GstElement *sink, gpointer userData)
{
    CaptureData *info = (CaptureData *)userData;
    GstSample *sample = NULL;
    const gint queue_limit = (cmdArg.cap.queue_size > 0) ? cmdArg.cap.queue_size : DEFAULT_CAPTURE_QUEUE_SIZE;

    sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
    if(!sample) {
        return GST_FLOW_ERROR;
    }

    // [Crash 방지] 유효하지 않은 데이터 접근 차단
    if (!info || !info->queue_mutex) {
        if (sample) gst_sample_unref(sample);
        return GST_FLOW_ERROR;
    }

    // #156: 앞 표본이 아직 처리 중이면 G2D 버퍼를 놓고 복사본을 넘긴다. 복사는 잠금 밖에서 한다.
    gboolean g2d_zero_copy = FALSE;
    gboolean g2d_copied = FALSE;
    if (info->g2d_out) {
        GstSample *pulled = sample;
        sample = capture_g2d_detach_if_busy(info, sample, &g2d_zero_copy);
        g2d_copied = (sample != pulled);
    }

    bool should_drop = false;
    const gchar *drop_reason = NULL;
    std::shared_ptr<CaptureRequest> req;
    AsyncCaptureTask *task = NULL;

    {
        // Use lock_guard for exception safety (RAII pattern)
        std::lock_guard<std::mutex> lock(*info->queue_mutex);

        // If no current request, try to pop one
        if (!info->current_request) {
            if (!info->request_queue->empty()) {
                info->current_request = info->request_queue->front();
                info->request_queue->pop_front();

                // Reset pushed count for new request
                g_atomic_int_set(&info->captureCnt_, 0);
                info->push_index.store(0);
                info->last_saved_pts = GST_CLOCK_TIME_NONE;

                __LOG(LOG_INFO, "[%s][%s:%d] ch%d Starting new request: %s (max: %d)",
                      CAP_LOG_KEY, _FILE_, __LINE__, info->ch, info->current_request->filePath, info->current_request->maxCnt);
            }
        }

        if (!info->current_request) {
            // Double check if queue is truly empty and close valve if open
            if (info->valve) {
                 g_object_set(info->valve, "drop", TRUE, NULL);
            }
            should_drop = true;
            drop_reason = "no-request";
        } else {
            req = info->current_request;

            // Check queue size limit (prevent memory overflow)
            gint queue_length = g_async_queue_length(info->task_queue);
            if(queue_length > queue_limit) {
                should_drop = true;
                drop_reason = "queue-full";
                req->droppedCnt.fetch_add(1);
            } else {
                // Create async task (transfer ownership of sample to task)
                task = g_new0(AsyncCaptureTask, 1);
                task->sample = sample;
                task->info = info;
                task->request = req; // Link to request
                task->g2d_zero_copy = g2d_zero_copy;
                if (g2d_zero_copy) req->g2dZeroCopyCnt.fetch_add(1);
                else if (g2d_copied) req->g2dCopyCnt.fetch_add(1);

                // Capture sample timestamps for debug/metrics
                task->running_time = get_pipeline_running_time();
                {
                    GstBuffer *b = gst_sample_get_buffer(sample);
                    task->pts = b ? GST_BUFFER_PTS(b) : GST_CLOCK_TIME_NONE;
                }

                // Use push_index which is incremented atomically at push time
                task->capture_index = info->push_index.fetch_add(1);

                // Generate file path for this specific frame
                task->file_path = g_strdup_printf("%s_%d.%s", req->filePath, task->capture_index, info->extention);

                // Push to async queue (non-blocking, fast return)
                g_async_queue_push(info->task_queue, task);

                // Increment pushed count
                gint new_pushed_cnt = g_atomic_int_add(&info->captureCnt_, 1) + 1;

                // [instant-snapshot] Measure command->first-frame latency (the phase-wait
                // component this optimization targets). capture_index 0 == first frame.
                // Debug-gated (like the DROP log below): this is a diagnostic metric, so it
                // must not add a per-request NOTICE -- nor lengthen the queue_mutex hold on a
                // blocking log sink -- on the default path, including when the feature is off.
                if (info->debug && task->capture_index == 0 && req->startTime > 0) {
                    gint64 first_ms = (g_get_monotonic_time() - req->startTime) / 1000;
                    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d first-frame latency: %ld ms (cmd->first sink)",
                          CAP_LOG_KEY, _FILE_, __LINE__, info->ch, (long)first_ms);
                }

                // Check if we have pushed enough frames for the current request
                if (new_pushed_cnt >= req->maxCnt) {
                    // Current request pushed completely. Release ownership.
                    info->current_request = nullptr;

                    // If no more requests in queue, close the valve to save CPU
                    if (info->request_queue->empty() && info->valve) {
                         g_object_set(info->valve, "drop", TRUE, NULL);
                         __LOG(LOG_INFO, "[%s][%s:%d] ch%d Queue empty, closing valve", CAP_LOG_KEY, _FILE_, __LINE__, info->ch);
                    }

                    __LOG(LOG_INFO, "[%s][%s:%d] ch%d Request pushed completely: %s",
                          CAP_LOG_KEY, _FILE_, __LINE__, info->ch, req->filePath);
                }
            }
        }
    } // lock_guard automatically releases mutex here

    if (should_drop) {
        // Drop logging: only when debug is enabled, and throttle to avoid spam.
        // Note: "no-request" drops are expected when not capturing (valve should be closed);
        // treat them as normal and do not warn.
        if (info->debug && drop_reason && g_strcmp0(drop_reason, "no-request") != 0) {
            gint64 now_us = g_get_monotonic_time();
            if (info->last_drop_log_us == 0 || (now_us - info->last_drop_log_us) >= 1000000) {
                info->last_drop_log_us = now_us;

                GstClockTime pts = GST_CLOCK_TIME_NONE;
                GstClockTime rt = get_pipeline_running_time();
                GstClockTime pipe_latency = GST_CLOCK_TIME_NONE;
                {
                    GstBuffer *b = gst_sample_get_buffer(sample);
                    pts = b ? GST_BUFFER_PTS(b) : GST_CLOCK_TIME_NONE;
                    if (GST_CLOCK_TIME_IS_VALID(rt) && GST_CLOCK_TIME_IS_VALID(pts)) {
                        pipe_latency = (rt >= pts) ? (rt - pts) : 0;
                    }
                }

                gint qlen = -1;
                if (info->task_queue) {
                    qlen = g_async_queue_length(info->task_queue);
                }
                gint pushed = g_atomic_int_get(&info->captureCnt_);
                gint dropped_req = req ? (gint)req->droppedCnt.load() : 0;
                gint maxcnt = req ? req->maxCnt : 0;

                __LOG(LOG_WARNING,
                      "[%s][%s:%d] ch%d DROP(%s): pts=%" GST_TIME_FORMAT " pipe=%" GST_TIME_FORMAT " q=%d/%d pushed=%d/%d dropped=%d",
                      CAP_LOG_KEY, _FILE_, __LINE__, info->ch,
                      drop_reason ? drop_reason : "unknown",
                      GST_TIME_ARGS(pts), GST_TIME_ARGS(pipe_latency),
                      qlen, queue_limit, pushed, maxcnt, dropped_req);
            }
        }
        gst_sample_unref(sample);
        if (g2d_zero_copy) g_atomic_int_set(&info->g2d_zc_busy, 0);   // 작업에 넘기지 않았다
    }

    return GST_FLOW_OK;
}

void CaptureBin::setAppsrc(GstElement *appsrc)
{
    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d %s", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, __FUNCTION__);

    if(appsrc == NULL) __LOG(LOG_ERR, "[%s][%s:%d] ch%d %s : appsrc is NULL!", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, __FUNCTION__);

    captureData.appsrc = appsrc;

    return;
}

GstState CaptureBin::getState()
{
    GstState state;
    gst_element_get_state(be.bin, &state, NULL, GST_CLOCK_TIME_NONE);

    return state;
}

GstStateChangeReturn CaptureBin::setState(GstState state)
{
    //gst_element_set_state(be.sink, state);
    //gst_element_set_state(be.convert, state);
    //gst_element_set_state(be.crop, state);
    //gst_element_set_state(be.queue, state);
    
    return gst_element_set_state(be.bin, state);
    //return gst_element_change_state(be.bin, GST_STATE_CHANGE_PLAYING_TO_PAUSED);
}

CaptureBin* CaptureBin::getInstance()
{
	static CaptureBin instance;
	return &instance;
}

CaptureBin::CaptureBin()
{
    __LOG(LOG_INFO, "[%s][%s:%d] %s", CAP_LOG_KEY, _FILE_, __LINE__, __FUNCTION__);
    sinkPad = NULL;
    be.bin = NULL;
    captureData.captureCnt = cmdArg.cap.maxCnt;
    captureData.captureCnt_ = cmdArg.cap.maxCnt;
    captureData.captureMaxCnt = cmdArg.cap.maxCnt;
    captureData.mode = 0;
    captureData.debug = FALSE;
    captureData.tjCompressor = NULL;
    captureData.subsamp = TJSAMP_420;
    captureData.crop_en = FALSE;
    captureData.src_caps_set = 0;
    captureData.direct_yuv = FALSE;
    captureData.g2d_copy = FALSE;
    captureData.yuv_planes = NULL;
    captureData.yuv_planes_size = 0;
    captureData.enc_type = CAP_ENC_TURBO;

    // Initialize async queue and worker thread
    captureData.task_queue = g_async_queue_new();
    captureData.worker_thread = NULL;
    captureData.worker_running.store(false);
    captureData.push_index.store(0);
    captureData.filePath = NULL;

    // Initialize completion callback
    captureData.complete_callback = NULL;
    captureData.callback_user_data = NULL;
    
    // Initialize Request Queue
    captureData.request_queue = std::unique_ptr<std::deque<std::shared_ptr<CaptureRequest>>>(new std::deque<std::shared_ptr<CaptureRequest>>());
    captureData.queue_mutex = std::unique_ptr<std::mutex>(new std::mutex());
    captureData.current_request = nullptr;
    captureData.last_saved_pts = GST_CLOCK_TIME_NONE;
    captureData.last_drop_log_us = 0;
    captureData.buffering_active = FALSE;
    captureData.buffering_req = nullptr;
    captureData.buffering_first_pts = GST_CLOCK_TIME_NONE;
    captureData.buffering_next_pts = GST_CLOCK_TIME_NONE;
    captureData.buffering_period = 0;
    captureData.buffering_feeder_thread = NULL;
    captureData.buffering_feeder_running.store(false);

    // [instant-snapshot] latest-frame holder
    captureData.last_src_buffer = NULL;
    captureData.last_src_mutex = std::unique_ptr<std::mutex>(new std::mutex());
    probe_id = 0;
    probe_pad = NULL;

    timeout_source_id.store(0);
    captureData.valve = NULL;
}

CaptureBin::~CaptureBin()
{
    __LOG(LOG_INFO, "[%s][%s:%d] %s[%d]", CAP_LOG_KEY, _FILE_, __LINE__, __FUNCTION__, captureData.ch);

    // Stop timeout source (must be done from main thread context)
    // Use atomic load/store pattern for thread safety
    guint id = timeout_source_id.load();
    if(id > 0) {
        g_source_remove(id);
        timeout_source_id.store(0);
    }

    // [instant-snapshot] Remove the valve-sink probe FIRST, using our OWN ref to the pad
    // (probe_pad) rather than re-fetching from be.valve. be.valve is owned by be.bin, which
    // the pipeline owns; at teardown the pipeline may unref/free be.valve before this
    // destructor runs, so touching be.valve here would be a use-after-free. Holding probe_pad
    // keeps the pad object valid for removal. gst_pad_remove_probe blocks until any in-flight
    // probe callback returns, so afterwards the probe can no longer touch last_src_*.
    if (probe_pad != NULL && probe_id != 0) {
        gst_pad_remove_probe(probe_pad, probe_id);
        probe_id = 0;
    }
    if (probe_pad != NULL) {
        gst_object_unref(probe_pad);
        probe_pad = NULL;
    }

    // Stop worker thread and wait for completion
    stopWorker();

    // Stop buffered capture feeder thread and free collected buffers
    captureData.buffering_active = FALSE;
    captureData.buffering_req = nullptr;
    captureData.buffering_feeder_running.store(false);
    if (captureData.buffering_feeder_thread) {
        g_thread_join(captureData.buffering_feeder_thread);
        captureData.buffering_feeder_thread = NULL;
    }
    clear_buffering_buffers(&captureData);

    // [instant-snapshot] release held latest frame
    if (captureData.last_src_mutex) {
        std::lock_guard<std::mutex> lock(*captureData.last_src_mutex);
        if (captureData.last_src_buffer) {
            gst_buffer_unref(captureData.last_src_buffer);
            captureData.last_src_buffer = NULL;
        }
    }

    // Clear remaining tasks in queue
    if(captureData.task_queue) {
        AsyncCaptureTask *task;
        while((task = (AsyncCaptureTask *)g_async_queue_try_pop(captureData.task_queue)) != NULL) {
            capture_task_release_sample(task);
            if(task->file_path) g_free(task->file_path);
            g_free(task);
        }
        g_async_queue_unref(captureData.task_queue);
        captureData.task_queue = NULL;
    }
    
    // Clear Request Queue
    if (captureData.queue_mutex) {
        std::lock_guard<std::mutex> lock(*captureData.queue_mutex);
        if (captureData.current_request) {
            captureData.current_request = nullptr;
        }
        if (captureData.request_queue) {
            captureData.request_queue->clear();
        }
    }
    
    if(captureData.filePath) g_free(captureData.filePath);

    destroy_compressor(&captureData);
    g_free(captureData.yuv_planes);   // 작업 스레드는 위에서 멈췄다 (#158)
    captureData.yuv_planes = NULL;
    captureData.yuv_planes_size = 0;
}

// [instant-snapshot] True only for the two valid enabled modes (1=ref, 2=copy). This is the
// single gate for the whole feature. It intentionally rejects any other value so that an
// unclamped invalid cmdArg.cap.instant (the parser clamps parser->arg AFTER cmdArg is copied
// from it, so an out-of-range CLI/JSON value can survive in cmdArg) can never silently
// enable the probe / injection path.
static inline gboolean cap_instant_enabled(void)
{
    return (cmdArg.cap.instant == CAP_INSTANT_REF || cmdArg.cap.instant == CAP_INSTANT_COPY);
}

// [instant-snapshot] Buffer probe installed upstream of the valve. Fires for every source
// frame regardless of the valve drop state, and keeps the most-recent buffer (swapping out
// the previous one) so a capture can start with zero wait for the next frame. The hold
// strategy is selected by cmdArg.cap.instant (see the two modes in the body).
static GstPadProbeReturn capture_latest_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
    CaptureData *cd = (CaptureData *)user_data;
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    // #152: 보관한 프레임을 inject_last_src_buffer() 가 appsrc 에 바로 넣으므로, 그 전에
    // 비-crop 구성의 appsrc 캡스를 이 pad 의 실제 캡스로 맞춘다(맞춘 뒤에는 비용이 없다).
    // #168: G2D 복사 묶음도 고정 캡스가 없으므로 같은 때에 맞춘다.
    if (buf && cd && (!cd->crop_en || cd->g2d_copy) && !g_atomic_int_get(&cd->src_caps_set)) {
        GstCaps *cur = gst_pad_get_current_caps(pad);
        if (cur) {
            capture_sync_src_caps(cd, cur);
            gst_caps_unref(cur);
        }
    }
    if (buf && cd && cd->last_src_mutex) {
        // Two ways to keep the latest frame ready. NOTE: this probe sits UPSTREAM of the
        // valve drop, so it fires on EVERY source frame the whole time the feature is
        // enabled -- including idle periods with no capture pending. The chosen cost below
        // is therefore paid continuously, not just at capture time.
        //  CAP_INSTANT_COPY(2): deep-copy into independent memory -> pins NO pool buffer
        //    (safe for the shared imxvideoconvert_g2d pool that record/RTSP also use, the
        //    exact starvation this file warns about in the buffering path), at the cost of
        //    one full-frame copy per source frame while enabled.
        //  CAP_INSTANT_REF(1): just ref the buffer -> ~0 CPU, but holds one shared pool
        //    buffer continuously, which could starve the pool / trip the upstream watchdog
        //    if the pool is hard-capped (validate on-target).
        // inject_last_src_buffer() make_writable()s the buffer before pushing, but that
        // isolates only the buffer METADATA (PTS/DTS) -- the underlying GstMemory is shared,
        // not deep-copied. In COPY(2) that memory is already private; in REF(1) it is still
        // the shared pool memory, so mode 1 DOES forward pool memory downstream. That is safe
        // only because every element in the encode chain reads its input read-only.
        GstBuffer *held = (cmdArg.cap.instant == CAP_INSTANT_COPY)
                              ? gst_buffer_copy_deep(buf)
                              : gst_buffer_ref(buf);
        if (held) {
            std::lock_guard<std::mutex> lock(*cd->last_src_mutex);
            if (cd->last_src_buffer) {
                gst_buffer_unref(cd->last_src_buffer);
            }
            cd->last_src_buffer = held;
        }
    }
    return GST_PAD_PROBE_OK;
}

// [instant-snapshot] Push the most-recent cached frame into appsrc immediately so a
// single-shot capture does not wait up to one frame period for the next live frame.
// Returns TRUE if a cached frame was injected. PTS is cleared so appsrc/downstream do
// not choke on a stale/backwards timestamp.
static gboolean inject_last_src_buffer(CaptureData *cd)
{
    GstBuffer *inject = NULL;
    if (cd && cd->last_src_mutex) {
        std::lock_guard<std::mutex> lock(*cd->last_src_mutex);
        if (cd->last_src_buffer) {
            inject = gst_buffer_ref(cd->last_src_buffer);
        }
    }
    if (!inject) {
        return FALSE; // no frame seen yet; caller falls back to the valve path
    }
    if (!cd->appsrc) {
        gst_buffer_unref(inject);
        return FALSE;
    }
    // #152: 비-crop 구성에서 appsrc 캡스가 아직 정해지지 않았으면 넣지 않는다.
    // 호출자는 valve 경로로 넘어가고, 그 경로의 첫 샘플이 캡스를 맞춘다.
    // #168: G2D 복사 묶음도 고정 캡스가 없으므로 같다.
    if ((!cd->crop_en || cd->g2d_copy) && !g_atomic_int_get(&cd->src_caps_set)) {
        gst_buffer_unref(inject);
        return FALSE;
    }

    // Make a writable (metadata) copy so clearing PTS does not touch the cached buffer.
    inject = gst_buffer_make_writable(inject);
    GST_BUFFER_PTS(inject) = GST_CLOCK_TIME_NONE;
    GST_BUFFER_DTS(inject) = GST_CLOCK_TIME_NONE;

    // Use the documented C API instead of the "push-buffer" action signal: gst_app_src_push_buffer()
    // is unambiguously transfer-full (it takes ownership of our ref), so we must NOT unref
    // afterwards. This sidesteps the transfer-none/full ambiguity of the action signal and the
    // matching double-free-vs-leak hazard entirely. Ownership of `inject` passes to appsrc here.
    GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(cd->appsrc), inject);

    if (ret != GST_FLOW_OK) {
        __LOG(LOG_WARNING, "[%s][%s:%d] ch%d instant-snapshot inject failed: ret=%d",
              CAP_LOG_KEY, _FILE_, __LINE__, cd->ch, ret);
        return FALSE;
    }
    // Debug-gated for the same reason as the first-frame latency log above: this is a
    // per-request diagnostic, so keep it out of the default NOTICE stream when instant is
    // used for frequent single-shot (polling) captures. The failure path above stays
    // always-on (LOG_WARNING) because an inject error is worth surfacing unconditionally.
    if (cd->debug) {
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d instant-snapshot: injected cached frame (zero-wait)",
              CAP_LOG_KEY, _FILE_, __LINE__, cd->ch);
    }
    return TRUE;
}

void CaptureBin::addCaptureRequest(gint maxCnt, const gchar *prefix, gpointer userData, guint8 mode, gint timeoutMs)
{
    std::lock_guard<std::mutex> lock(*captureData.queue_mutex);
    
    std::shared_ptr<CaptureRequest> req = std::make_shared<CaptureRequest>();
    req->maxCnt = maxCnt;
    req->userData = userData;
    req->mode = mode;
    req->captureCnt = 0; // Written count
    req->startTime = g_get_monotonic_time(); // microseconds
    // PNG encode path (videoconvert + pngenc) is CPU-heavy. Timeout must scale with
    // requested frame count (maxCnt), otherwise large requests will complete partially.
    if (captureData.enc_type == CAP_ENC_PNG) {
        const gint base_min_ms = 10000; // handle negotiation + first-frame latency
        const gint per_frame_ms = 2500; // conservative budget on target

        gint64 required = base_min_ms;
        if (maxCnt > 0) {
            gint64 scaled = 2000 + (gint64)maxCnt * (gint64)per_frame_ms;
            if (scaled > required) {
                required = scaled;
            }
        }

        if (timeoutMs < required) {
            timeoutMs = (required > G_MAXINT) ? G_MAXINT : (gint)required;
        }
    }
    req->timeoutMs = timeoutMs;
    
    if(prefix != NULL && !is_safe_prefix(prefix)) {
        __LOG(LOG_WARNING, "[%s][%s:%d] ch%d invalid prefix '%s', using default", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, prefix);
        prefix = NULL;
    }

    gchar *base_dir = build_capture_base_dir();

    if(prefix == NULL)
    {
        GDateTime *datetime = g_date_time_new_now_local();
        gchar *date_str = g_date_time_format(datetime, "%Y%m%d_%H%M%S");
        req->filePath = g_strdup_printf("%s/%s_%s-ch%d", base_dir, cmdArg.ohtName, date_str, captureData.ch);
        g_date_time_unref(datetime);
        g_free(date_str);
    }
    else
    {
        req->filePath = g_strdup_printf("%s/%s-ch%d", base_dir, prefix, captureData.ch);
    }

    g_free(base_dir);
    
    captureData.request_queue->push_back(req);
    
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d Added capture request: %s, Queue Size: %ld, Timeout: %d ms", 
          CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, req->filePath, captureData.request_queue->size(), timeoutMs);
          
    // If not capturing, open valve
    if (captureData.valve) {
        g_object_set(captureData.valve, "drop", FALSE, NULL);
    }

    // [instant-snapshot] For a single-shot, non-PNG, non-continuous request, push the
    // cached most-recent frame right now instead of waiting up to one frame period
    // (1/fps) for the next live frame. The valve stays open as a fallback: if injection
    // fails or no frame is cached yet, the next live frame still satisfies the request.
    // Inject only when this request is the one that will actually receive the frame:
    // nothing is currently being served (current_request == NULL) AND this is the sole
    // queued request. Otherwise on_new_sample_to_file() attributes frames FIFO by
    // current_request, so an injected frame would be misattributed to an in-progress
    // request (e.g. a burst), corrupting its sequence. In that case fall back to the
    // normal live-frame path (valve already opened above).
    if (cap_instant_enabled() && maxCnt <= 1 && mode != 2 && captureData.enc_type != CAP_ENC_PNG
        && captureData.current_request == nullptr && captureData.request_queue->size() == 1) {
        inject_last_src_buffer(&captureData);
    }

    // For PNG multi-frame capture, pre-collect buffers at stable PTS cadence and
    // feed them to appsrc later. This avoids PTS jumps caused by encoder backpressure.
    if (captureData.enc_type == CAP_ENC_PNG && maxCnt > 1 &&
        !captureData.buffering_active && !captureData.current_request) {
        // Clear any leftover buffers
        clear_buffering_buffers(&captureData);

        captureData.buffering_active = TRUE;
        captureData.buffering_req = req;
        captureData.buffering_first_pts = GST_CLOCK_TIME_NONE;
        captureData.buffering_next_pts = GST_CLOCK_TIME_NONE;
        captureData.buffering_period = (captureData.fps > 0) ? (GST_SECOND / captureData.fps) : (GST_SECOND / 1);

        __LOG(LOG_INFO, "[%s][%s:%d] ch%d buffered capture enabled: fps=%d cnt=%d",
              CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, captureData.fps, maxCnt);
    }
}

gboolean CaptureBin::checkTimeout()
{
    gint64 now = g_get_monotonic_time();
    std::lock_guard<std::mutex> lock(*captureData.queue_mutex);
    
    // Check current request
    if (captureData.current_request) {
        gint64 elapsed_ms = (now - captureData.current_request->startTime) / 1000;
        if (elapsed_ms > captureData.current_request->timeoutMs) {
            __LOG(LOG_WARNING, "[%s][%s:%d] ch%d Request TIMEOUT: %s (Elapsed: %ld ms, Limit: %d ms, Cnt: %d/%d)", 
                  CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, captureData.current_request->filePath, 
                  elapsed_ms, captureData.current_request->timeoutMs, 
                  g_atomic_int_get(&captureData.current_request->captureCnt), 
                  captureData.current_request->maxCnt);
            capture_g2d_report_request(&captureData, captureData.current_request.get());

            captureData.current_request->timed_out.store(true);

            // Atomic compare-and-swap to prevent double callback
            bool expected = false;
            if (captureData.current_request->responseSent.compare_exchange_strong(expected, true) &&
                captureData.complete_callback) {
                CallbackIdleData *cb_data = g_new0(CallbackIdleData, 1);
                cb_data->callback = captureData.complete_callback;
                cb_data->ch = captureData.ch;
                cb_data->completed_count = g_atomic_int_get(&captureData.current_request->captureCnt);
                cb_data->user_data = captureData.current_request->userData;
                g_idle_add(invoke_complete_callback_idle, cb_data);
            }
            
            // Force move to next request
            captureData.current_request = nullptr;
            
            // If queue is empty, close valve
            if (captureData.request_queue->empty() && captureData.valve) {
                 g_object_set(captureData.valve, "drop", TRUE, NULL);
                 __LOG(LOG_INFO, "[%s][%s:%d] ch%d Timeout cleared queue, closing valve", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
            }
        }
    }
    
    // Check pending queue for expired requests (they haven't even started yet)
    // We iterate safely
    auto it = captureData.request_queue->begin();
    while (it != captureData.request_queue->end()) {
        std::shared_ptr<CaptureRequest> req = *it;
        gint64 elapsed_ms = (now - req->startTime) / 1000;
        
        if (elapsed_ms > req->timeoutMs) {
             __LOG(LOG_WARNING, "[%s][%s:%d] ch%d Pending Request TIMEOUT: %s (Elapsed: %ld ms)",
                   CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, req->filePath, elapsed_ms);

             req->timed_out.store(true);

             // If this timed-out request was the current buffering target,
             // stop buffering and drop collected frames to avoid misattribution.
             if (captureData.buffering_req && captureData.buffering_req.get() == req.get()) {
                 captureData.buffering_active = FALSE;
                 captureData.buffering_feeder_running.store(false);
                 captureData.buffering_req = nullptr;
                 clear_buffering_buffers(&captureData);

                 __LOG(LOG_INFO, "[%s][%s:%d] ch%d Cleared buffered capture for timed-out request",
                       CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
             }

             // Atomic compare-and-swap to prevent double callback
             bool expected = false;
             if (req->responseSent.compare_exchange_strong(expected, true) &&
                 captureData.complete_callback) {
                CallbackIdleData *cb_data = g_new0(CallbackIdleData, 1);
                cb_data->callback = captureData.complete_callback;
                cb_data->ch = captureData.ch;
                cb_data->completed_count = 0; // Not started
                cb_data->user_data = req->userData;
                g_idle_add(invoke_complete_callback_idle, cb_data);
            }
            
            it = captureData.request_queue->erase(it);
        } else {
            ++it;
        }
    }
    
    return G_SOURCE_CONTINUE;
}

// Kept for backward compatibility but modified logic
gint CaptureBin::startCapture(gint maxCnt)
{
    // Redirect to addCaptureRequest with NULL userData and current filePath
    // Note: This legacy method assumes filePath was set by setFilePath
    addCaptureRequest(maxCnt, NULL, NULL, 1, 5000); // Default 5s timeout
    
    // Override the filePath in the request we just added if setFilePath was called before
    // (This is messy, better to fix caller, but for safety:)
    if (captureData.filePath) {
        // Find the last request
        std::lock_guard<std::mutex> lock(*captureData.queue_mutex);
        if (!captureData.request_queue->empty()) {
            std::shared_ptr<CaptureRequest> req = captureData.request_queue->back();
            if (req->filePath) g_free(req->filePath);
            req->filePath = g_strdup(captureData.filePath);
        }
    }
    return 1;
}

gint CaptureBin::stopCapture()
{
    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d %s", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, __FUNCTION__);

    // Close valve first
    if(captureData.valve) {
        g_object_set(captureData.valve, "drop", TRUE, NULL);
        __LOG(LOG_INFO, "[%s][%s:%d] ch%d valve closed", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
    }
    
    std::lock_guard<std::mutex> lock(*captureData.queue_mutex);

    // Clear current request first
    if (captureData.current_request) {
        captureData.current_request = nullptr;
    }

    // Clear pending requests
    if (captureData.request_queue) {
         captureData.request_queue->clear();
    }

    // Stop buffered capture feeder thread and drop any collected buffers
    captureData.buffering_active = FALSE;
    captureData.buffering_req = nullptr;
    captureData.buffering_feeder_running.store(false);
    if (captureData.buffering_feeder_thread) {
        g_thread_join(captureData.buffering_feeder_thread);
        captureData.buffering_feeder_thread = NULL;
    }
    clear_buffering_buffers(&captureData);

    return 1;
}

void CaptureBin::setMaxCnt(guint16 maxCnt)
{
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d setMaxCnt %d", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, maxCnt);
    captureData.captureMaxCnt = maxCnt;
}

void CaptureBin::startWorker()
{
    if(!captureData.worker_thread) {
        captureData.worker_running.store(true);
        captureData.worker_thread = g_thread_new("capture_worker", capture_worker_thread, &captureData);
        __LOG(LOG_INFO, "[%s][%s:%d] ch%d worker thread created", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
    }
}

void CaptureBin::stopWorker()
{
    if(captureData.worker_thread) {
        captureData.worker_running.store(false);
        g_thread_join(captureData.worker_thread);
        captureData.worker_thread = NULL;
        __LOG(LOG_INFO, "[%s][%s:%d] ch%d worker thread joined", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
    }
}

gboolean CaptureBin::isQueueEmpty()
{
    if(!captureData.task_queue) return TRUE;
    return (g_async_queue_length(captureData.task_queue) == 0);
}

void CaptureBin::setCompleteCallback(CaptureCompleteCallback callback, gpointer user_data)
{
    captureData.complete_callback = callback;
    captureData.callback_user_data = user_data;
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d completion callback %s",
          CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, callback ? "registered" : "cleared");
}

void CaptureBin::setMode(guint8 mode)
{
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d setMode %d", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, mode);
    captureData.mode = mode;
}

guint8 CaptureBin::getMode()
{
    return captureData.mode;
}

guint8 CaptureBin::getFPS()
{
    return captureData.fps;
}

void CaptureBin::setTimeStampDebug()
{
    captureData.debug = !captureData.debug;
}

gint CaptureBin::getCaptureCnt()
{
    return captureData.captureCnt;
}

gint CaptureBin::getCaptureCnt_()
{
    return captureData.captureCnt_;
}

const gchar* CaptureBin::getCaptureFilePath()
{
    return captureData.filePath;
}

void CaptureBin::setQueueSize(guint size)
{
    //g_object_get(re.enc, "bitrate", &bps, NULL);
    //__LOG(LOG_NOTICE, "[GST][%s:%d] ch%d get bitrate : %d", _FILE_, __LINE__, ch, bps);

    g_object_set(be.queue, "max-size-buffers", size, NULL);
    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d set gop_size : %d", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, size);
    g_print("rtsp ch%d set gop_size : %d\n", captureData.ch, size);
}

gboolean CaptureBin::addBinToPipe(GstElement *pipe)
{
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d %s, add_cap_f:%d", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, __FUNCTION__, add_cap_f);
    add_cap_f = TRUE;

    if(gst_bin_get_by_name(GST_BIN(pipe), g_strdup_printf("captureBin%d", captureData.ch)) != NULL)
    {
        __LOG(LOG_INFO, "[%s][%s:%d] ch%d capture bin is already added", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
        return 1;
    }

    return gst_bin_add(GST_BIN(pipe), be.bin);
}

gboolean CaptureBin::removeBinToPipe(GstElement *pipe)
{
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d %s, add_cap_f:%d", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, __FUNCTION__, add_cap_f);
    add_cap_f = FALSE;

    return gst_bin_remove(GST_BIN(pipe), be.bin);
}

GstPad* CaptureBin::getBinSinkPad()
{
    __LOG(LOG_INFO, "[%s][%s:%d] ch%d %s", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, __FUNCTION__);
    //return gst_element_get_static_pad(re.bin, g_strdup_printf("recordBin_sink_ch%d", ch));
    return sinkPad;
}

gint CaptureBin::setFilePath(const gchar *prefix)
{
    if(captureData.filePath) g_free(captureData.filePath);

    gchar *base_dir = build_capture_base_dir();
    
    if(prefix == NULL)
    {
        GDateTime *datetime = g_date_time_new_now_local();
        gchar *date_str = g_date_time_format(datetime, "%Y%m%d_%H%M%S");

        captureData.filePath = g_strdup_printf("%s/%s_%s-ch%d", base_dir, cmdArg.ohtName, date_str, captureData.ch);

        __LOG(LOG_DEBUG, "[%s][%s:%d] filePath : %s", CAP_LOG_KEY, _FILE_, __LINE__, captureData.filePath);

        g_date_time_unref(datetime);
        g_free(date_str);
    }
    else
    {
        captureData.filePath = g_strdup_printf("%s/%s-ch%d", base_dir, prefix, captureData.ch);
        __LOG(LOG_DEBUG, "[%s][%s:%d] filePath : %s", CAP_LOG_KEY, _FILE_, __LINE__, captureData.filePath);
    }

    g_free(base_dir);

    return 1;
}

gboolean CaptureBin::init(guint8 ch)
{
    gboolean ret = 0;
    GstPad *staticPad = NULL;
    GstCaps *caps = NULL;
    GstCaps *srccaps = NULL;
    gboolean crop_en = cmdArg.crop_en[ch/2];
    captureData.ch = ch;
    captureData.fps = cmdArg.fps[STREAM_CAP][captureData.ch];
    captureData.crop_en = crop_en;
    captureData.g2d_out = FALSE;
    g_atomic_int_set(&captureData.g2d_zc_busy, 0);
    g_atomic_int_set(&captureData.g2d_behind_reported, 0);
    g_atomic_int_set(&captureData.src_caps_set, 0);   // init 이 다시 불리면 새 appsrc 에 다시 맞춘다 (#152)
    captureData.quality = cmdArg.cap.quality;
    captureData.subsamp = capture_subsampling_to_tjsamp(cmdArg.cap.subsampling);

    // Determine encoder type before element creation
    captureData.enc_type = CAP_ENC_JPEG;
    captureData.extention = "jpg";
    if(g_strcmp0(cmdArg.cap.encoder, "jpeg") == 0 || g_strcmp0(cmdArg.cap.encoder, "jpg") == 0) {
        captureData.enc_type = CAP_ENC_JPEG;
        captureData.extention = "jpg";
    }
    else if(g_strcmp0(cmdArg.cap.encoder, "turbo") == 0 || g_strcmp0(cmdArg.cap.encoder, "turbojpeg") == 0 || g_strcmp0(cmdArg.cap.encoder, "turbojpg") == 0) {
        captureData.enc_type = CAP_ENC_TURBO;
        captureData.extention = "jpg";
        captureData.tjCompressor = tjInitCompress();
    }
    else if(g_strcmp0(cmdArg.cap.encoder, "raw") == 0) {
        captureData.enc_type = CAP_ENC_RAW;
        captureData.extention = "raw";
    }
    else if(g_strcmp0(cmdArg.cap.encoder, "png") == 0) {
        captureData.enc_type = CAP_ENC_PNG;
        captureData.extention = "png";
    }
    else if(cmdArg.cap.encoder != NULL) {
        __LOG(LOG_ERR, "[%s][%s:%d] capture enc %s is invalid : default enc type is jpeg", CAP_LOG_KEY, _FILE_, __LINE__, cmdArg.cap.encoder);
        captureData.enc_type = CAP_ENC_JPEG;
        captureData.extention = "jpg";
    }
    //sinkPad = NULL;
    __LOG(LOG_INFO, "[%s][%s:%d] %s ch : %d, crop : %s", CAP_LOG_KEY, _FILE_, __LINE__, __FUNCTION__, captureData.ch, crop_en? "enable":"disable");

    // [instant-snapshot] Defensive: init() may be re-invoked on a live object without a
    // destructor (hot-reconfigure path, e.g. the runtime capture command in parser.cpp).
    // Release any probe held from a previous init before the valve element is recreated,
    // otherwise probe_pad (an owned pad ref) leaks and the old probe is orphaned.
    if (probe_pad != NULL) {
        if (probe_id != 0) {
            gst_pad_remove_probe(probe_pad, probe_id);
            probe_id = 0;
        }
        gst_object_unref(probe_pad);
        probe_pad = NULL;
    }
    // Also drop any frame held from a previous init: after a reconfigure the cached buffer
    // may be a different resolution/format, and injecting it into the freshly built appsrc
    // could crash/error the encoder; it would also leak if the feature is disabled on this
    // re-init or no new frame arrives to swap it out.
    if (captureData.last_src_mutex) {
        std::lock_guard<std::mutex> lock(*captureData.last_src_mutex);
        if (captureData.last_src_buffer) {
            gst_buffer_unref(captureData.last_src_buffer);
            captureData.last_src_buffer = NULL;
        }
    }

    be.bin = gst_bin_new(g_strdup_printf("captureBin%d", captureData.ch));
    be.queue = gst_element_factory_make(QUEUE_TYPE, g_strdup_printf("queue_%d", captureData.ch));
    be.valve = gst_element_factory_make("valve", g_strdup_printf("valve_%d", captureData.ch));
    be.queue2 = gst_element_factory_make(QUEUE_TYPE, g_strdup_printf("queue2_%d", captureData.ch));
    // PNG needs strict raw formats (RGB/RGBA). Prefer software videoconvert for broad compatibility.
    // If videoconvert is not available, fall back to imxvideoconvert_g2d.
    if (captureData.enc_type == CAP_ENC_PNG) {
        be.imx_convert = gst_element_factory_make("videoconvert", g_strdup_printf("convert%d", captureData.ch));
        if (!be.imx_convert) {
            __LOG(LOG_WARNING, "[%s][%s:%d] videoconvert not available; fallback to imxvideoconvert_g2d", CAP_LOG_KEY, _FILE_, __LINE__);
            be.imx_convert = gst_element_factory_make("imxvideoconvert_g2d", g_strdup_printf("imx_convert%d", captureData.ch));
        }
    }
    else {
        be.imx_convert = gst_element_factory_make("imxvideoconvert_g2d", g_strdup_printf("imx_convert%d", captureData.ch));
    }
    be.enc = NULL;
    if (captureData.enc_type == CAP_ENC_JPEG) {
        be.enc = gst_element_factory_make("jpegenc", g_strdup_printf("jpegenc%d", captureData.ch));
    } else if (captureData.enc_type == CAP_ENC_PNG) {
        be.enc = gst_element_factory_make("pngenc", g_strdup_printf("pngenc%d", captureData.ch));
        if (!be.enc) {
            __LOG(LOG_CRIT, "[%s][%s:%d] pngenc not available (gst-plugins-good required)", CAP_LOG_KEY, _FILE_, __LINE__);
            return ret;
        }
    }
    be.appsink = gst_element_factory_make("appsink", g_strdup_printf("appsink%d", captureData.ch));
    be.crop = gst_element_factory_make("videocrop", g_strdup_printf("crop%d", captureData.ch));
    be.overlay = gst_element_factory_make("textoverlay", g_strdup_printf("overlay%d", captureData.ch));
    be.capsfilter = gst_element_factory_make("capsfilter", g_strdup_printf("capsfilter%d", captureData.ch));
    be.queue_sink = gst_element_factory_make("appsink", g_strdup_printf("queue_sink%d", captureData.ch));
    be.appsrc = gst_element_factory_make("appsrc", g_strdup_printf("queue_src%d", captureData.ch));

    //GstElement *imx_convert = gst_element_factory_make("imxvideoconvert_g2d", g_strdup_printf("imxconvert%d", captureData.ch));

    if (!be.bin || !be.queue || !be.valve || !be.queue2 || !be.appsink || !be.imx_convert || !be.crop || !be.overlay || \
        !be.capsfilter || !be.appsrc || !be.queue_sink || \
        ((captureData.enc_type == CAP_ENC_JPEG || captureData.enc_type == CAP_ENC_PNG) && !be.enc)) {
        __LOG(LOG_CRIT, "[%s][%s:%d] capture element create error", CAP_LOG_KEY, _FILE_, __LINE__);
        return ret;
    }

    // #156: 두 채널 묶음에서 채널을 떼어 내는 일을 videocrop(CPU 복사) 대신 G2D 에 맡긴다.
    // 설정 capture.g2d_crop(기본 켬)이 꺼져 있으면 지금 방식 그대로다. turbo 와 JPEG 에만 쓴다.
    //  - PNG 는 변환 요소가 소프트웨어(videoconvert)라 잘라낼 영역 정보를 모른다.
    //  - RAW 는 버퍼를 통째로 파일에 쓰는데, G2D 출력 버퍼는 높이가 16의 배수로 맞춰져 있어
    //    (1080 -> 1088) 파일 크기가 달라진다. 그래서 videocrop 경로를 유지한다.
    const gboolean g2d_crop = crop_en && cmdArg.cap.g2d_crop &&
                              (captureData.enc_type == CAP_ENC_TURBO || captureData.enc_type == CAP_ENC_JPEG);

    // #158: turbo 가 카메라 YUV(4:2:2)를 RGB 로 바꾸지 않고 바로 압축한다. 영상 묶음(videoBin)과 같은 판정
    // capture_direct_yuv_enabled() 을 쓴다. 켜지면 위의 G2D 잘라내기 연결을 그대로 쓰고 캡스와 압축만 다르다.
    // 운영자가 볼 줄은 설정 키가 켜져 있을 때 채널마다 여기서 한 줄뿐이다(프레임·요청마다 남기지 않는다).
    const gchar *direct_yuv_off = NULL;
    const gboolean direct_yuv = capture_direct_yuv_enabled(ch / 2, &direct_yuv_off);
    captureData.direct_yuv = direct_yuv;
    if (direct_yuv && captureData.subsamp == TJSAMP_444) {
        captureData.subsamp = TJSAMP_422;   // 원본이 4:2:2 라 4:4:4 는 만들 수 없다
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture direct yuv ON: subsampling 444 requested, stored as 4:2:2 (the camera source is 4:2:2)",
              CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
    } else if (direct_yuv) {
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture direct yuv ON: subsampling %d",
              CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, cmdArg.cap.subsampling);
    } else if (direct_yuv_off) {
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture.direct_yuv ignored: %s - compressing as with the key off",
              CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, direct_yuv_off);
    }
    // #168: 영상 묶음이 G2D 복사 묶음이면 변환 뒤 분기(teeCrop)로 RGB16 표기의 YUY2 가 온다. 직접 압축은 변환 앞(teeRaw)에서
    // 받으므로 상관없다. g2d_copy_enabled() 는 이 연결이 G2D 잘라내기 + RGBx 고정(jpeg·turbo)일 때만 TRUE 다.
    captureData.g2d_copy = crop_en && !direct_yuv && g2d_copy_enabled(ch / 2, NULL);
    if (captureData.g2d_copy)
        __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d capture g2d_copy: frames arrive as YUY2 labelled RGB16, the capture G2D converts them to RGBx",
              CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);

    gst_bin_add_many(GST_BIN(be.bin), be.queue, be.valve, be.queue2, be.imx_convert, be.appsink, be.crop, be.overlay, \
                    be.capsfilter, be.queue_sink, be.appsrc, NULL);
    if (be.enc) {
        gst_bin_add(GST_BIN(be.bin), be.enc);
    }
    //gst_bin_add_many(GST_BIN(be.bin), be.queue_src, be.queue3, be.queue_sink, NULL);
    //gst_bin_add_many(GST_BIN(be.bin), imx_convert, , NULL);

#if 0
    ret = gst_bin_add(GST_BIN(pipeline), be.bin);
    if(!ret) {
        __LOG(LOG_CRIT, "[%s][%s:%d] capture bin add error in pipeline", CAP_LOG_KEY, _FILE_, __LINE__);
        return ret;
    }
#endif

    //ret = gst_element_link_many(be.queue, be.crop, be.convert, be.enc, be.queue2, be.sink, NULL);
    ret = gst_element_link_many(be.queue, be.valve, be.queue_sink, NULL);
    if (!ret) {
        __LOG(LOG_CRIT, "[%s][%s:%d] capture queue->valve->queue_sink link err", CAP_LOG_KEY, _FILE_, __LINE__);
        return ret;
    }

    // Set valve to drop buffers by default (when not capturing) for zero CPU usage
    g_object_set(be.valve, "drop", TRUE, NULL);
    captureData.valve = be.valve;

    // [instant-snapshot] Optional (cmdArg.cap.instant / --capinstant, JSON "instant").
    // When enabled, a probe on the valve SINK pad (upstream of the drop) keeps a deep copy
    // of the latest raw frame even while the valve is dropping, so a single-shot capture
    // starts with zero wait for the next frame. When disabled (default) the probe is never
    // installed and behavior is byte-for-byte identical to before this feature.
    if (cap_instant_enabled()) {
        // Keep our OWN ref to the probed sink pad in probe_pad (do NOT unref here). The
        // destructor removes the probe via probe_pad without touching be.valve, which the
        // pipeline may have already freed at teardown. See ~CaptureBin().
        probe_pad = gst_element_get_static_pad(be.valve, "sink");
        if (probe_pad) {
            probe_id = gst_pad_add_probe(probe_pad, GST_PAD_PROBE_TYPE_BUFFER, capture_latest_probe, &captureData, NULL);
            __LOG(LOG_NOTICE, "[%s][%s:%d] ch%d instant-snapshot ENABLED (mode=%d: %s)", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch,
                  cmdArg.cap.instant, (cmdArg.cap.instant == CAP_INSTANT_COPY) ? "deep-copy" : "ref-hold");
        } else {
            __LOG(LOG_WARNING, "[%s][%s:%d] ch%d instant-snapshot: valve sink pad not found; feature disabled", CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch);
        }
    }

#if 1
    switch(captureData.enc_type)
    {
        case CAP_ENC_JPEG:
            if(g2d_crop) ret = gst_element_link_many(be.appsrc, be.imx_convert, be.capsfilter, be.enc, be.queue2, be.appsink, NULL);
            else if(crop_en) ret = gst_element_link_many(be.appsrc, be.crop, be.imx_convert, be.capsfilter, be.enc, be.queue2, be.appsink, NULL);
            else ret = gst_element_link_many(be.appsrc, be.capsfilter, be.enc, be.queue2, be.appsink, NULL);
            caps = gst_caps_new_simple("video/x-raw",
                                        //"format", G_TYPE_STRING, "RGBx",
                                        "width", G_TYPE_INT, cmdArg.width,
                                        "height", G_TYPE_INT, cmdArg.height,
                                        "framerate", GST_TYPE_FRACTION, captureData.fps, 1,
                                        NULL);
            if (g2d_crop) capture_g2d_crop_pin_caps(caps);
            g_object_set(be.capsfilter, "caps", caps, NULL);
            gst_caps_unref(caps);
            g_object_set(be.enc, "quality", captureData.quality, NULL);
            break;
        case CAP_ENC_PNG:
            // pngenc expects RGB/RGBA/GRAY*. Force conversion to RGBA (more widely supported than RGB).
            if(crop_en) ret = gst_element_link_many(be.appsrc, be.crop, be.imx_convert, be.capsfilter, be.enc, be.queue2, be.appsink, NULL);
            else ret = gst_element_link_many(be.appsrc, be.imx_convert, be.capsfilter, be.enc, be.queue2, be.appsink, NULL);
            caps = gst_caps_new_simple("video/x-raw",
                                        "format", G_TYPE_STRING, "RGBA",
                                        "width", G_TYPE_INT, cmdArg.width,
                                        "height", G_TYPE_INT, cmdArg.height,
                                        "framerate", GST_TYPE_FRACTION, captureData.fps, 1,
                                        NULL);
            g_object_set(be.capsfilter, "caps", caps, NULL);
            gst_caps_unref(caps);

            // Map capture quality (0-100, default 85) to pngenc compression-level (0-9).
            // PNG is lossless; "quality" here controls speed vs file size:
            // - quality 100 => compression-level 0 (fastest, largest)
            // - quality 0   => compression-level 9 (slowest, smallest)
            {
                gint q = captureData.quality;
                if (q < 0) q = 0;
                if (q > 100) q = 100;
                guint comp = (guint)(((100 - q) * 9 + 50) / 100);
                g_object_set(be.enc, "compression-level", comp, NULL);
                __LOG(LOG_INFO, "[%s][%s:%d] ch%d pngenc compression-level=%u (quality=%d)",
                      CAP_LOG_KEY, _FILE_, __LINE__, captureData.ch, comp, q);
            }
            break;
        case CAP_ENC_TURBO:
            caps = gst_caps_new_simple("video/x-raw",
                                        "format", G_TYPE_STRING, "RGBx",
                                        "width", G_TYPE_INT, cmdArg.width,
                                        "height", G_TYPE_INT, cmdArg.height,
                                        "framerate", GST_TYPE_FRACTION, captureData.fps, 1,
                                        NULL);
            if (g2d_crop) capture_g2d_crop_pin_caps(caps);
            // #158: 직접 압축은 G2D 가 변환 없이 복사만 하도록 출력도 입력과 같은 16비트 형식으로 고정한다.
            if (direct_yuv) gst_caps_set_simple(caps, "format", G_TYPE_STRING, "RGB16", NULL);
            g_object_set(be.capsfilter, "caps", caps, NULL);
            gst_caps_unref(caps);
            if(g2d_crop) ret = gst_element_link_many(be.appsrc, be.imx_convert, be.capsfilter, be.queue2, be.appsink, NULL);
            else if(crop_en) ret = gst_element_link_many(be.appsrc, be.crop, be.imx_convert, be.capsfilter, be.queue2, be.appsink, NULL);
            // #152: 비-crop 은 카메라 형식 그대로 들어오므로 여기서 RGBx 로 바꾼다.
            else ret = gst_element_link_many(be.appsrc, be.imx_convert, be.capsfilter, be.queue2, be.appsink, NULL);
            break;
        case CAP_ENC_RAW:
            caps = gst_caps_new_simple("video/x-raw",
                                        "width", G_TYPE_INT, cmdArg.width,
                                        "height", G_TYPE_INT, cmdArg.height,
                                        "framerate", GST_TYPE_FRACTION, captureData.fps, 1,
                                        NULL);
            g_object_set(be.capsfilter, "caps", caps, NULL);
            gst_caps_unref(caps);
            if(crop_en) ret = gst_element_link_many(be.appsrc, be.crop, be.imx_convert, be.capsfilter, be.queue2, be.appsink, NULL);
            else ret = gst_element_link_many(be.appsrc, be.queue2, be.appsink, NULL);
            break;
        default:
            __LOG(LOG_CRIT, "[%s][%s:%d] capture encoder type is invalid : %d ", CAP_LOG_KEY, _FILE_, __LINE__, captureData.enc_type);
            return -1;
            break;
    }

#endif
    if (!ret) {
        __LOG(LOG_CRIT, "[%s][%s:%d] capture queue_sink link err", CAP_LOG_KEY, _FILE_, __LINE__);
        return ret;
    }

    // #156: 잘라낼 영역은 아래 be.crop 설정과 같은 절반이다(짝수 채널이 오른쪽).
    if (g2d_crop &&
        !g2d_crop_install(be.imx_convert, (captureData.ch % 2 == 0) ? (guint)cmdArg.width : 0,
                          (guint)cmdArg.width, (guint)cmdArg.height, CAP_LOG_KEY, captureData.ch)) {
        return 0;
    }
    // turbo 는 G2D 풀 버퍼가 그대로 appsink 까지 온다(JPEG 은 인코더가 낸 버퍼가 온다).
    captureData.g2d_out = (g2d_crop && captureData.enc_type == CAP_ENC_TURBO);

    g_object_set(be.appsrc, "is-live", TRUE, NULL);
    g_object_set(be.appsrc, "format", GST_FORMAT_TIME, NULL);
    // [instant-snapshot] Do NOT set "block"=TRUE on this appsrc. inject_last_src_buffer()
    // emits "push-buffer" while addCaptureRequest holds queue_mutex; with block=TRUE the
    // push would wait on the appsrc queue draining, whose drain path re-enters
    // on_new_sample_to_file (which needs queue_mutex) -> deadlock. Leaving block=FALSE
    // (default) keeps the push non-blocking and the downstream work asynchronous.
    captureData.appsrc = be.appsrc;

#if 1
    if (direct_yuv)
    {
        // #158: 변환 앞의 카메라 프레임을 받으므로 여기서 캡스를 정하지 않는다. 첫 버퍼를 넣기 전에
        // capture_sync_src_caps() 가 실제 스트림 캡스를 RGB16 으로 바꿔 정한다.
    }
    else if (captureData.g2d_copy)
    {
        // #168: 영상 묶음이 RGB16 표기의 YUY2 를 보낸다. 첫 버퍼를 넣기 전에 capture_sync_src_caps() 가
        // 실제 스트림 캡스를 YUY2 로 되돌려 정한다(고정 RGBx 캡스는 화소 크기가 2배라 맞지 않는다).
    }
    else if(crop_en)
    {
        srccaps = gst_caps_new_simple("video/x-raw",
                                    "format", G_TYPE_STRING, "RGBx",
                                    "width", G_TYPE_INT, cmdArg.width*(crop_en+1),
                                    "height", G_TYPE_INT, cmdArg.height,
                                    "framerate", GST_TYPE_FRACTION, captureData.fps, 1,
                                    NULL);
        g_object_set(be.appsrc, "caps", srccaps, NULL);
        gst_caps_unref(srccaps);
    }
    else
    {
        // #152: 비-crop 은 여기서 캡스를 정하지 않는다. 영상 경로가 형식을 고정하지 않으므로
        // 첫 버퍼를 넣기 전에 capture_sync_src_caps() 가 실제 스트림 캡스로 정한다.
    }
#endif

#if 0
    queue_src_pad = gst_element_get_static_pad(be.queue3, "src");
    gst_pad_add_probe(queue_src_pad, GST_PAD_PROBE_TYPE_BUFFER, queue_probe_callback, &captureData, NULL);
    gst_object_unref(queue_src_pad);
#endif
    // queue_sink properties: no drop (valve handles dropping), no sync for max speed
    g_object_set(be.queue_sink, "drop", FALSE, NULL);
    g_object_set(be.queue_sink, "emit-signals", TRUE, "sync", FALSE, "async", FALSE, NULL);
    //g_signal_connect(be.queue_sink, "eos", G_CALLBACK(eos_callback2), &captureData);
    g_signal_connect(be.queue_sink, "new-sample", G_CALLBACK(on_new_sample_from_sink), &captureData);
    //g_signal_connect(be.queue_sink, "new-preroll", G_CALLBACK(new_preroll_handler), NULL );

#if 0
    GstCaps *templ = gst_pad_get_pad_template_caps(gst_element_get_static_pad(be.convert, "sink"));
    caps = gst_caps_copy(templ);
    gst_caps_set_simple(caps, "format", G_TYPE_STRING, "RGBx", NULL);
    gst_caps_fixate(caps);
    gst_caps_unref(caps);

    GstCaps *temp2 = gst_pad_get_pad_template_caps(gst_element_get_static_pad(be.convert, "src"));
    caps = gst_caps_copy(temp2);
    gst_caps_set_simple(caps, "format", G_TYPE_STRING, "I420", NULL);
    gst_caps_fixate(caps);
    gst_caps_unref(caps);
#endif

    if (captureData.ch % 2 == 0)
        g_object_set(be.crop, "top", 0, "bottom", 0, "left", cmdArg.width, "right", 0, NULL);
    else
        g_object_set(be.crop, "top", 0, "bottom", 0, "left", 0, "right", cmdArg.width, NULL);

    //if(cmdArg.rtsp_fps >= 25) g_ ject_set(re.rate, "max-rate", cmdArg.rtsp_fps, "drop-only", TRUE, NULL);
    //queue_src_pad = gst_element_get_static_pad(be.queue, "src");
    //probe_id = gst_pad_add_probe(queue_src_pad, GST_PAD_PROBE_TYPE_BLOCK_DOWNSTREAM, NULL, NULL, NULL);
    //g_object_set(re.enc, "bitrate", cmdArg.rtsp_bitrate, NULL);
    
    // [Queue 최적화] CaptureBin 대기열 축소 (JSON 설정값 사용), 최신 프레임 우선 (Leaky)
    g_object_set(be.queue, "max-size-time", cmdArg.queue_cap_src_time_ms*GST_MSECOND, "leaky", LEAKY_DOWNSTREAM, NULL);
    g_object_set(be.queue2, "max-size-time", cmdArg.queue_cap_src_time_ms*GST_MSECOND, "leaky", LEAKY_DOWNSTREAM, NULL);
    //g_object_set(re.capsfilter, "max-size-time", 5*GST_SECOND, "max-size-buffers", 60, "leaky", 1, NULL);
    //g_object_set(pipe->sink, "max-lateness", 1*GST_SECOND, NULL);
    //g_object_set(pipe->sink, "render-delay", 100*GST_MSECOND, NULL);
    //g_object_set(be.sink, "emit-signals", TRUE, "sync", FALSE, NULL);
    //g_object_set(be.sink, "async", TRUE, NULL);
    //g_object_set(be.appsink, "max-buffers", captureData.fps/2, NULL);
    // appsink properties: no drop (valve handles dropping), no sync for max speed
    g_object_set(be.appsink, "drop", FALSE, NULL);
    g_object_set(be.appsink, "emit-signals", TRUE, "sync", FALSE, "async", FALSE, NULL);
    g_signal_connect(be.appsink, "eos", G_CALLBACK(eos_callback), &captureData);
    g_signal_connect(be.appsink, "new-sample", G_CALLBACK(on_new_sample_to_file), &captureData);

    //g_signal_connect(be.sink, "new-preroll", G_CALLBACK(new_preroll_handler), NULL );

    staticPad = gst_element_get_static_pad(be.queue, "sink");
    sinkPad = gst_ghost_pad_new(g_strdup_printf("captureBin_sink_ch%d", captureData.ch), staticPad);

    ret = gst_element_add_pad(be.bin, sinkPad);
    if(!ret) {
        __LOG(LOG_CRIT, "[%s][%s:%d] capture pad add error in bin", CAP_LOG_KEY, _FILE_, __LINE__);
        return ret;
    }

    //g_strdup_printf(captureData.filePath, "/mnt/sd_cam/capture/default-ch%d", captureData.ch);

    gst_object_unref(staticPad);

    // Start async worker thread for background file I/O
    startWorker();
    
    // Start timeout monitor
    timeout_source_id.store(g_timeout_add(100, timeout_check_func, this));

    return ret;
}
