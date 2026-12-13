/*
 * 두 채널 묶음 버퍼에서 한 채널을 G2D 가 잘라내게 하는 도우미 (#156).
 *
 * 동작
 *   sink 프로브: 들어온 버퍼를 "같은 메모리를 가리키는 새 버퍼 + 잘라낼 영역"으로 바꿔
 *                G2D 에 넘기고, 원본 버퍼는 held 에 쥔다.
 *   src 프로브 : G2D 가 출력을 내보내는 시점에 held 를 놓는다.
 *
 * 원본을 놓는 시점이 왜 여기인가
 *   - 사본보다 먼저 놓으면: 메모리를 사본과 같이 쥔 채 풀로 돌아가므로 풀이 그 버퍼를
 *     버리고 프레임마다 새로 잡는다(측정: 프로그램 CPU 16.6% -> 44.8%).
 *   - 다음 프레임까지 쥐면: 묶음 버퍼 풀은 3개뿐이고 녹화·스트리밍·캡처가 같이 쓴다.
 *     캡처는 요청이 없으면 다음 프레임이 오지 않아 버퍼 하나를 계속 붙잡게 된다.
 *   - GstBaseTransform 은 변환을 끝낸 입력 버퍼(사본)를 놓은 다음에 출력을 민다.
 *     그래서 src 프로브에서는 사본이 이미 사라져 있고, 그때 원본을 놓으면 풀이 재사용한다.
 */
#include "g2dCrop.h"
#include "util.h"
#include "parser.h"
#include <gst/video/video.h>
#include <string.h>

#define G2D_CROP_CHECK_GRID 8   /* 첫 프레임 확인: 8 x 8 = 64 화소 */

typedef struct {
    gint ref;           /* sink/src 프로브가 하나씩 쥔다 */
    guint x, w, h, ch;
    gchar tag[16];
    GMutex lock;
    GstBuffer *held;    /* 지금 G2D 가 처리 중인 사본의 원본 */
    gint checked;       /* 첫 프레임 확인을 했는가 */
    GstPad *sinkpad;    /* 첫 프레임 확인에서 입력 형식을 읽는다(프로브가 달린 패드, 참조 안 쥠) */
} G2dCrop;

/* held 를 비우고 그 버퍼를 놓는다. */
static void g2d_crop_drop_held(G2dCrop *gc)
{
    g_mutex_lock(&gc->lock);
    GstBuffer *old = gc->held;
    gc->held = NULL;
    g_mutex_unlock(&gc->lock);
    if (old)
        gst_buffer_unref(old);
}

static void g2d_crop_unref(gpointer data)
{
    G2dCrop *gc = (G2dCrop *)data;
    if (g_atomic_int_dec_and_test(&gc->ref)) {
        g2d_crop_drop_held(gc);
        g_mutex_clear(&gc->lock);
        g_free(gc);
    }
}

/* 출력이 정말 "묶음의 x 열부터 한 채널"인지 표본 화소로 본다. G2D 요소가 잘라낼 영역
 * 정보를 따르는 것은 지금 보드에서 확인한 동작이라, 따르지 않게 되면(화면을 통째로
 * 줄여 넣게 되면) 오류 없이 틀린 화면이 저장된다. 그 경우를 로그로 알 수 있게 한다.
 * 입력과 출력의 화소 형식이 같을 때만 비교한다(G2D 의 같은 형식 복사는 값이 그대로다). */
