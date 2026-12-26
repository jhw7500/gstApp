#!/bin/bash
# RTSP 채널을 여는 동안 appsrc 에 화면을 너무 일찍 넣지 않는지 확인한다 (이슈 #192).
#
# do-timestamp=1 인 appsrc 는 넣는 순간 `시계 - base_time` 을 PTS 로 찍는다. PLAYING 으로 갈 때 시계가 먼저 오고
# base_time 은 나중에 들어가므로, 그 사이에 넣은 화면의 PTS 는 장비가 켜져 있던 시간이 된다. sink 가 그 시각까지
# 기다려 채널이 멈춘다. rtspServerBin.cpp 의 new_sample_handler() 와 request_keyframe() 을 소스에서 그대로 꺼내
# 컴파일하고, 상태가 바뀌는 순서대로 화면을 넣어 본다. GStreamer 는 이 시험에 필요한 만큼만 흉내 낸다.
# SDK·GStreamer·보드가 필요 없다.
#   RTSP_SRC=<dir>  이 소스 대신 다른 작업본의 소스를 시험한다(수정 전 코드 대조용).
set -euo pipefail

cd "$(dirname "$0")/.."
SRC="${RTSP_SRC:-.}"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

python3 - "$SRC" "$BUILD_DIR/appsrc_test.cpp" <<'PY'
import re
import sys
from pathlib import Path

source = (Path(sys.argv[1]) / 'rtspServerBin.cpp').read_text(encoding='utf-8')


def function(signature, required=True):
    start = source.find(signature)
    if start < 0:
        if not required:
            return ''
        raise SystemExit(f'missing production code: {signature}')
    end = source.find('\n}\n', start)
    if end < 0:
        raise SystemExit(f'unterminated production code: {signature}')
    return source[start:end + 3]


interval = re.search(r'^#define RTSP_KICK_MIN_INTERVAL_US .*$', source, re.M)
if not interval:
    raise SystemExit('missing production code: RTSP_KICK_MIN_INTERVAL_US')
# 두 채널 모두 화면을 넣는 곳은 이 함수 하나여야 한다. 다른 곳에서 넣으면 이 시험이 그 길을 보지 못한다.
pushes = source.count('gst_app_src_push_buffer(') + source.count('"push-buffer"')
handler = function('static GstFlowReturn new_sample_handler(')
if pushes != handler.count('gst_app_src_push_buffer(') + handler.count('"push-buffer"'):
    raise SystemExit('appsrc is fed outside new_sample_handler()')

header = (Path(sys.argv[1]) / 'rtspServerBin.h').read_text(encoding='utf-8')
data = re.search(r'^typedef struct _RtspServerData\n\{.*?^\} RtspServerData;', header, re.M | re.S)
if not data:
    raise SystemExit('missing production code: RtspServerData')

