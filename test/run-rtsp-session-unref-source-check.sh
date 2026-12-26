#!/bin/bash
# RTSP 영상이 준비될 때 받은 RTP 세션을 돌려주는지 확인한다 (이슈 #191).
#
# gst_rtsp_stream_get_rtpsession() 은 참조를 하나 늘려서 돌려주므로, 다 쓴 쪽이 unref 해야 한다.
# 빠지면 영상을 새로 열 때마다 세션 객체가 하나씩 남는다.
# rtspServerBin.cpp 의 media_prepared_cb() 를 소스에서 그대로 꺼내 컴파일하고 실행해 참조 수를 센다.
# 라이브러리 함수만 흉내 낸다. SDK·GStreamer·보드가 필요 없다.
#   RTSP_SRC=<dir>  이 소스 대신 다른 작업본의 소스를 시험한다(수정 전 코드 대조용).
set -euo pipefail

cd "$(dirname "$0")/.."
SRC="${RTSP_SRC:-.}"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

python3 - "$SRC" "$BUILD_DIR/session_test.cpp" <<'PY'
import sys
from pathlib import Path

source = (Path(sys.argv[1]) / 'rtspServerBin.cpp').read_text(encoding='utf-8')
signature = 'static void media_prepared_cb('
start = source.find(signature)
if start < 0:
    raise SystemExit(f'missing production code: {signature}')
pos = source.index('{', start) + 1
depth = 1
while depth:
    if pos >= len(source):
        raise SystemExit(f'unterminated production code: {signature}')
    depth += {'{': 1, '}': -1}.get(source[pos], 0)
    pos += 1

Path(sys.argv[2]).write_text('''#include <cstdio>
#define _FILE_ "rtspServerBin.cpp"
#define LOG_NOTICE 5
#define __LOG(level, ...) snprintf(log_line, sizeof(log_line), __VA_ARGS__)
typedef unsigned int guint;
struct GObject { int refs; };
struct GstRTSPStream { GObject *session; };
struct GstRTSPMedia { guint n; GstRTSPStream **streams; };
static char log_line[512];
static int null_unrefs;

static guint gst_rtsp_media_n_streams(GstRTSPMedia *media) { return media->n; }
static GstRTSPStream *gst_rtsp_media_get_stream(GstRTSPMedia *media, guint i) {
  return media->streams[i];
}
static GObject *gst_rtsp_stream_get_rtpsession(GstRTSPStream *stream) {
  if (stream->session)
    stream->session->refs++;
  return stream->session;
}
void g_object_unref(void *object) {
  if (!object)
    null_unrefs++;
  else
    ((GObject *)object)->refs--;
}

''' + source[start:pos] + '''

int main() {
  /* 라이브러리가 쥔 참조 1 개에서 시작한다. 세션 없는 스트림과 없는 스트림도 섞는다. */
  GObject first = {1}, last = {1};
  GstRTSPStream with_first = {&first}, without = {NULL}, with_last = {&last};
  GstRTSPStream *streams[] = {&with_first, &without, NULL, &with_last};
  GstRTSPMedia media = {4, streams};
  int fail = 0;

  for (int opened = 1; opened <= 3; opened++)
    media_prepared_cb(&media);

  if (first.refs != 1 || last.refs != 1) {
    printf("FAIL: 영상을 3번 연 뒤 세션 참조가 %d, %d 개다 (1 개여야 함)\\n", first.refs, last.refs);
    fail = 1;
  }
  if (null_unrefs) {
    printf("FAIL: 세션이 없는 스트림에서 NULL 을 %d번 unref 했다\\n", null_unrefs);
    fail = 1;
  }
  if (!fail)
    printf("PASS: 영상을 3번 열어도 세션 참조가 늘지 않고, 세션이 없으면 unref 하지 않는다\\n");
  return fail;
}
''', encoding='utf-8')
PY

g++ -Wall -o "$BUILD_DIR/session_test" "$BUILD_DIR/session_test.cpp"
"$BUILD_DIR/session_test"