static void g2d_crop_check_first(G2dCrop *gc, GstPad *srcpad, GstBuffer *orig, GstBuffer *out)
{
    GstCaps *icaps = gst_pad_get_current_caps(gc->sinkpad);
    GstCaps *ocaps = gst_pad_get_current_caps(srcpad);
    GstVideoInfo ii, oi;
    GstVideoFrame fi, fo;
    gboolean have_i = FALSE, have_o = FALSE;

    if (!icaps || !ocaps || !gst_video_info_from_caps(&ii, icaps) ||
        !gst_video_info_from_caps(&oi, ocaps)) {
        __LOG(LOG_WARNING, "[%s][%s:%d] ch%u g2d crop check skipped: caps not readable",
              gc->tag, _FILE_, __LINE__, gc->ch);
        goto done;
    }
    if (GST_VIDEO_INFO_FORMAT(&ii) != GST_VIDEO_INFO_FORMAT(&oi) ||
        GST_VIDEO_INFO_N_PLANES(&ii) != 1 ||
        GST_VIDEO_INFO_WIDTH(&ii) < (gint)(gc->x + gc->w) ||
        GST_VIDEO_INFO_WIDTH(&oi) != (gint)gc->w ||
        GST_VIDEO_INFO_HEIGHT(&oi) != (gint)gc->h) {
        __LOG(LOG_NOTICE,
              "[%s][%s:%d] ch%u g2d crop check skipped: in %s %dx%d, out %s %dx%d (x=%u)",
              gc->tag, _FILE_, __LINE__, gc->ch,
              gst_video_format_to_string(GST_VIDEO_INFO_FORMAT(&ii)),
              GST_VIDEO_INFO_WIDTH(&ii), GST_VIDEO_INFO_HEIGHT(&ii),
              gst_video_format_to_string(GST_VIDEO_INFO_FORMAT(&oi)),
              GST_VIDEO_INFO_WIDTH(&oi), GST_VIDEO_INFO_HEIGHT(&oi), gc->x);
        goto done;
    }
    have_i = gst_video_frame_map(&fi, &ii, orig, GST_MAP_READ);
    have_o = gst_video_frame_map(&fo, &oi, out, GST_MAP_READ);
    if (!have_i || !have_o) {
        __LOG(LOG_WARNING, "[%s][%s:%d] ch%u g2d crop check skipped: map failed (in:%d out:%d)",
              gc->tag, _FILE_, __LINE__, gc->ch, have_i, have_o);
        goto done;
    }
    {
        const gint ps = GST_VIDEO_FRAME_COMP_PSTRIDE(&fi, 0);
        /* 4바이트 형식의 채움/알파 바이트는 비교하지 않는다 */
        const gint cmp = (ps >= 4) ? 3 : ps;
        const guint8 *pi = (const guint8 *)GST_VIDEO_FRAME_PLANE_DATA(&fi, 0);
        const guint8 *po = (const guint8 *)GST_VIDEO_FRAME_PLANE_DATA(&fo, 0);
        const gint si = GST_VIDEO_FRAME_PLANE_STRIDE(&fi, 0);
        const gint so = GST_VIDEO_FRAME_PLANE_STRIDE(&fo, 0);
        guint differ = 0, total = 0;

        for (guint j = 0; j < G2D_CROP_CHECK_GRID; j++) {
            const guint row = (2 * j + 1) * gc->h / (2 * G2D_CROP_CHECK_GRID);
            for (guint i = 0; i < G2D_CROP_CHECK_GRID; i++) {
                const guint col = (2 * i + 1) * gc->w / (2 * G2D_CROP_CHECK_GRID);
                total++;
                if (memcmp(pi + (gsize)row * si + (gsize)(gc->x + col) * ps,
                           po + (gsize)row * so + (gsize)col * ps, cmp) != 0)
                    differ++;
            }
        }
        if (differ)
            __LOG(LOG_ERR,
                  "[%s][%s:%d] ch%u g2d crop check FAILED: %u of %u sample pixels differ from "
                  "the source region (x=%u, %ux%u) - the saved picture may not be this channel",
                  gc->tag, _FILE_, __LINE__, gc->ch, differ, total, gc->x, gc->w, gc->h);
        else
            __LOG(LOG_NOTICE, "[%s][%s:%d] ch%u g2d crop check ok: %u sample pixels match (x=%u, %ux%u)",
                  gc->tag, _FILE_, __LINE__, gc->ch, total, gc->x, gc->w, gc->h);
    }
done:
    if (have_i)
        gst_video_frame_unmap(&fi);
    if (have_o)
        gst_video_frame_unmap(&fo);
    if (icaps)
        gst_caps_unref(icaps);
    if (ocaps)
        gst_caps_unref(ocaps);
}