Path(sys.argv[2]).write_text(r'''#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
/* --- GLib 와 GStreamer 흉내 --- */
typedef int gboolean; typedef int gint; typedef unsigned guint; typedef char gchar; typedef void *gpointer;
typedef int64_t gint64; typedef uint64_t guint64; typedef uint64_t GstClockTime; typedef unsigned char guint8;
#define TRUE 1
#define FALSE 0
#define G_USEC_PER_SEC 1000000
#define G_GUINT64_FORMAT "lu"
#define G_GSIZE_FORMAT "zu"
#define GST_TIME_FORMAT "s"
#define GST_TIME_ARGS(t) ((void)(t), "")
#define GST_CLOCK_TIME_NONE ((GstClockTime)-1)
#define GST_CLOCK_TIME_IS_VALID(t) ((t) != GST_CLOCK_TIME_NONE)
#define _FILE_ "rtspServerBin.cpp"
enum { LOG_CRIT, LOG_ERR, LOG_WARNING, LOG_NOTICE, LOG_INFO };
#define __LOG(level, ...) snprintf(log_line, sizeof(log_line), __VA_ARGS__)
static char log_line[2048];
#define MAX_CHANNEL 4
#define ENC_H265 "h265"
enum GstState { GST_STATE_VOID_PENDING, GST_STATE_NULL, GST_STATE_READY, GST_STATE_PAUSED, GST_STATE_PLAYING };
enum GstFlowReturn { GST_FLOW_OK = 0, GST_FLOW_FLUSHING = -2, GST_FLOW_ERROR = -5 };
struct GMutex { int held; };
static void g_mutex_lock(GMutex *m) { if (m->held++) { printf("FAIL: 잠금을 쥔 채 다시 잠갔다\n"); exit(1); } }
static void g_mutex_unlock(GMutex *m) { m->held--; }
#define g_atomic_int_get(p) (*(p))
#define g_atomic_int_set(p, v) (*(p) = (v))
#define g_strcmp0 strcmp
struct GstCaps { int refs; };
struct GstMemory { guint flags; struct { const char *mem_type; } *allocator; };
struct GstBuffer { GstClockTime pts; gboolean delta; int refs; };
struct GstSample { GstBuffer *buffer; int refs; };
struct GstClock { int refs; };
struct Pushed { GstClockTime pts; gboolean delta; };
/* base_time 은 PLAYING 으로 가는 도중에 들어간다. 그 전에는 0 이다. */
struct GstElement { GstState state; gboolean has_clock; GstClockTime base_time; int refs; int object_lock; std::vector<Pushed> *pushed; };
typedef GstElement GstAppSrc; typedef GstElement GstAppSink; typedef void GstEvent;
#define GST_APP_SRC(e) (e)
#define GST_APP_SINK(e) (e)
#define GST_STATE(e) ((e)->state)
#define GST_OBJECT_LOCK(e) ((e)->object_lock++)
#define GST_OBJECT_UNLOCK(e) ((e)->object_lock--)
#define GST_BUFFER_PTS(b) ((b)->pts)
#define GST_BUFFER_PTS_IS_VALID(b) GST_CLOCK_TIME_IS_VALID((b)->pts)
#define GST_BUFFER_FLAG_DELTA_UNIT 1
#define GST_BUFFER_FLAG_IS_SET(b, f) ((b)->delta)
#define GST_BUFFER_COPY_MEMORY 0
#define GST_MEMORY_FLAGS(m) ((m)->flags)
#define GST_MEMORY_FLAG_NO_SHARE 1
static GstClockTime uptime;               /* 장비가 켜져 있던 시간 = 단조 시계 */
static GstSample *next_sample;
static int key_requests;
static gint64 g_get_monotonic_time() { return (gint64)(uptime / 1000); }
static GstClockTime gst_util_get_timestamp() { return uptime; }
static GstSample *gst_app_sink_pull_sample(GstElement *) { return next_sample; }
static GstBuffer *gst_sample_get_buffer(GstSample *s) { return s->buffer; }
static GstCaps *gst_sample_get_caps(GstSample *) { return NULL; }
static void gst_sample_unref(GstSample *s) { s->refs--; }
static gboolean gst_caps_is_equal(GstCaps *, GstCaps *) { return TRUE; }
static GstCaps *gst_caps_copy(GstCaps *c) { return c; }
static void gst_caps_unref(GstCaps *) {}
static gchar *gst_caps_to_string(GstCaps *) { return strdup(""); }
static gchar *g_strdup(const char *s) { return strdup(s); }
static void g_free(void *p) { free(p); }
static void g_object_set(GstElement *, const char *, GstCaps *, void *) {}
static GstElement *gst_object_ref(GstElement *e) { e->refs++; return e; }
static void gst_object_unref(GstElement *e) { e->refs--; }
static void gst_object_unref(GstClock *) {}
static GstClock *gst_element_get_clock(GstElement *) { return NULL; }
static GstClockTime gst_clock_get_time(GstClock *) { return uptime; }
static GstClockTime gst_element_get_base_time(GstElement *e) { return e->base_time; }
static GstBuffer *gst_buffer_copy_region(GstBuffer *b, int, int, int) { return new GstBuffer{GST_CLOCK_TIME_NONE, b->delta, 1}; }
static void gst_buffer_unref(GstBuffer *b) { delete b; }
static void *gst_buffer_add_reference_timestamp_meta(GstBuffer *, GstCaps *, GstClockTime, GstClockTime) { return NULL; }
static guint gst_buffer_n_memory(GstBuffer *) { return 0; }
static GstMemory *gst_buffer_peek_memory(GstBuffer *, int) { return NULL; }
static size_t gst_buffer_get_size(GstBuffer *) { return 0; }
static GstEvent *gst_video_event_new_upstream_force_key_unit(GstClockTime, gboolean, guint) { return NULL; }
static gboolean gst_element_send_event(GstElement *, GstEvent *) { key_requests++; return TRUE; }
/* gst_app_src_push_internal() 의 do-timestamp 와 같다: 시계가 있으면 `시계 - base_time`. */
static GstFlowReturn gst_app_src_push_buffer(GstElement *e, GstBuffer *b) {
  if (e->state <= GST_STATE_READY) { delete b; return GST_FLOW_FLUSHING; }
  e->pushed->push_back({e->has_clock ? uptime - e->base_time : GST_CLOCK_TIME_NONE, b->delta});
  delete b;
  return GST_FLOW_OK;
}
/* --- 측정용 추적과 SEI 는 꺼 둔다 --- */
struct RtspSyncTrace { GstCaps *reference; };
struct RtspSyncGeneration { int refs; };
static RtspSyncGeneration *rtsp_sync_generation_ref(RtspSyncGeneration *g) { return g; }
static void rtsp_sync_generation_unref(RtspSyncGeneration *) {}
static gboolean rtsp_sync_generation_is_active(RtspSyncGeneration *) { return FALSE; }
static RtspSyncTrace *rtsp_generation_trace(RtspSyncGeneration *) { return NULL; }
static gboolean rtsp_sync_bridge_input(RtspSyncTrace *, GstBuffer *, gboolean, gboolean, gboolean, gboolean) { return FALSE; }
static void rtsp_sync_record_copy(RtspSyncTrace *, gboolean, gboolean, gboolean, gboolean) {}
static void rtsp_sync_record_push(RtspSyncTrace *, gboolean, GstFlowReturn) {}
static void rtsp_sync_record_frame_id_sei(RtspSyncTrace *, gboolean, gboolean, GstClockTime) {}
static gboolean rtsp_frame_id_sei_enabled() { return FALSE; }
struct CmdArg { const char *enc; } cmdArg = {ENC_H265};
static gboolean rtsp_frame_id_insertion_allowed(CmdArg *, guint, GstCaps *) { return FALSE; }
static gboolean rtsp_h265_annex_b_au_buffer(GstBuffer *) { return FALSE; }
static GstElement *pipeline;
static gboolean is_interrupted;
''' + data.group(0) + r'''
static GstBuffer *rtsp_frame_id_sei_insert(RtspServerData *, GstBuffer *, GstClockTime, GstCaps *) { return NULL; }

''' + interval.group(0) + '\n' + function('static void request_keyframe(RtspServerData *info) {') + \
    function('static gboolean rtsp_appsrc_is_playing(', required=False) + handler + r'''

/* --- 시험 --- */
static int fail;
static RtspServerData ch;
static GstElement kick;
static std::vector<Pushed> pushed;
static const GstClockTime MS = 1000000, UPTIME = 383560ull * 1000 * MS;

static void check(bool ok, const char *what) {
  if (!ok) { printf("FAIL: %s\n", what); fail = 1; }
}
static void frame(gboolean delta) {        /* 인코더가 화면 한 장을 준다. 33 ms 마다 */
  GstBuffer b = {uptime, delta, 1};
  GstSample s = {&b, 1};
  next_sample = &s;
  new_sample_handler(NULL, &ch);
  check(s.refs == 0, "sample 을 돌려주지 않았다");
  uptime += 33 * MS;
}
/* media_configure() 가 끝난 상태: appsrc 를 막 공개했고 파이프라인은 READY 다. */
static GstElement *open_media(guint8 channel) {
  static GstElement src;
  src = {GST_STATE_READY, FALSE, 0, 1, 0, &pushed};
  pushed.clear();
  ch.appsrc = &src;
  ch.ch = channel;
  ch.appsrc_full = 0;
  ch.wait_keyframe = channel < MAX_CHANNEL;
  ch.kick_sink = channel < MAX_CHANNEL ? &kick : NULL;
  return &src;
}
static void to_playing(GstElement *src) {
  src->base_time = uptime;                 /* bin 은 base_time 을 넣은 다음에 상태를 바꾼다 */
  src->state = GST_STATE_PLAYING;
}
static bool stamped_late(void) {
  for (const Pushed &p : pushed)
    if (p.pts > 3600ull * 1000 * MS) return true;
  return false;
}

int main() {
  uptime = UPTIME;
  for (guint8 channel : {(guint8)0, (guint8)MAX_CHANNEL}) {   /* 영상 채널과 소리 */
    const gboolean video = channel < MAX_CHANNEL;
    memset(&ch, 0, sizeof(ch));
    GstElement *src = open_media(channel);
    if (video) request_keyframe(&ch);      /* media_configure() 가 마지막에 하는 일 */
    key_requests = 0;
    src->state = GST_STATE_PAUSED;
    src->has_clock = TRUE;                 /* 시계는 왔고 base_time 은 아직 0 이다 */
    frame(FALSE);
    check(!stamped_late(), video ? "PLAYING 전에 넣은 영상의 PTS 가 장비가 켜져 있던 시간이다"
                                 : "PLAYING 전에 넣은 소리의 PTS 가 장비가 켜져 있던 시간이다");
    check(key_requests == 0, "PLAYING 이 되기 전에 키프레임을 요청했다");
    to_playing(src);
    pushed.clear();
    if (video) {
      frame(TRUE);
      check(pushed.empty(), "키프레임을 기다리는 동안 delta 화면을 넣었다");
      check(key_requests == 1, "버린 키프레임을 PLAYING 뒤에 바로 다시 요청하지 않았다");
    }
    frame(FALSE);
    check(pushed.size() == 1 && !pushed[0].delta && pushed[0].pts < 1000 * MS, "PLAYING 뒤의 첫 화면을 넣지 않았다");
    if (video) {
      frame(TRUE);
      check(pushed.size() == 2, "키프레임 뒤의 delta 화면을 넣지 않았다");
    }

    /* 보던 사람이 PAUSE 했다가 다시 PLAY 한다. */
    src->state = GST_STATE_PAUSED;
    pushed.clear();
    frame(video);
    check(pushed.empty(), "PAUSED 인 appsrc 에 넣었다");
    uptime += 5000 * MS;
    to_playing(src);
    if (video) {
      frame(TRUE);
      check(pushed.empty(), "빠진 화면이 있는데 키프레임 전의 delta 화면을 넣었다");
    }
    frame(FALSE);
    check(pushed.size() == 1 && pushed[0].pts < 1000 * MS, "다시 PLAYING 이 된 뒤 화면을 넣지 않았다");

    /* 매체를 닫는다: 상태가 먼저 내려가고 appsrc 는 나중에 비워진다. 바로 다시 연다. */
    uptime += 5000 * MS;
    key_requests = 0;
    src->state = GST_STATE_NULL;
    frame(video);
    ch.appsrc = NULL;
    frame(video);
    frame(video);
    check(key_requests == 0, "보는 사람이 없는데 키프레임을 요청했다");
    check(src->refs == 1 && src->object_lock == 0 && ch.lock.held == 0, "참조나 잠금을 돌려주지 않았다");
    if (video) {
      open_media(channel);
      request_keyframe(&ch);
      check(key_requests == 1, "다시 연 채널의 키프레임 요청이 1초 제한에 걸렸다");
    }
  }
  if (!fail)
    printf("PASS: PLAYING 이 되기 전에는 appsrc 에 넣지 않고, 그 뒤 키프레임부터 넣는다\n");
  return fail;
}
''', encoding='utf-8')
PY

g++ -Wall -Wno-unused-function -Wno-unused-variable -o "$BUILD_DIR/appsrc_test" "$BUILD_DIR/appsrc_test.cpp"
"$BUILD_DIR/appsrc_test"