static GstPadProbeReturn g2d_crop_sink_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
    G2dCrop *gc = (G2dCrop *)user_data;

    if (!(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER)) {
        /* 이벤트: 흐름이 끊길 때 쥐고 있던 원본을 놓는다(보통은 이미 비어 있다). */
        if (GST_PAD_PROBE_INFO_TYPE(info) &
            (GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH)) {
            GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
            if (ev && (GST_EVENT_TYPE(ev) == GST_EVENT_EOS || GST_EVENT_TYPE(ev) == GST_EVENT_FLUSH_STOP))
                g2d_crop_drop_held(gc);
        }
        return GST_PAD_PROBE_OK;
    }

    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf)
        return GST_PAD_PROBE_OK;

    /* 메모리는 그대로 가리키고 버퍼 껍데기만 새로 만든다(tee 뒤라 원본에는 메타를 못 붙인다). */
    GstBuffer *cb = gst_buffer_new();
    gst_buffer_copy_into(cb, buf,
                         (GstBufferCopyFlags)(GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS |
                                              GST_BUFFER_COPY_META),
                         0, -1);
    const guint n = gst_buffer_n_memory(buf);
    for (guint i = 0; i < n; i++)
        gst_buffer_append_memory(cb, gst_memory_ref(gst_buffer_peek_memory(buf, i)));

    GstVideoCropMeta *cm = gst_buffer_get_video_crop_meta(cb);
    if (!cm)
        cm = gst_buffer_add_video_crop_meta(cb);
    if (!cm) {
        /* 메타를 붙이지 못하면 원본을 그대로 보낸다(첫 프레임 확인이 오류로 알린다). */
        gst_buffer_unref(cb);
        return GST_PAD_PROBE_OK;
    }
    cm->x = gc->x;
    cm->y = 0;
    cm->width = gc->w;
    cm->height = gc->h;

    /* 원본의 참조를 넘겨받아 G2D 가 출력을 낼 때까지 쥔다. 앞 프레임이 출력 없이 끝났으면
     * 그 원본이 남아 있으니 여기서 놓는다. */
    g_mutex_lock(&gc->lock);
    GstBuffer *old = gc->held;
    gc->held = buf;
    g_mutex_unlock(&gc->lock);
    if (old)
        gst_buffer_unref(old);

    GST_PAD_PROBE_INFO_DATA(info) = cb;
    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn g2d_crop_src_probe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
    G2dCrop *gc = (G2dCrop *)user_data;
    GstBuffer *out = GST_PAD_PROBE_INFO_BUFFER(info);

    g_mutex_lock(&gc->lock);
    GstBuffer *orig = gc->held;
    gc->held = NULL;
    g_mutex_unlock(&gc->lock);

    if (orig) {
        if (out && g_atomic_int_compare_and_exchange(&gc->checked, 0, 1))
            g2d_crop_check_first(gc, pad, orig, out);
        gst_buffer_unref(orig);
    }
    return GST_PAD_PROBE_OK;
}

gboolean g2d_crop_install(GstElement *convert, guint x, guint width, guint height,
                          const gchar *tag, guint ch)
{
    GstPad *sink = convert ? gst_element_get_static_pad(convert, "sink") : NULL;
    GstPad *src = convert ? gst_element_get_static_pad(convert, "src") : NULL;

    if (!sink || !src || width == 0 || height == 0) {
        __LOG(LOG_CRIT, "[%s][%s:%d] ch%u g2d crop install failed (sink:%p src:%p %ux%u)",
              tag ? tag : "GST", _FILE_, __LINE__, ch, (void *)sink, (void *)src, width, height);
        if (sink)
            gst_object_unref(sink);
        if (src)
            gst_object_unref(src);
        return FALSE;
    }

    G2dCrop *gc = g_new0(G2dCrop, 1);
    g_mutex_init(&gc->lock);
    gc->ref = 2;
    gc->x = x;
    gc->w = width;
    gc->h = height;
    gc->ch = ch;
    g_strlcpy(gc->tag, tag ? tag : "GST", sizeof(gc->tag));
    gc->sinkpad = sink;   /* 프로브가 이 패드에 달려 있는 동안만 쓴다 */

    gst_pad_add_probe(sink,
                      (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
                                        GST_PAD_PROBE_TYPE_EVENT_FLUSH),
                      g2d_crop_sink_probe, gc, g2d_crop_unref);
    gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_BUFFER, g2d_crop_src_probe, gc, g2d_crop_unref);

    __LOG(LOG_NOTICE, "[%s][%s:%d] ch%u g2d crop ON (x=%u, %ux%u)", gc->tag, _FILE_, __LINE__, ch, x,
          width, height);
    gst_object_unref(sink);
    gst_object_unref(src);
    return TRUE;
}

gboolean g2d_crop_encoder_enabled(guint pair)
{
    if (pair >= G_N_ELEMENTS(cmdArg.crop_en)) return FALSE;
    return cmdArg.crop_en[pair] && cmdArg.g2d_crop && !cmdArg.overlay_en && !cmdArg.dual_enc;
}

gboolean capture_direct_yuv_enabled(guint pair, const gchar **reason)
{
    const gchar *why = NULL;

    if (reason) *reason = NULL;
    if (!cmdArg.cap.direct_yuv) return FALSE;   /* 키가 꺼져 있다: 알릴 것이 없다 */

    if (!cmdArg.stream_en[STREAM_CAP])
        why = "capture is off";
    else if (pair >= G_N_ELEMENTS(cmdArg.crop_en) || !cmdArg.crop_en[pair])
        why = "only one channel of this pair is on (no dual-wide frame for G2D to copy a channel out of)";
    /* 캡처 묶음이 CAP_ENC_TURBO 를 고르는 것과 같은 비교다(captureBin.cpp 의 CaptureBin::init) */
    else if (!(g_strcmp0(cmdArg.cap.encoder, "turbo") == 0 || g_strcmp0(cmdArg.cap.encoder, "turbojpeg") == 0 ||
               g_strcmp0(cmdArg.cap.encoder, "turbojpg") == 0))
        why = "the capture encoder is not turbo";
    else if (!cmdArg.cap.g2d_crop)
        why = "capture.g2d_crop is off";
    else if (cmdArg.cap.instant == CAP_INSTANT_REF || cmdArg.cap.instant == CAP_INSTANT_COPY)
        why = "instant capture (capture.instant) is on";

    if (reason) *reason = why;
    return why == NULL;
}

gboolean g2d_copy_enabled(guint pair, const gchar **reason)
{
    const gchar *why = NULL;

    if (reason) *reason = NULL;
    if (!cmdArg.g2d_copy) return FALSE;   /* 키가 꺼져 있다: 알릴 것이 없다 */

    if (!g2d_crop_encoder_enabled(pair))
        why = "the encoder crop is not done by G2D (g2d_crop off, overlay or dual_enc)";
    /* 캡처가 변환 앞(teeRaw)에서 갈라지면 이 표기와 상관없다. 변환 뒤(teeCrop)에서 받으면 캡처 G2D 가
     * YUY2 를 RGBx 로 바꿔야 하므로, 그 G2D 출력이 RGBx 로 고정된 연결(jpeg·turbo + capture.g2d_crop)만 받는다.
     * 인코더 문자열 비교는 CaptureBin::init 이 raw·png 를 고르는 것과 같다(그 밖의 값은 jpeg 로 간다). */
    else if (cmdArg.stream_en[STREAM_CAP] && !capture_direct_yuv_enabled(pair, NULL)) {
        if (!cmdArg.cap.g2d_crop)
            why = "capture.g2d_crop is off (the capture videocrop link is not pinned to RGBx or not tested with the copy)";
        else if (g_strcmp0(cmdArg.cap.encoder, "raw") == 0 || g_strcmp0(cmdArg.cap.encoder, "png") == 0)
            why = "the capture encoder is raw or png";
    }

    if (reason) *reason = why;
    return why == NULL;
}
