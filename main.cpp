/*
 *
 * Cantops main.cpp support
 *
 * Copyright (C)2023 Cantops, Inc. All rights reserved.
 *
 * Author:
 *   jhw <hwjo@cantops.biz>, 2023/09/18
 *
 * Description:
 */

#include "aes.h"
#include "audioBin.h"
#include "captureBin.h"
#include "encoderBin.h"
#include "healthProducer.h"
#include "ipc.h"
#include "max9296Prepare.h"
#include "muxSinkBin.h"
#include "parser.h"
#include "recordBin.h"
#include "rtspServerBin.h"
#include "tcpServer.h"
#include "testBin.h"
#include "util.h"
#include "videoBin.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <unistd.h>
#include <execinfo.h> // For backtrace

#define APP_VERSION "3.0"
#define MAX_SNAPBACK_DRIFT_MS 30000
#define MIN_SPLIT_INTERVAL_SEC 5
#define SNAP_BACK_GRACE_PERIOD_MS 58000
#define MILLISECONDS_IN_MINUTE 60000
/* 분할 직후 ~ 새 조각 open(format_location) 전까지의 '값 없음' 표식.
 * split_msec 은 분 내 오프셋이라 항상 0..59999 이므로 음수는 충돌하지 않는다. */
#define SPLIT_MSEC_UNSET (-1)
#define CAM_STATE_RECORDING_DIR "/tmp/cam_state/recording"
#define CAM_STATE_RECORDING_ACTUAL_FILE CAM_STATE_RECORDING_DIR "/start_video_time_actual"

#define SEGFAULT_DEBUG
#define RECORDBIN_ENABLE
#define RTSPSERVERBIN_ENABLE
#define AUDIOBIN_ENABLE
#define SPLIT_TIME_RECOVERY

typedef struct _FragmentClosedEvent {
  gint ch;
  gchar *location;
  GstClockTime running_time;
  GstClockTime duration;
  gboolean in_use; // 풀 관리용 플래그
} FragmentClosedEvent;

#define MAX_EVENT_POOL_SIZE 16
static FragmentClosedEvent event_pool[MAX_EVENT_POOL_SIZE];
static GMutex pool_mutex;

// 드라이버 sysfs에서 읽은 disconnect 비트마스크 (bit0=ch0, bit1=ch1, bit2=ch2, bit3=ch3)
int g_link_disconnect_mask = 0;

/* 파이프라인이 ASYNC_DONE(preroll 완료)에 도달했는지. sink 중 하나라도 버퍼를
 * 받지 못하면 여기 도달하지 못하고 파일이 하나도 생기지 않는다. */
static gboolean g_async_done_seen = FALSE;

/* bus watch 가 EOS 메시지를 이미 받았는지. 받았으면 bin 이 EOS 를 다시 올리지
 * 않으므로 종료 시 EOS 대기를 건너뛴다. */
static gboolean g_eos_msg_seen = FALSE;

#define LINK_STATUS_RECHECK_SEC 5   /* PLAYING 후 link_status 재확인 시점 */
#define PLAYING_WATCH_SEC       15  /* PLAYING 요청 후 preroll 완료 감시 시점 */
#define EOS_WAIT_SEC            3   /* 종료 시 EOS 전송 후 bus EOS 대기 한도 */

/* link_status 는 3상태다: 0=connected, >0=disconnect, <0/읽기실패=unverified.
 * unverified 를 disconnect 로 뭉개면 멀쩡한 채널을 정렬 판정에서 배제해 버리고,
 * connected 로 뭉개면 끊긴 채널을 계속 물고 간다. 그래서 미확인은 이전 판정을 유지한다.
 * 드라이버는 STREAMON(= PLAYING 전이) 때 max9296_load_regs() 에서 이 값을 채우므로
 * PLAYING 이전 읽기는 -1(미확인)이 정상이며, 그래서 PLAYING 이후 재확인이 필요하다. */
static void update_link_disconnect_mask(VideoBin *vb, const gchar *phase) {
  static const char *sysfs_link[] = {
      "/sys/bus/i2c/devices/2-0048/link_status",  // CSI0 (i2c2, ch0/ch1)
      "/sys/bus/i2c/devices/1-0048/link_status",  // CSI1 (i2c1, ch2/ch3)
  };

  for (int idx = 0; idx < MAX_VIDEO_SRC; idx++) {
    if (vb[idx].be.bin == NULL) continue;

    int link_val = -1;
    const gchar *how = "read fail";
    int fd = open(sysfs_link[idx], O_RDONLY);
    if (fd < 0) {
      how = "open fail";
    } else {
      char buf[16] = {0};
      int n = read(fd, buf, sizeof(buf) - 1);
      close(fd);
      if (n > 0) {
        link_val = atoi(buf);
        how = "sysfs";
      }
    }

    int mask_bits = (0x3 << (idx * 2));
    const gchar *state;
    if (link_val < 0) {
      state = "unverified";  /* 이전 판정 유지 - disconnect 로 취급하지 않는다 */
    } else if (link_val > 0) {
      g_link_disconnect_mask |= mask_bits;
      state = "disconnect";
    } else {
      g_link_disconnect_mask &= ~mask_bits;
      state = "connected";
    }

    __LOG((link_val > 0) ? LOG_WARNING : LOG_NOTICE,
          "[GST][%s:%d] CSI%d(ch%d/ch%d) link_status=%d (%s via %s) phase=%s mask=0x%x",
          _FILE_, __LINE__, idx, idx * 2, idx * 2 + 1, link_val, state, how,
          phase, g_link_disconnect_mask);
  }
}

static gboolean link_status_recheck_cb(gpointer data) {
  update_link_disconnect_mask((VideoBin *)data, "post-playing");
  return G_SOURCE_REMOVE;
}

/* PLAYING 을 요청했는데도 preroll 이 끝나지 않으면 파일이 하나도 안 생긴다.
 * 지금까지 이 실패는 'Got async-done message' 로그의 '부재' 로만 드러나서
 * 정상 로그와 대조해야만 알 수 있었다. */
static gboolean playing_watch_cb(gpointer data) {
  if (!g_async_done_seen) {
    __LOG(LOG_ERR,
          "[GST][%s:%d] pipeline NOT prerolled %ds after PLAYING request (no ASYNC_DONE)"
          " - some sink never received a buffer, so no files will be created."
          " Check the per-channel 'NO DATA' warnings to find which source is dead.",
          _FILE_, __LINE__, PLAYING_WATCH_SEC);
  }
  return G_SOURCE_REMOVE;
}

static GAsyncQueue *fragment_closed_queue = NULL;
static GThread *fragment_closed_thread = NULL;

static gpointer fragment_closed_worker(gpointer data) {
  MuxSinkBin *msBin = (MuxSinkBin *)data;

  while (TRUE) {
    FragmentClosedEvent *ev =
        (FragmentClosedEvent *)g_async_queue_pop(fragment_closed_queue);
    if (!ev)
      continue;

    if (ev->ch < 0) {
      // 종료 시그널 (이벤트 풀에 속하지 않은 더미 객체인 경우 처리)
      if (!ev->in_use) g_free(ev); 
      break;
    }

    msBin[ev->ch].handleFragmentClosed(ev->location, ev->running_time, ev->duration);
    healthProducerNoteFragmentClosed(ev->ch, ev->location);

    // 객체 반환 (풀로 복구)
    if (ev->location) {
      g_free(ev->location);
      ev->location = NULL;
    }
    g_mutex_lock(&pool_mutex);
    ev->in_use = FALSE;
    g_mutex_unlock(&pool_mutex);
  }
  return NULL;
}

static void start_fragment_closed_worker(MuxSinkBin *msBin) {
  if (fragment_closed_queue)
    return;

  fragment_closed_queue = g_async_queue_new();
  fragment_closed_thread =
      g_thread_new("fragment-closed-worker", fragment_closed_worker, msBin);
}

static void stop_fragment_closed_worker() {
  if (!fragment_closed_queue)
    return;

  FragmentClosedEvent *ev = g_new0(FragmentClosedEvent, 1);
  ev->ch = -1;
  g_async_queue_push(fragment_closed_queue, ev);

  if (fragment_closed_thread) {
    g_thread_join(fragment_closed_thread);
    fragment_closed_thread = NULL;
  }

  g_async_queue_unref(fragment_closed_queue);
  fragment_closed_queue = NULL;
}

static void mirrorStartVideoTimeActual(const gchar *value) {
  if (value == NULL || value[0] == '\0')
    return;

  /* 이미 값이 있으면 덮어쓰지 않음 (첫 프래그먼트만 기록) */
  gchar *existing = NULL;
  if (g_file_get_contents(CAM_STATE_RECORDING_ACTUAL_FILE, &existing, NULL, NULL)) {
    gboolean has_value = (existing[0] != '\0');
    g_free(existing);
    if (has_value)
      return;
  }

  /* 파일 기반 cam_state: 단순 파일 쓰기 */
  GError *err = NULL;
  if (!g_file_set_contents(CAM_STATE_RECORDING_ACTUAL_FILE, value, -1, &err)) {
    __LOG(LOG_ERR, "[GST][%s:%d] cam_state actual write failed: %s",
          _FILE_, __LINE__, err ? err->message : "unknown");
    if (err)
      g_error_free(err);
  }
}
// MuxSinkBin muxSinkBin[MAX_CHANNEL];
gboolean config_camera(gpointer user_data);

void handle_sigsegv(int sig) {
  void *array[10];
  size_t size;

  __LOG(LOG_CRIT, "[GST][%s:%d] Caught Segmentation Fault (signal %d)!", _FILE_, __LINE__, sig);
  
  // get void*'s for all entries on the stack
  size = backtrace(array, 10);

  // print out all the frames to stderr
  fprintf(stderr, "Error: signal %d:\n", sig);
  backtrace_symbols_fd(array, size, STDERR_FILENO);
  
  exit(1);
}

void handle_sigint(int sig) {
  // g_print("Caught signal %d, sending EOS to pipeline\n", sig);
  __LOG(LOG_EMERG, "[GST][%s:%d] Caught signal %d, sending EOS to pipeline",
        _FILE_, __LINE__, sig);
  gst_element_send_event(pipeline, gst_event_new_eos());
}

gboolean bus_message_parse(GstBus *bus, GstMessage *message, gpointer data) {
  gchar *str = NULL;
  static guint8 cam_cnt = 0;
  static GstState state = GST_STATE_VOID_PENDING;
  GstMessageType mType = GST_MESSAGE_TYPE(message);

  // [최적화] 고주파 비관심 메시지를 switch문 진입 전 한꺼번에 필터링
  if (mType & (GST_MESSAGE_QOS | GST_MESSAGE_TAG | GST_MESSAGE_STREAM_STATUS))
    return TRUE;

  switch (mType) {
  case GST_MESSAGE_STATE_CHANGED: {
    GstState old_state, new_state, pending_state;
    gst_message_parse_state_changed(message, &old_state, &new_state,
                                    &pending_state);
    if (state != old_state) {
      state = old_state;
      const gchar *oldn = gst_element_state_get_name(old_state);
      const gchar *newn = gst_element_state_get_name(new_state);

      str = g_strdup_printf("%s_%s_%s", gst_element_get_name(pipeline), oldn,
                            newn);
      GST_DEBUG_BIN_TO_DOT_FILE(GST_BIN(pipeline), GST_DEBUG_GRAPH_SHOW_ALL,
                                str);
    }
    __LOG(LOG_DEBUG, "[GST][%s:%d] from %s to %s int %s", _FILE_, __LINE__,
          gst_element_state_get_name(old_state),
          gst_element_state_get_name(new_state), GST_OBJECT_NAME(message->src));
    break;
  }

  case GST_MESSAGE_ERROR: {
    GError *err;
    gchar *debug;
    gst_message_parse_error(message, &err, &debug);
    if (err) {
      __LOG(LOG_ERR, "[GST][%s:%d] err(%d) %s from element(%s)", _FILE_,
            __LINE__, err->code, err->message, GST_MESSAGE_SRC_NAME(message));
      healthProducerNotePipelineError(err->message);
      if (safe_write_file("/tmp/gst_err", err->message) < 0)
        __LOG(LOG_ERR, "[GST][%s:%d] err writing to /tmp/gst_err", _FILE_,
              __LINE__);
      g_error_free(err);
    }
    if (debug) {
      __LOG(LOG_ERR, "[GST][%s:%d] error debug : %s\n", __FILE__, __LINE__,
            (debug) ? debug : "none");
      if (safe_write_file("/tmp/gst_err", debug) < 0)
        __LOG(LOG_ERR, "[GST][%s:%d] err writing to /tmp/gst_err", _FILE_,
              __LINE__);
      g_free(debug);
    }
    gst_element_send_event(pipeline, gst_event_new_eos());
    break;
  }

  case GST_MESSAGE_EOS: {
    __LOG(LOG_EMERG, "[GST][%s:%d] GST_MESSAGE_EOS", _FILE_, __LINE__);
    g_eos_msg_seen = TRUE;
    if (is_interrupted) {
      cam_cnt++;
      g_main_loop_quit(loop);
    } else {
      is_interrupted = TRUE;
      g_main_loop_quit(loop);
    }
    break;
  }

  case GST_MESSAGE_ELEMENT: {
    const GstStructure *structure = gst_message_get_structure(message);
    if (gst_structure_has_name(structure, "splitmuxsink-fragment-opened")) {
      const gchar *location =
          g_value_get_string(gst_structure_get_value(structure, "location"));
      GstClockTime running_time = GST_CLOCK_TIME_NONE;
      const GValue *rv = gst_structure_get_value(structure, "running-time");
      if (rv)
        running_time = g_value_get_uint64(rv);

      GDateTime *datetime = g_date_time_new_now_local();
      if (datetime) {
        gchar *date_str = g_date_time_format(datetime, "%Y%m%d %H:%M:%S");
        if (date_str) {
          mirrorStartVideoTimeActual(date_str);
          g_free(date_str);
        }
        g_date_time_unref(datetime);
      }

      // 해당 채널의 MuxSinkBin에 전달하여 통합 로그 출력 및 시간 기록
      ThreadArgs *tArgs = (ThreadArgs *)data;
      MuxSinkBin *msBin = (MuxSinkBin *)tArgs->arg3;
      GstElement *src_element = (GstElement *)GST_MESSAGE_SRC(message);
      for (int i = 0; i < MAX_CHANNEL; i++) {
        if (msBin[i].be.sink == src_element) {
          msBin[i].handleFragmentOpened(location, running_time);
          break;
        }
      }
    } else if (gst_structure_has_name(structure,
                                      "splitmuxsink-fragment-closed")) {
      const gchar *location =
          g_value_get_string(gst_structure_get_value(structure, "location"));
      GstClockTime running_time = GST_CLOCK_TIME_NONE;
      GstClockTime duration = GST_CLOCK_TIME_NONE;

      const GValue *rv = gst_structure_get_value(structure, "running-time");
      if (rv) running_time = g_value_get_uint64(rv);
      const GValue *dv = gst_structure_get_value(structure, "duration");
      if (dv) duration = g_value_get_uint64(dv);

      ThreadArgs *tArgs = (ThreadArgs *)data;
      MuxSinkBin *msBin = (MuxSinkBin *)tArgs->arg3;
      GstElement *src_element = (GstElement *)GST_MESSAGE_SRC(message);
      for (int i = 0; i < MAX_CHANNEL; i++) {
        if (msBin[i].be.sink == src_element) {
          if (fragment_closed_queue) {
            // [최적화] 객체 풀링 사용
            FragmentClosedEvent *ev = NULL;
            g_mutex_lock(&pool_mutex);
            for (int k = 0; k < MAX_EVENT_POOL_SIZE; k++) {
              if (!event_pool[k].in_use) {
                ev = &event_pool[k];
                ev->in_use = TRUE;
                break;
              }
            }
            g_mutex_unlock(&pool_mutex);

            if (ev) {
              ev->ch = i;
              ev->location = g_strdup(location);
              ev->running_time = running_time;
              ev->duration = duration;
              g_async_queue_push(fragment_closed_queue, ev);
            } else {
              __LOG(LOG_ERR, "[GST][%s:%d] Event pool exhausted! direct handle", _FILE_, __LINE__);
              msBin[i].handleFragmentClosed(location, running_time, duration);
            }
          } else {
            msBin[i].handleFragmentClosed(location, running_time, duration);
          }
          break;
        }
      }
    } else
      __LOG(LOG_INFO, "[GST][%s:%d] %s", __FILE__, __LINE__,
            gst_structure_to_string(gst_message_get_structure(message)));
    break;
  }

  case GST_MESSAGE_NEW_CLOCK: {
    if (cmdArg.stream_en[STREAM_REC] || cmdArg.audio_en) {
      GDateTime *datetime = g_date_time_new_now_local();
      gchar *date_str = g_date_time_format(datetime, "%Y%m%d %H:%M:%S");
      if (safe_write_file(DEFAULT_START_VIDEO_TIME_PATH, date_str) < 0)
        __LOG(LOG_ERR, "[GST][%s:%d] Failed write start time", _FILE_, __LINE__);
      g_free(date_str);
      g_date_time_unref(datetime);
    }
    break;
  }

  case GST_MESSAGE_ASYNC_DONE:
  case GST_MESSAGE_STREAM_START:
    /* 최상위 파이프라인의 ASYNC_DONE 만 preroll 완료로 인정한다 (bin 도 올려보냄) */
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ASYNC_DONE &&
        pipeline != NULL && GST_MESSAGE_SRC(message) == GST_OBJECT(pipeline))
      g_async_done_seen = TRUE;
    __LOG(LOG_NOTICE, "[GST][%s:%d] Got %s message from %s", _FILE_, __LINE__,
          GST_MESSAGE_TYPE_NAME(message), GST_OBJECT_NAME(message->src));
    break;

  default:
    break;
  }

  if (str)
    g_free(str);

  return TRUE;
}

static void check_terminal_input(
    gpointer arg) //(gpointer arg0, gpointer arg1, gpointer arg2)
{
  gint bytesRead;
  gchar buffer[64];

  gint flags = fcntl(STDIN_FILENO, F_GETFL, 0);
  ParserClass *parser = ParserClass::getInstance();

  fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

  __LOG(LOG_NOTICE, "[TERMINAL][%s:%d] %s start", _FILE_, __LINE__,
        __FUNCTION__);

  do {
    g_usleep(10000);

    if (is_interrupted)
      break;

    bytesRead = read(STDIN_FILENO, buffer, sizeof(buffer));

    if (bytesRead > 0) {
      // buffer[bytesRead] = '\0';
      // g_print("Input: %s", buffer);
      parser->cmd_parser(buffer, bytesRead, arg);
    }

  } while (1);

  __LOG(LOG_NOTICE, "[TERMINAL][%s:%d] %s break", _FILE_, __LINE__,
        __FUNCTION__);

  return;
}

/* 강제 분할의 공통 기준점을 지금으로부터 얼마나 앞에 둘 것인가.
 * 너무 짧으면 이미 지나친 채널이 생겨 다음 자연 키프레임(GOP=1초)까지 밀리고,
 * 너무 길면 정각 대비 분할이 그만큼 늦어진다. 15fps 기준 3프레임. */
#define SPLIT_COMMON_RT_MARGIN_MS 200

/* 파이프라인 공통 running-time. 네 채널이 한 파이프라인에 있으므로 이 값 하나로
 * 강제 IDR 과 조각 경계를 같은 내용 지점에 맞출 수 있다.
 * 클럭이 아직 없으면(PLAYING 전) NONE 을 돌려 호출부가 종전 동작으로 되돌아간다. */
static GstClockTime split_common_running_time(void) {
  if (pipeline == NULL) return GST_CLOCK_TIME_NONE;
  GstClock *clk = gst_element_get_clock(pipeline);
  if (clk == NULL) return GST_CLOCK_TIME_NONE;
  GstClockTime now = gst_clock_get_time(clk);
  GstClockTime base = gst_element_get_base_time(pipeline);
  gst_object_unref(clk);
  if (!GST_CLOCK_TIME_IS_VALID(now) || !GST_CLOCK_TIME_IS_VALID(base) || now < base)
    return GST_CLOCK_TIME_NONE;
  return (now - base) + (SPLIT_COMMON_RT_MARGIN_MS * GST_MSECOND);
}

/* 분내 오프셋 sm 을 '목표 초 이후 경과'(0..59999)로 옮긴다. 목표는 분 경계(:00)가
 * 아니라 startSec 이고, target_min*60 이 분의 정수배이므로 목표의 분내 초는 정확히
 * startSec % 60 이다 (startSec 은 guint8 이라 0..255 가 올 수 있다).
 * 전제: sm 은 0..59999. SPLIT_MSEC_UNSET(-1) 은 호출부가 거른다 — 넘기면
 * 59999 - (startSec%60)*1000 으로 접혀, startSec%60 <= 1 이면 유예가 fail-open 되고
 * 그 밖에는 30초 안팎의 가짜 drift 를 만들어 오히려 강제 분할을 낸다. */
static gint split_rel_msec(gint sm, guint8 startSec) {
  return (sm - (startSec % 60) * 1000 + MILLISECONDS_IN_MINUTE) % MILLISECONDS_IN_MINUTE;
}

/* split_rt 에서 자르면 모든 채널이 이번 목표 분의 파일을 두 번 열 뿐인가.
 * 파일명은 분 단위라 두 번째가 같은 경로를 열어 앞 조각을 덮어쓴다 (이슈 #94).
 *   - 지금 열린 파일이 이미 이번 분 이름이다 (:59 초 기동의 첫 파일, 방금 지난 자연 분할).
 *   - 자연 분할(max-size-time)이 split_rt 무렵에 걸려 있다. 곧 이번 분 이름으로 열린다.
 *     채널끼리 내용이 허용 스큐(split_diff_msec)까지는 다르므로 그만큼 늦은 채널도 넣는다.
 * 한 채널이라도 아니면 자른다. 첫 파일이 :59.0 을 사이에 두고 열리면 채널마다 이름의 분이 갈리는데,
 * 그대로 두면 이번 분 파일이 없는 채널이 생겨 그 분이 완료되지 않는다(이관도 되지 않는다). */
static gboolean split_repeats_minute(MuxSinkBin *muxSinkBin, GstClockTime split_rt) {
  const gint name_min = (gint)(getSplitTargetEpoch() / 60);
  const GstClockTime fragment = (GstClockTime)cmdArg.duration * 60 * GST_SECOND;
  const GstClockTime slack = (GstClockTime)cmdArg.split_diff_msec * GST_MSECOND;
  gboolean has_channel = FALSE;

  for (guint8 i = 0; i < MAX_CHANNEL; i++) {
    if (!cmdArg.cam[i].enable) continue;
    if ((g_link_disconnect_mask >> i) & 1) continue;
    has_channel = TRUE;
    if (muxSinkBin[i].getSplitNameMinute() == name_min) continue;
    GstClockTime rt = muxSinkBin[i].getSplitRunningTime();
    if (!muxSinkBin[i].isSplitRunningTimeFresh() || !GST_CLOCK_TIME_IS_VALID(rt) ||
        !GST_CLOCK_TIME_IS_VALID(split_rt) || split_rt + slack < rt + fragment)
      return FALSE;
  }
  return has_channel;
}

static void splitCheck(gpointer data, guint8 startSec) {
  ThreadArgs *tArgs = (ThreadArgs *)data;
  MuxSinkBin *muxSinkBin = (MuxSinkBin *)tArgs->arg3;
  EncoderBin *eBin = (EncoderBin *)tArgs->arg5;
  static gboolean start_flag = 0;
  static gboolean need_first_split = FALSE;
  static gint target_min;
  static gint64 last_split_ts = 0; // 마지막 분할 시점 (Microseconds)
  static gint last_split_min = -1; // 마지막 분할 시점의 '분'
  guint8 i;
  GDateTime *datetime = g_date_time_new_now_local();
  gint sec = g_date_time_get_second(datetime);
  gint min = g_date_time_get_minute(datetime);

  if (start_flag == 0) {
    for (i = 0; i < MAX_CHANNEL; i++) {
      if (!cmdArg.cam[i].enable) continue;
      if ((g_link_disconnect_mask >> i) & 1) continue;  // disconnect 채널 skip
      if (muxSinkBin[i].getStartFlag() == 0) {
        g_date_time_unref(datetime);
        return;
      }
    }
    target_min = (sec != startSec) ? g_date_time_get_minute(g_date_time_add_minutes(datetime, 1)) : min;
    need_first_split = (sec != startSec);
    __LOG(LOG_NOTICE, "[GST][%s:%d] next split time : %02dm %02ds", _FILE_, __LINE__, target_min, startSec);
    start_flag = 1;
    last_split_ts = g_get_monotonic_time();
    last_split_min = min;
  }

  gint current_total_sec = min * 60 + sec;
  gint target_total_sec = target_min * 60 + startSec;
  gint diff = current_total_sec - target_total_sec;

  if (diff < -1800) diff += 3600;
  else if (diff > 1800) diff -= 3600;

  setSplitTargetEpoch(g_date_time_to_unix(datetime) - diff);

  if (diff >= 0) {
    gboolean is_fully_aligned = TRUE;
    gint splitMax = G_MININT, splitMin = G_MAXINT;
    /* [내용 기준 스큐] fragment-opened 의 running-time 은 파이프라인 공통 시간축이라
     * 채널 간 직접 비교가 된다. 집계 채널 중 하나라도 값이 없으면 rt_usable 이 꺾이고
     * 기존 벽시계 기준으로 되돌아간다. */
    const gint64 fragment = (gint64)cmdArg.duration * 60 * GST_SECOND;
    GstClockTime rtRef = GST_CLOCK_TIME_NONE; /* 첫 채널의 값. 나머지는 이 값과의 차이로 잰다 */
    gint64 rtMax = 0, rtMin = 0;
    gboolean rt_usable = TRUE;
    gint active_count = 0;

    for (i = 0; i < MAX_CHANNEL; i++) {
      if (!cmdArg.cam[i].enable) continue;
      if ((g_link_disconnect_mask >> i) & 1) continue;  // disconnect 채널 skip
      gint sm = muxSinkBin[i].getSplitMsec();
      if (sm == SPLIT_MSEC_UNSET) continue;  // 새 조각 미개시 → 판단 보류
      active_count++;

      // Wrap-around 보정: 목표 초 기준 '부호 있는' 오차로 환산 (예: rel 59900 -> -100)
      gint rel = split_rel_msec(sm, startSec);
      gint signed_ms = (rel > MAX_SNAPBACK_DRIFT_MS)
                           ? (rel - MILLISECONDS_IN_MINUTE)
                           : rel;
      gint drift_ms = ABS(signed_ms);

      if (diff < 5) {
        __LOG(LOG_DEBUG, "[GST][%s:%d] ch%d sm:%dms, signed:%dms, drift:%dms, diff:%ds", _FILE_, __LINE__, i, sm, signed_ms, drift_ms, diff);
      }

      // 정시성 판단: 절대 오차가 허용 범위 이내인가?
      if (drift_ms >= cmdArg.split_max_msec) is_fully_aligned = FALSE;

      // 채널 간 스큐는 부호 있는 값으로 비교해야 목표 초에서 뒤집히지 않는다.
      // (raw 비교 시 rel 59900 과 100 의 차이가 200ms 가 아니라 59800ms 로 계산됨)
      // 이 값은 이제 fallback 이며, 아래 running-time 기준이 우선한다.
      if (signed_ms > splitMax) splitMax = signed_ms;
      if (signed_ms < splitMin) splitMin = signed_ms;

      /* fresh 하지 않으면(= 새 조각의 fragment-opened 가 아직 안 왔으면) 이 값은
       * 이전 조각 것이다. 채널 간 조각이 섞이면 분 단위 가짜 스큐가 나오므로
       * 그 라운드는 벽시계 기준으로 되돌린다. */
      GstClockTime rt = muxSinkBin[i].getSplitRunningTime();
      if (muxSinkBin[i].isSplitRunningTimeFresh() && GST_CLOCK_TIME_IS_VALID(rt)) {
        /* 차이를 조각 길이로 접는다. 자연 분할은 채널마다 수십 ms 간격으로 일어나므로, 먼저 연
         * 채널의 새 값만 도착하고 다음 채널은 아직 열지 않은 순간에는 fresh 여도 서로 다른 조각의
         * 값이다. 그대로 빼면 조각 길이만큼의 가짜 스큐가 되어 정상 녹화를 자른다
         * (실측 skew:60000ms, wall-skew:56ms, 이슈 #94). 접으면 어긋난 만큼만 남는다. */
        if (!GST_CLOCK_TIME_IS_VALID(rtRef)) rtRef = rt;
        gint64 rel = ((gint64)rt - (gint64)rtRef) % fragment;
        if (rel > fragment / 2) rel -= fragment;
        else if (rel < -fragment / 2) rel += fragment;
        if (rel > rtMax) rtMax = rel;
        if (rel < rtMin) rtMin = rel;
      } else {
        rt_usable = FALSE;
      }
    }

    /* 채널 간 스큐(Skew) 확인.
     * 판정 대상은 '파일 내용의 경계'이므로 running-time 을 기준으로 삼는다.
     * 벽시계 split_msec 은 파일이 열린 '시각' 이라 스트리밍 스레드 스케줄링 지연을
     * 그대로 담는다. 즉 네 채널 내용이 완전히 정렬돼 있어도 임계를 넘겨
     * 불필요한 강제 분할(스냅백)을 유발할 수 있다.
     * running-time 을 얻지 못한 채널이 있으면 기존 벽시계 기준으로 되돌린다. */
    gint wall_skew_ms = (active_count > 1) ? (splitMax - splitMin) : 0;
    gint skew_ms = wall_skew_ms;
    const gchar *skew_basis = "wall-clock";
    if (active_count > 1 && rt_usable) {
      skew_ms = (gint)((rtMax - rtMin) / (gint64)GST_MSECOND);
      skew_basis = "running-time";
    }
    if (active_count > 1 && skew_ms >= cmdArg.split_diff_msec) {
      is_fully_aligned = FALSE;
    }
    /* 판정 기준을 현장에서 확인할 수 있어야 한다. 운영 log_level 은 NOTICE(5) 이므로
     * DEBUG 로 남기면 타겟에 보이지 않는다(실측 확인). 다만 매분 찍으면 로그가 더러워지므로
     * '기준이 바뀌는 순간'만 사건으로 보고 최초 1회 포함해 NOTICE 로 남긴다.
     * running-time -> wall-clock 으로 떨어지는 순간이 곧 조사 대상이다. */
    static const gchar *reported_basis = NULL;
    static gint reported_active = -1;
    if (active_count > 1 &&
        (g_strcmp0(reported_basis, skew_basis) != 0 ||
         reported_active != active_count)) {
      __LOG(LOG_NOTICE,
            "[GST][%s:%d] skew basis: %s (skew:%dms, wall-skew:%dms, active:%d)",
            _FILE_, __LINE__, skew_basis, skew_ms, wall_skew_ms, active_count);
      reported_basis = skew_basis;
      reported_active = active_count;
    }
    if (diff < 5 && active_count > 1) {
      __LOG(LOG_DEBUG,
            "[GST][%s:%d] skew:%dms (%s), wall-skew:%dms, active:%d",
            _FILE_, __LINE__, skew_ms, skew_basis, wall_skew_ms, active_count);
    }

    if (is_fully_aligned) {
      GstClockTime split_rt = need_first_split ? split_common_running_time() : GST_CLOCK_TIME_NONE;
      if (need_first_split && split_repeats_minute(muxSinkBin, split_rt)) {
        /* 이미 허용 오차 안이고 모든 채널의 이번 분 파일이 열렸거나 곧 열린다. 자르면 그 앞부분만 잃는다. */
        __LOG(LOG_NOTICE, "[GST][%s:%d] initial alignment split skipped: this minute's file is open or due",
              _FILE_, __LINE__);
        need_first_split = FALSE;
      }
      if (need_first_split) {
        guint issued = 0;
        for (i = 0; i < MAX_CHANNEL; i++) {
          if (!cmdArg.cam[i].enable) continue;
          if ((g_link_disconnect_mask >> i) & 1) continue;
          muxSinkBin[i].splitNow(NULL, FALSE, split_rt);
          muxSinkBin[i].setSplitMsec(SPLIT_MSEC_UNSET);
          muxSinkBin[i].setSplitRunningTime(GST_CLOCK_TIME_NONE);
          issued++;
        }
        /* 이 경로는 무로그여서 '분할 로그가 없다' 가 '분할하지 않았다' 로 읽혔다.
         * split:N 은 분할을 지시한 채널 수, act:N 은 정시성 판정에 실제로 쓰인 채널 수다.
         * 둘은 다르다 — act 는 새 조각을 연 채널만 세므로(sm != SPLIT_MSEC_UNSET),
         * act:0 이면 아무것도 측정하지 못한 채 초기값 TRUE 로 정렬 판정이 통과한 것이다. */
        __LOG(LOG_NOTICE, "[GST][%s:%d] initial alignment split at running-time %"
              G_GUINT64_FORMAT " (split:%u act:%d)%s", _FILE_, __LINE__, (guint64) split_rt,
              issued, active_count,
              GST_CLOCK_TIME_IS_VALID(split_rt) ? "" : " -> INVALID, split-after 로 폴백");
        /* issued == 0 (전 채널 비활성/링크단절) 이어도 소진한다 — master 부터의 동작이다.
         * 링크가 돌아오면 드리프트가 임계를 넘어 아래 강제 경로가 다시 정렬하므로
         * 시작 정렬이 영구히 사라지지는 않는다. */
        need_first_split = FALSE;
      }
      target_min = (target_min + cmdArg.duration) % 60;
      __LOG(LOG_NOTICE, "[GST][%s:%d] All channels aligned to 00s. Next target : %02dm %02ds", 
            _FILE_, __LINE__, target_min, startSec);
      last_split_ts = g_get_monotonic_time();
      last_split_min = min;
      g_date_time_unref(datetime);
      return;
    }

    // 3. 실행 시점 결정: 기본적으로 즉시 강제 정정하되, 정각 직전만 유예
    gboolean do_force = TRUE;
    for (i = 0; i < MAX_CHANNEL; i++) {
      if (!cmdArg.cam[i].enable) continue;
      if ((g_link_disconnect_mask >> i) & 1) continue;
      gint sm = muxSinkBin[i].getSplitMsec();
      if (sm == SPLIT_MSEC_UNSET) continue;  // 새 조각 미개시 → 유예 판단 제외
      if (split_rel_msec(sm, startSec) >= SNAP_BACK_GRACE_PERIOD_MS &&
          (diff * 1000 < cmdArg.split_max_msec)) {
        do_force = FALSE; break;
      }
    }

    // 보호 로직: 같은 분 내에서만 5초 간격 보호
    if (do_force) {
      gint64 now_ts = g_get_monotonic_time();
      if (min == last_split_min && (now_ts - last_split_ts) < (MIN_SPLIT_INTERVAL_SEC * 1000000)) {
        __LOG(LOG_NOTICE, "[GST][%s:%d] Skip forced split (Interval protection: %ldms)", 
              _FILE_, __LINE__, (long)((now_ts - last_split_ts) / 1000));
        do_force = FALSE;
      }
    }

    if (do_force) {
      /* 두 기준을 함께 남긴다: 현장 로그만으로 '실제 어긋남'과
       * '벽시계 프록시 잡음'을 사후 분리할 수 있어야 한다. */
      __LOG(LOG_ERR,
            "[GST][%s:%d] Snap-back split (diff:%ds, errMax:%dms, skew:%dms/%s, wall-skew:%dms)",
            _FILE_, __LINE__, diff, splitMax, skew_ms, skew_basis, wall_skew_ms);
      
      /* 강제 IDR 과 조각 경계가 '같은' 내용 지점을 가리켜야 한다. 하나라도 어긋나면
       * split-at-running-time 이 다음 자연 키프레임까지 기다린다. */
      GstClockTime split_rt = split_common_running_time();
      __LOG(LOG_NOTICE, "[GST][%s:%d] forced split at running-time %" G_GUINT64_FORMAT
            " (margin %dms)%s%s", _FILE_, __LINE__, (guint64) split_rt,
            SPLIT_COMMON_RT_MARGIN_MS,
            GST_CLOCK_TIME_IS_VALID(split_rt) ? "" : " -> INVALID, split-after 로 폴백",
            need_first_split ? " [consumes pending initial alignment]" : "");

      if (cmdArg.dual_enc == FALSE && eBin != NULL) {
        for (i = 0; i < MAX_CHANNEL; i++) {
          if (!cmdArg.cam[i].enable) continue;
          if ((g_link_disconnect_mask >> i) & 1) continue;
          eBin[i].forceKeyframe(split_rt);
        }
      }

      gchar *date_str = g_date_time_format(datetime, "%Y%m%d %H:%M:%S");
      safe_write_file(DEFAULT_START_VIDEO_TIME_PATH, date_str);
      g_free(date_str);

      for (i = 0; i < MAX_CHANNEL; i++) {
        if (!cmdArg.cam[i].enable) continue;
        if ((g_link_disconnect_mask >> i) & 1) continue;
        muxSinkBin[i].splitNow(NULL, FALSE, split_rt);
        muxSinkBin[i].setSplitMsec(SPLIT_MSEC_UNSET);
        muxSinkBin[i].setSplitRunningTime(GST_CLOCK_TIME_NONE);
      }
      /* 이 강제 분할이 곧 시작 정렬이다. 여기서 소진하지 않으면 다음 '정렬됨' 틱이
       * 불필요한 분할을 한 번 더 낸다 (이슈 #94). */
      need_first_split = FALSE;
      target_min = (target_min + cmdArg.duration) % 60;
      last_split_ts = g_get_monotonic_time();
      last_split_min = min;
    }
  }

  if (datetime) g_date_time_unref(datetime);
  return;
}

static gboolean split_timer_callback(gpointer data) {
  if (is_interrupted)
    return G_SOURCE_REMOVE;

  splitCheck(data, cmdArg.split_sec);
  return G_SOURCE_CONTINUE;
}

static gboolean setSRT(gpointer arg) {
  ThreadArgs *threadArgs = (ThreadArgs *)arg;
  RecordBin *recordBin = (RecordBin *)(threadArgs->arg1);
  RtspServerBin *rtspServerBin = (RtspServerBin *)(threadArgs->arg2);
  EncoderBin *encoderBin = (EncoderBin *)(threadArgs->arg5);
  // CaptureBin *captrueBin = (CaptureBin *)(threadArgs->arg2);
  static gint index = 0;
  guint8 i;
  gchar *text;
  // text = g_strdup_printf("2023-01-27 22:40:02 VD3001, M, A,
  // 34049/174014(1000000), 1298.5678mm/s, 300mV, (?)400mA, 80.5%/71.5%, E696,
  // Level 7, Level 4");
#ifdef TIMEOVERLAY
  text =
      g_strdup_printf("VD3001, M, A, 34049/174014(1000000), \n1298.5678mm/s, "
                      "%dmV, (?)400mA, 80.5%/71.5%, E696, Level 7, Level 4",
                      index++);
#else
  {
    GDateTime *overlay_datetime = g_date_time_new_now_local();
    gchar *overlay_date_str =
        g_date_time_format(overlay_datetime, "%Y-%m-%d %H:%M:%S");
    text = g_strdup_printf(
        "%s VD3001, M, A, 34049/174014(1000000), \n1298.5678mm/s, %dmV, "
        "(?)400mA, 80.5%%/71.5%%, E696, Level 7, Level 4",
        overlay_date_str, index++);
    g_free(overlay_date_str);
    g_date_time_unref(overlay_datetime);
  }
#endif
  //__LOG(LOG_DEBUG, "[GST][%s:%d] %s (index : %d, ch : %d)", _FILE_, __LINE__,
  //__FUNCTION__, info->index, info->ch); g_object_set(info->timeoveraly,
  // "text", g_strdup_printf("test srt num(%d)", i++), NULL);
  for (i = 0; i < MAX_CHANNEL; i++) {
    if (cmdArg.dual_enc == TRUE) {
      if (cmdArg.cam[i].enable && cmdArg.stream_en[STREAM_REC])
        recordBin[i].setOverlayText(text);
      if (cmdArg.cam[i].enable && cmdArg.stream_en[STREAM_RTSP])
        rtspServerBin[i].setOverlayText(text);
    } else {
      if (cmdArg.cam[i].enable)
        encoderBin[i].setOverlayText(text);
    }
  }

  index++;

  g_free(text);

  return TRUE;
}

gint getPasswdWithAES(CmdArg *arg) {
  gint ret = 0;
  gchar passwd[1024] = {
      0,
  };
  const gchar *path = DEFAULT_PASSWD_PATH;
  AESClass *aesClass = AESClass::getInstance();

  if (aesClass->encrypt_get_passwd(path, passwd) < 0) {
    ret = aesClass->encrypt_change_passwd(path, NULL, DEFAULT_RTSP_PASSWD);
    if (ret < 0) {
      __LOG(LOG_ERR, "[CFG][%s:%d] Error change passwd .. ", _FILE_, __LINE__);
    }
    arg->rtsp_passwd = strdup(DEFAULT_RTSP_PASSWD);
  } else
    arg->rtsp_passwd = strdup(passwd);

  __LOG(LOG_INFO, "[CFG][%s:%d] id : %s, passwd : %s", _FILE_, __LINE__,
        arg->rtsp_id, arg->rtsp_passwd);

  return ret;
}

gboolean config_camera(gpointer user_data) {
  gint i = GPOINTER_TO_INT(user_data);
  guint16 ch_num0 = i * 2;
  guint16 ch_num1 = i * 2 + 1;

  if (cmdArg.cam[ch_num0].enable && cmdArg.cam[ch_num1].enable) {
    __LOG(LOG_INFO, "[CFG][%s:%d] ch%d enable, ch%d enable", _FILE_, __LINE__,
          ch_num0, ch_num1);
    int bus = i ? 1 : 2;

    /*
     * NOTE: 0x100c (AP1302 rotation) is now driver-owned via V4L2 controls.
     * Keep the legacy I2C path here for reference.
     */
    (void)bus;

    /*
    // Use safe_exec_i2c instead of system() for ch_num0 (addr 0x11)
    __LOG(LOG_INFO, "[CFG][%s:%d] ch%d i2cwrite bus=%d addr=0x11 reg=0x100c
    value=0x%04x", _FILE_, __LINE__, ch_num0, bus, (cmdArg.ch_rotate >> (i * 4))
    & 0x03); if (safe_exec_i2c("i2cwrite", bus, 0x11, 0x100c, (cmdArg.ch_rotate
    >> (i * 4)) & 0x03, NULL, 0) < 0)
        __LOG(LOG_ERR, "[CFG][%s:%d] ch%d rotation fail", __FILE__, __LINE__,
    ch_num0);
    */

    // NOTE: AE/Gain/Exposure are now controlled via V4L2 extra-controls in
    // videoBin.cpp. Rotation is also driver-owned via V4L2 controls; legacy I2C
    // paths are disabled.

    /*
    // Use safe_exec_i2c instead of system() for ch_num1 (addr 0x12)
    __LOG(LOG_INFO, "[CFG][%s:%d] ch%d i2cwrite bus=%d addr=0x12 reg=0x100c
    value=0x%04x", _FILE_, __LINE__, ch_num1, bus, (cmdArg.ch_rotate >> (i * 4 +
    2)) & 0x03); if (safe_exec_i2c("i2cwrite", bus, 0x12, 0x100c,
    (cmdArg.ch_rotate >> (i * 4 + 2)) & 0x03, NULL, 0) < 0)
        __LOG(LOG_ERR, "[CFG][%s:%d] ch%d rotation fail", __FILE__, __LINE__,
    ch_num1);
    */

  } else {
#define STR_LEN 8
    gchar str[STR_LEN];
    gchar val[4] = {0, 0, 0, 0};
    int bus = i ? 1 : 2;

    // Use safe_exec_i2c for i2cread instead of popen
    memset(str, 0, STR_LEN);
    if (safe_exec_i2c("i2cread", bus, 0x48, 0x0013, 1, str, STR_LEN) < 0) {
      __LOG(LOG_CRIT, "[CFG][%s:%d] i2cread bus=%d addr=0x48 reg=0x0013 failed",
            _FILE_, __LINE__, bus);
    }

    str[4] = 0;
    //__LOG(LOG_NOTICE, "[CFG][%s:%d] link byte : %s", _FILE_, __LINE__, str);

    if (strstr(str, "0xea"))
      val[ch_num0] = 1;
    else if (strstr(str, "0xda"))
      val[ch_num1] = 1;
    else
      __LOG(LOG_CRIT, "[CFG][%s:%d] csi[%d] not display", _FILE_, __LINE__, i);

    if (cmdArg.cam[ch_num0].enable & 0x01) {
      __LOG(LOG_INFO, "[CFG][%s:%d] ch%d enable, ch%d disable", _FILE_,
            __LINE__, ch_num0, ch_num1);

      /*
      // Use safe_exec_i2c instead of system() for ch_num0 (addr 0x3c)
      __LOG(LOG_INFO, "[CFG][%s:%d] ch%d i2cwrite bus=%d addr=0x3c reg=0x100c
      value=0x%04x", _FILE_, __LINE__, ch_num0, bus, (cmdArg.ch_rotate >> (i *
      4)) & 0x03); if (safe_exec_i2c("i2cwrite", bus, 0x3c, 0x100c,
      (cmdArg.ch_rotate >> (i * 4)) & 0x03, NULL, 0) < 0)
          __LOG(LOG_ERR, "[CFG][%s:%d] ch%d rotation fail", __FILE__, __LINE__,
      ch_num0);
      */
      //if (val[ch_num0] == 0) __LOG(LOG_ERR, "[CFG][%s:%d] swap : ch%d enable but ch%d display", _FILE_, __LINE__, ch_num0, ch_num1);

      // NOTE: AE/Gain/Exposure now controlled via V4L2 extra-controls in
      // videoBin.cpp Keeping rotation here as V4L2 doesn't have rotation
      // control (only hflip/vflip)
    } else if (cmdArg.cam[ch_num1].enable & 0x01) {
      __LOG(LOG_INFO, "[CFG][%s:%d] ch%d disable, ch%d enable", _FILE_,
            __LINE__, ch_num0, ch_num1);

      /*
      // Use safe_exec_i2c instead of system() for ch_num1 (addr 0x3c)
      __LOG(LOG_INFO, "[CFG][%s:%d] ch%d i2cwrite bus=%d addr=0x3c reg=0x100c
      value=0x%04x", _FILE_, __LINE__, ch_num1, bus, (cmdArg.ch_rotate >> (i * 4
      + 2)) & 0x03); if (safe_exec_i2c("i2cwrite", bus, 0x3c, 0x100c,
      (cmdArg.ch_rotate >> (i * 4 + 2)) & 0x03, NULL, 0) < 0)
          __LOG(LOG_ERR, "[CFG][%s:%d] ch%d rotation fail", __FILE__, __LINE__,
      ch_num1);
      */
      //if (val[ch_num1] == 0) __LOG(LOG_ERR, "[CFG][%s:%d] swap : ch%d enable but ch%d display", _FILE_, __LINE__, ch_num1, ch_num0);

      // NOTE: AE/Gain/Exposure now controlled via V4L2 extra-controls in
      // videoBin.cpp Keeping rotation here as V4L2 doesn't have rotation
      // control (only hflip/vflip)
    }
  }

  return G_SOURCE_REMOVE;
}

gint main(gint argc, gchar *argv[]) {
  guint major, minor, micro, nano;
  const gchar *nano_str;

  atexit(gst_deinit);
  gst_init(&argc, &argv);
  gst_version(&major, &minor, &micro, &nano);

  if (nano == 1)
    nano_str = "(CVS)";
  else if (nano == 2)
    nano_str = "(Prerelease)";
  else
    nano_str = "";
  // printf("This program i linked against Gstreamer %d.%d.%d %s\n", major,
  // minor, micro, nano_str);

  ParserClass *parser = ParserClass::getInstance();
  // cmdArg.appname = CHARNEXT(argv[0], '/');
  parser->init_arg(argv[0]);
  cmdArg = parser->arg;
  // getPasswdWithAES(&parser->arg);

  if (parser->json_parser(PIM_RUNTIME_JSON_FILE, JSON_CAM_OBJ_NAME) < 0)
    return -1;

  if (parser->arg_parser(&argc, &argv) <= 0)
    return -1;

  getPasswdWithAES(&parser->arg);
  // if(!strcmp(parser->arg.rtsp_passwd, DEFAULT_RTSP_PASSWD) == 0)

  __LOG(LOG_NOTICE,
        "[GST][%s:%d] %s version : %s linked against Gstreamer %d.%d.%d %s",
        __FILE__, __LINE__, parser->arg.appname, APP_VERSION, major, minor,
        micro, nano_str);

  cmdArg = parser->arg;
  if (parser->check_arg() < 0)
    return -1;
  // [instant-snapshot] check_arg() validates/clamps parser->arg (e.g. an out-of-range
  // --capinstant) AFTER the cmdArg copy above, and cmdArg is otherwise never re-synced, so
  // an invalid value would survive in the runtime cmdArg. Re-copy so cmdArg reflects the
  // clamped/validated values. cap_instant_enabled()'s strict check stays as defense-in-depth.
  cmdArg = parser->arg;

  Max9296PrepareInput prepare_input = {};
  /* Lives until the bin build so a CSI whose build fails can cancel its unused
   * prepare lease (#145). Declared before the first goto main_end. */
  Max9296PrepareReport prepare_report = {};
  prepare_input.width = static_cast<uint32_t>(cmdArg.width);
  prepare_input.height = static_cast<uint32_t>(cmdArg.height);
  for (unsigned csi = 0; csi < 2; ++csi)
    prepare_input.fps[csi] = static_cast<uint32_t>(cmdArg.main_fps[csi]);
  for (unsigned ch = 0; ch < 4; ++ch)
    prepare_input.channel_enabled[ch] = cmdArg.cam[ch].enable ? 1 : 0;
  prepare_input.generation = max9296_prepare_generate_generation();

  Max9296PrepareTarget prepare_targets[2] = {};
  if (max9296_prepare_build_targets(&prepare_input, prepare_targets) < 0) {
    __LOG(LOG_CRIT,
          "[MAX9296_PREPARE] invalid request generation=%" PRIu64
          " tuple=%ux%u fps=%u,%u enable=%u,%u,%u,%u",
          prepare_input.generation, prepare_input.width, prepare_input.height,
          prepare_input.fps[0], prepare_input.fps[1],
          prepare_input.channel_enabled[0], prepare_input.channel_enabled[1],
          prepare_input.channel_enabled[2], prepare_input.channel_enabled[3]);
    return EXIT_FAILURE;
  }

  gint app_exit_code = EXIT_SUCCESS;
  gint max9296_owner_fd =
      max9296_prepare_acquire_owner_lock(MAX9296_PREPARE_OWNER_LOCK);
  if (max9296_owner_fd < 0) {
    __LOG(LOG_CRIT, "[MAX9296_PREPARE] owner lock failed: %d",
          max9296_owner_fd);
    return EXIT_FAILURE;
  }

  if (parser->apply_camera_sysfs() < 0) {
    max9296_prepare_release_owner_lock(max9296_owner_fd);
    return EXIT_FAILURE;
  }

  // MuxBin* muxBin = MuxBin::getInstance();
  GstBus *bus;
  VideoBin videoBin[MAX_VIDEO_SRC];
  RecordBin recordBin[MAX_CHANNEL];
  RtspServerBin rtspServerBin[MAX_CHANNEL + 1];
  MuxSinkBin muxSinkBin[MAX_CHANNEL];
  CaptureBin captureBin[MAX_CHANNEL];
  EncoderBin encoderBin[MAX_CHANNEL];
  GThread *terminalThread = NULL;
  GstStateChangeReturn ret;
  guint8 i = 0;
  guint srtTimer_id = 0;
  ThreadArgs *threadArgs = g_new(ThreadArgs, 1);
  const gchar *stateChangeReturnStr[4] = {
      "GST_STATE_CHANGE_FAILURE", "GST_STATE_CHANGE_SUCCESS",
      "GST_STATE_CHANGE_ASYNC", "GST_STATE_CHANGE_NO_PREROLL"};
  CTCPServer *tcpServer = CTCPServer::getInstance();
  CIPCInsance *ipcInstance = CIPCInsance::getInstance();
  gint sd_mount_flag = 0;

  threadArgs->arg0 = videoBin;
  threadArgs->arg1 = recordBin;
  threadArgs->arg2 = rtspServerBin;
  threadArgs->arg3 = muxSinkBin;
  threadArgs->arg4 = captureBin;
  threadArgs->arg5 = encoderBin;

  start_fragment_closed_worker(muxSinkBin);

  // pipeline = gst_pipeline_new("test-pipeline");
  {
    GDateTime *pipe_datetime = g_date_time_new_now_local();
    gchar *pipe_date_str = g_date_time_format(pipe_datetime, "%Y%m%d_%H%M%S");
    gchar *pipe_name = g_strdup_printf("%s_%s", cmdArg.appname, pipe_date_str);
    pipeline = gst_pipeline_new(pipe_name);
    g_free(pipe_name);
    g_free(pipe_date_str);
    g_date_time_unref(pipe_datetime);
  }
  // pipeline2 = gst_pipeline_new(g_strdup_printf("%s2_%s", cmdArg.appname,
  // g_date_time_format(g_date_time_new_now_local(), "%Y%m%d_%H%M%S")));
  // muxBin.init();
  // g_print("width : %d\n", cmdArg.res[cmdArg.resolution_mode].height);

  attachInterruptHandlers();
  addSignalHandler();

  if (cmdArg.fault)
    fault_setup();

  g_setenv("GST_DEBUG_DUMP_DOT_DIR", cmdArg.dotDir, 1);
  // g_print("GST_DEBUG_DUMP_DOT_DIR : %s\n",
  // g_getenv("GST_DEBUG_DUMP_DOT_DIR"));

  // gboolean crop_en[2] = {FALSE, FALSE};
  guint8 csiNum;
  cmdArg.crop_en[0] = cmdArg.cam[0].enable && cmdArg.cam[1].enable;
  cmdArg.crop_en[1] = cmdArg.cam[2].enable && cmdArg.cam[3].enable;

  // TestBin audioBin;
  AudioBin audioBin;

  /* Start the server before any video or audio factory registers a mount.
   * Keeping this outside the video loop also supports an audio-only RTSP
   * configuration and avoids passing a NULL mount table to audioInit(). */
  if (cmdArg.stream_en[STREAM_RTSP]) {
    if (!rtspServerStart()) {
      __LOG(LOG_CRIT, "[RTSP][%s:%d] rtsp server attach failed", _FILE_,
            __LINE__);
      goto main_end;
    }
  }

  /* Pass 1: apply driver controls before MAX9296 prepare. A failed CSI is
   * disabled here so prepare and the bin build below skip it. */
  for (csiNum = 0; csiNum < 2; csiNum++) {
    if (!(cmdArg.cam[csiNum * 2].enable || cmdArg.cam[csiNum * 2 + 1].enable))
      continue;
    if (!videoBin[csiNum].init(csiNum)) {
      __LOG(LOG_CRIT, "[GST][%s:%d] csi%d init failed. Disabling all related channels.", _FILE_, __LINE__, csiNum);
      healthProducerNoteChannelDisabled(csiNum*2, "VideoBin init failed");
      healthProducerNoteChannelDisabled(csiNum*2+1, "VideoBin init failed");
      cmdArg.cam[csiNum*2].enable = FALSE;
      cmdArg.cam[csiNum*2+1].enable = FALSE;
    }
  }

  /* prepare_input was preflighted before sysfs apply. Re-copy only channel
   * enables because the init pass may disable a CSI domain. */
  for (unsigned ch = 0; ch < 4; ++ch)
    prepare_input.channel_enabled[ch] = cmdArg.cam[ch].enable ? 1 : 0;

  {
    gint prepare_ret =
        max9296_prepare_all(&prepare_input, &prepare_report, NULL);
    const gint prepare_log_level =
        (prepare_ret < 0 || prepare_ret == MAX9296_PREPARE_PARTIAL ||
         prepare_report.legacy_fallback) ? LOG_CRIT : LOG_NOTICE;

    for (unsigned csi = 0; csi < 2; ++csi) {
      const uint32_t enable = prepare_input.channel_enabled[csi * 2] |
                              (prepare_input.channel_enabled[csi * 2 + 1] << 1);
      const uint32_t tuple_width =
          enable == 3 ? prepare_input.width * 2 : prepare_input.width;
      const Max9296PrepareDomainReport &domain = prepare_report.domain[csi];
      __LOG(prepare_log_level,
            "[MAX9296_PREPARE] generation=%" PRIu64
            " CSI%u path=%s tuple=%ux%u@%u enable=%u action=%d"
            " elapsed_ms=%" PRIu64
            " primary_errno=%d rollback_errno=%d before_state=%d"
            " after_state=%d%s",
            prepare_input.generation, csi, max9296_prepare_path(csi),
            tuple_width, prepare_input.height, prepare_input.fps[csi], enable,
            static_cast<int>(domain.action), domain.elapsed_ns / 1000000ULL,
            domain.error, domain.rollback_error,
            static_cast<int>(domain.before.state),
            static_cast<int>(domain.after.state),
            prepare_report.legacy_fallback ? " LEGACY_NO_ABI" : "");
    }

    if (prepare_ret < 0) {
      app_exit_code = EXIT_FAILURE;
      goto main_end;
    }

    /* #145: the driver rejected some, not all, CSI prepares. Record on the
     * prepared CSI and leave the failed one off; only the runtime copy of the
     * enables changes, so the next restart retries the configured channels. */
    if (prepare_ret == MAX9296_PREPARE_PARTIAL) {
      for (unsigned csi = 0; csi < 2; ++csi) {
        const Max9296PrepareDomainReport &domain = prepare_report.domain[csi];
        if (!domain.active || domain.error == 0)
          continue;
        __LOG(LOG_EMERG,
              "[MAX9296_PREPARE] CSI%u prepare failed (errno=%d %s): ch%u ch%u "
              "disabled, recording continues on the other CSI",
              csi, domain.error, g_strerror(-domain.error), csi * 2,
              csi * 2 + 1);
        gchar reason[64];
        g_snprintf(reason, sizeof(reason), "MAX9296 prepare failed (errno=%d)",
                   domain.error);
        healthProducerNoteChannelDisabled(csi * 2, reason);
        healthProducerNoteChannelDisabled(csi * 2 + 1, reason);
        cmdArg.cam[csi * 2].enable = FALSE;
        cmdArg.cam[csi * 2 + 1].enable = FALSE;
      }
    }
  }

  for (i = 0; i < MAX_CHANNEL; i++) {
    // if(!(cmdArg.ch_enable & (0x1 << i))) continue;
    if (!cmdArg.cam[i].enable)
      continue;
    // chNum = i;
    csiNum = (i / 2);
    __LOG(LOG_INFO, "[GST][%s:%d] ch[%d] enable (CSI%d)", _FILE_, __LINE__, i, csiNum);
    
    // [CSI 기반 초기화 방어] 해당 CSI 드라이버가 실패하면 관련 모든 구성을 건너뜀
    if (!videoBin[csiNum].build(csiNum)) {
      __LOG(LOG_CRIT, "[GST][%s:%d] csi%d build failed. Disabling all related channels.", _FILE_, __LINE__, csiNum);
      // 해당 CSI에 속한 채널들의 설정을 강제로 비활성화하여 하부 구성 방지
      healthProducerNoteChannelDisabled(csiNum*2, "VideoBin build failed");
      healthProducerNoteChannelDisabled(csiNum*2+1, "VideoBin build failed");
      cmdArg.cam[csiNum*2].enable = FALSE;
      cmdArg.cam[csiNum*2+1].enable = FALSE;
      /* This CSI will never consume its prepare lease. Release it now: until
       * the driver's 60 s unused-lease timeout, a restart with a changed tuple
       * would fail closed on the leftover READY lease (#145). */
      const gboolean lease_owned = prepare_report.domain[csiNum].rollback_owned;
      const gint cancel_ret =
          max9296_prepare_cancel_domain(csiNum, &prepare_report, NULL);
      if (cancel_ret < 0)
        __LOG(LOG_ERR,
              "[MAX9296_PREPARE] CSI%d lease cancel failed (errno=%d %s); "
              "the lease may stay until the driver's 60 s timeout or unbind",
              csiNum, cancel_ret, g_strerror(-cancel_ret));
      else if (lease_owned)
        __LOG(LOG_NOTICE, "[MAX9296_PREPARE] CSI%d unused lease cancelled",
              csiNum);
      continue; 
    }
// #if !defined(CHANNEL_EACH_CROP)
#ifndef CHANNEL_EACH_CROP
    videoBin[i / 2].addCrop((CropDir)(i % 2));
#endif
    if (cmdArg.stream_en[STREAM_CAP]) {
      if (!videoBin[csiNum].addBinCaptureSrcPad(i)) {
        __LOG(LOG_CRIT,
              "[GST][%s:%d] ch%d capture pad add err in csi%d video bin",
              _FILE_, __LINE__, i, csiNum);
        goto main_end;
      }

      // captureBin[i].setAppsrc(recordBin[chNum].getBinAppsrc());

      if (1) //(cmdArg.cap_always)
      {
        if (!captureBin[i].init(i)) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d capture bin init err", _FILE_,
                __LINE__, i);
          goto main_end;
        }

        if (!captureBin[i].addBinToPipe(pipeline)) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d captrue bin add err", _FILE_,
                __LINE__, i);
          goto main_end;
        }

        if (gst_pad_link(videoBin[csiNum].getBinCaptureSrcPad(i),
                         captureBin[i].getBinSinkPad()) != GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d capture pad link err", _FILE_,
                __LINE__, i);
          // return -1;
          goto main_end;
        }
      }
    }

    // json_parser(PIM_RUNTIME_JSON_FILE);
    // print_option();
    if (cmdArg.dual_enc == FALSE &&
        (cmdArg.stream_en[STREAM_REC] || cmdArg.stream_en[STREAM_RTSP])) {
      if (!encoderBin[i].init(i)) {
        __LOG(LOG_CRIT, "[GST][%s:%d] ch%d init err in encoderBin. Aborting.", _FILE_,
              __LINE__, i);
        goto main_end;
      }

      if (!videoBin[csiNum].addBinRecordSrcPad(i)) {
        __LOG(LOG_CRIT,
              "[GST][%s:%d] ch%d record pad add err in csi%d video bin", _FILE_,
              __LINE__, i, csiNum);
        goto main_end;
      }

      if (gst_pad_link(videoBin[csiNum].getBinRecordSrcPad(i),
                       encoderBin[i].getBinSinkPad()) != GST_PAD_LINK_OK) {
        __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record pad link err", _FILE_,
              __LINE__, i);
        goto main_end;
      }
    }

    if (cmdArg.stream_en[STREAM_REC]) {
      if (!muxSinkBin[i].init(i)) {
        __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record sink init err. Aborting.", _FILE_,
              __LINE__, i);
        goto main_end;
      }

      if (cmdArg.dual_enc == TRUE) {
        if (!recordBin[i].init(i, cmdArg.crop_en[csiNum])) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record init err", _FILE_, __LINE__,
                i, csiNum);
          goto main_end;
        }

        if (!videoBin[csiNum].addBinRecordSrcPad(i)) {
          __LOG(LOG_CRIT,
                "[GST][%s:%d] ch%d record pad add err in csi%d video bin",
                _FILE_, __LINE__, i, csiNum);
          goto main_end;
        }

        if (gst_pad_link(videoBin[csiNum].getBinRecordSrcPad(i),
                         recordBin[i].getBinSinkPad()) != GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record pad link err", _FILE_,
                __LINE__, i);
          goto main_end;
        }

        if (gst_pad_link(recordBin[i].getBinSrcPad(),
                         muxSinkBin[i].getBinQueuePad()) != GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record sink pad link err", _FILE_,
                __LINE__, i);
          goto main_end;
        }
      } else {
        if (!encoderBin[i].addBinRecSrcPad()) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record pad add err in encoderBin",
                _FILE_, __LINE__, i);
          goto main_end;
        }

        if (gst_pad_link(encoderBin[i].getBinRecSrcPad(),
                         muxSinkBin[i].getBinQueuePad()) != GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d record sink pad link err", _FILE_,
                __LINE__, i);
          goto main_end;
        }
      }
      // g_thread_new("split-timer-thread", (GThreadFunc)splitTimerStart,
      // &muxSinkBin[chNum]);
    }

    if (cmdArg.stream_en[STREAM_RTSP]) {
      if (!rtspServerBin[i].init(i, cmdArg.crop_en[csiNum])) {
        __LOG(LOG_CRIT, "[GST][%s:%d] ch%d rtsp pad link err", _FILE_, __LINE__,
              i);
        goto main_end;
      }

      if (cmdArg.dual_enc == TRUE) {
        if (!videoBin[csiNum].addBinRtspSrcPad(i)) {
          __LOG(LOG_CRIT,
                "[GST][%s:%d] ch%d rtsp pad add err in csi%d video bin", _FILE_,
                __LINE__, i, csiNum);
          goto main_end;
        }

        if (gst_pad_link(videoBin[csiNum].getBinRtspSrcPad(i),
                         rtspServerBin[i].getBinSinkPad()) != GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d rtsp pad link err", _FILE_,
                __LINE__, i);
          goto main_end;
        }
      } else {
        if (!encoderBin[i].addBinRtspSrcPad()) {
          __LOG(LOG_CRIT,
                "[GST][%s:%d] ch%d rtsp pad add err in csi%d encoderBin",
                _FILE_, __LINE__, i, csiNum);
          goto main_end;
        }

        if (gst_pad_link(encoderBin[i].getBinRtspSrcPad(),
                         rtspServerBin[i].getBinSinkPad()) != GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d rtsp pad link err", _FILE_,
                __LINE__, i);
          goto main_end;
        }
      }
      // else __LOG(LOG_NOTICE, "[GST][%s:%d] Record ch[%d] pad link", _FILE_,
      // __LINE__, chNum);
    }

  }

  /* AudioBin is shared by every recording mux and the audio RTSP mount.  It
   * must be constructed once, after all enabled video/mux bins exist; doing
   * this in the channel loop rebuilt the same named elements for every camera
   * and prevented the H.265 + audio configuration from reaching PLAYING. */
  if (cmdArg.audio_en) {
    if (!audioBin.init()) {
      __LOG(LOG_CRIT, "[GST][%s:%d] audio bin init err", _FILE_, __LINE__);
      goto main_end;
    }

    if (cmdArg.stream_en[STREAM_REC]) {
      for (i = 0; i < MAX_CHANNEL; i++) {
        if (!cmdArg.cam[i].enable)
          continue;

        if (!audioBin.addBinSrcPad(i)) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d audio src pad add err", _FILE_,
                __LINE__, i);
          goto main_end;
        }

        if (!muxSinkBin[i].addBinAudioSinkPad()) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d audio sink pad add err", _FILE_,
                __LINE__, i);
          goto main_end;
        }

        if (gst_pad_link(audioBin.getBinSrcPad(i),
                         muxSinkBin[i].getBinAudioSinkPad()) !=
            GST_PAD_LINK_OK) {
          __LOG(LOG_CRIT, "[GST][%s:%d] ch%d audio pad link err", _FILE_,
                __LINE__, i);
          goto main_end;
        }
        __LOG(LOG_INFO, "[GST][%s:%d] ch%d audio pad link", _FILE_, __LINE__,
              i);
      }
    }

    if (cmdArg.stream_en[STREAM_RTSP]) {
      if (!rtspServerBin[4].audioInit()) {
        __LOG(LOG_CRIT, "[GST][%s:%d] rtsp audio init err", _FILE_, __LINE__);
        goto main_end;
      }
      if (!audioBin.addBinSrcPad(4)) {
        __LOG(LOG_CRIT, "[GST][%s:%d] rtsp audio src pad add err", _FILE_,
              __LINE__);
        goto main_end;
      }
      if (gst_pad_link(audioBin.getBinSrcPad(4),
                       rtspServerBin[4].getBinSinkPad()) != GST_PAD_LINK_OK) {
        __LOG(LOG_CRIT, "[GST][%s:%d] rtsp audio pad link err", _FILE_,
              __LINE__);
        goto main_end;
      }
    }
  }

  // Enable timestamp debug at startup if requested via argv.
  if (cmdArg.dbg_cap_ts && cmdArg.stream_en[STREAM_CAP]) {
    for (i = 0; i < MAX_CHANNEL; i++) {
      if (cmdArg.cam[i].enable) {
        captureBin[i].setTimeStampDebug();
      }
    }
  }
  if (cmdArg.dbg_rtsp_ts && cmdArg.stream_en[STREAM_RTSP]) {
    for (i = 0; i < MAX_CHANNEL; i++) {
      if (cmdArg.cam[i].enable) {
        rtspServerBin[i].setTimeStampDebug();
      }
    }
    if (cmdArg.audio_en) {
      rtspServerBin[4].setTimeStampDebug();
    }
  }

  // gst_element_set_state(pipeline, GST_STATE_PLAYING);
  // signal(SIGINT, handle_sigint);
  GST_DEBUG_BIN_TO_DOT_FILE(GST_BIN(pipeline), GST_DEBUG_GRAPH_SHOW_ALL,
                            gst_element_get_name(pipeline));
  // GST_DEBUG_BIN_TO_DOT_FILE_WITH_TS(GST_BIN(pipeline),
  // GST_DEBUG_GRAPH_SHOW_VERBOSE, gst_element_get_name(pipeline));

  gst_pipeline_use_clock(GST_PIPELINE(pipeline), gst_system_clock_obtain());
  // gst_pipeline_use_clock(GST_PIPELINE(pipeline),
  // gst_element_get_clock(videoBin[0].be.src));
  // gst_pipeline_use_clock(GST_PIPELINE(pipeline),
  // gst_element_get_clock(audioBin.be.src));

  // gst_element_set_base_time(pipeline, 0);
  // gst_element_set_start_time(pipeline, GST_CLOCK_TIME_NONE);

  bus = gst_element_get_bus(pipeline);
  if (!bus) {
    __LOG(LOG_CRIT, "[GST][%s:%d] bus get error from pipeline", _FILE_,
          __LINE__);
    goto main_end;
  }

  gst_bus_add_watch(bus, bus_message_parse, threadArgs);

  gst_object_unref(bus);

  if (cmdArg.play_delay) {
    ret = gst_element_set_state(pipeline, GST_STATE_PAUSED);

    __LOG(LOG_INFO, "[GST][%s:%d] paused : %s", _FILE_, __LINE__,
          stateChangeReturnStr[ret]);
    if (ret == GST_STATE_CHANGE_FAILURE) {
      __LOG(LOG_CRIT, "[GST][%s:%d] pipeline state paused error", _FILE_,
            __LINE__);
      goto main_end;
    } else if (ret == GST_STATE_CHANGE_NO_PREROLL) {
      is_live = TRUE;
      //__LOG(LOG_NOTICE, "[GST][%s:%d] pipeline state paused", _FILE_,
      //__LINE__);
    }

    __LOG(LOG_NOTICE, "[GST][%s:%d] delay %d sec for play", __FILE__, __LINE__,
          cmdArg.play_delay);
    sleep(cmdArg.play_delay);
  }

#if 1
  for (i = 0; i < MAX_VIDEO_SRC; i++) {
    if (videoBin[i].be.bin != NULL) {
      g_timeout_add(cmdArg.config_delay * 1000, config_camera,
                    GINT_TO_POINTER(i));
    }
  }
#endif

  // delay 후 link_status 1차 확인. 이 시점은 아직 STREAMON 전이라 대부분 미확인(-1)
  // 으로 나오며, 확정값은 PLAYING 이후 link_status_recheck_cb 가 갱신한다.
  update_link_disconnect_mask(videoBin, "pre-playing");

  sd_mount_flag = check_sd_mount_flag();
  if (sd_mount_flag == 0) {
    cmdArg.mntDir = FALLBACKDIR;
    __LOG(LOG_NOTICE, "[GST][%s:%d] sd card no mount...file dir fallback : %s",
          _FILE_, __LINE__, FALLBACKDIR);
  }

  ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
  __LOG(LOG_NOTICE, "[GST][%s:%d] playing : %s", _FILE_, __LINE__,
        stateChangeReturnStr[ret]);
  if (ret == GST_STATE_CHANGE_FAILURE) {
    __LOG(LOG_CRIT, "[GST][%s:%d] pipeline state playing error", _FILE_,
          __LINE__);
    goto main_end;
  }

  /* link_status 는 STREAMON 때 드라이버가 채우므로 PLAYING 이후에 다시 읽어야
   * 확정값이 나온다. 그리고 preroll 이 끝나지 않는 실패는 지금까지 로그의
   * '부재' 로만 드러났으므로 능동적으로 감시한다. */
  g_timeout_add_seconds(LINK_STATUS_RECHECK_SEC, link_status_recheck_cb,
                        videoBin);
  g_timeout_add_seconds(PLAYING_WATCH_SEC, playing_watch_cb, NULL);

  /* camera health v1 producer. 관측만 하며 파이프라인을 바꾸지 않는다. */
  healthProducerStart();

  if (cmdArg.input_en) {
    terminalThread = g_thread_new(
        "terminal-thread", (GThreadFunc)check_terminal_input, threadArgs);
    if (!terminalThread) {
      __LOG(LOG_CRIT, "[GST][%s:%d] terminal thread create failed", _FILE_,
            __LINE__);
    }
  }

  if (cmdArg.stream_en[STREAM_REC] || cmdArg.audio_en) {
    __LOG(LOG_INFO, "[GST][%s:%d] split timer start (500ms interval)", _FILE_,
          __LINE__);
    g_timeout_add(500, (GSourceFunc)split_timer_callback, threadArgs);
  }

  if (cmdArg.overlay_en) {
    srtTimer_id = g_timeout_add(100, (GSourceFunc)setSRT, threadArgs);
  }

  if (cmdArg.tcp_en) {
    tcpServer->init(threadArgs);
  }

  if (cmdArg.ipc_en) {
    //__LOG(LOG_NOTICE, "[GST][%s:%d] ipc enable", _FILE_, __LINE__);
    ipcInstance->init(threadArgs);
  }

  loop = g_main_loop_new(NULL, FALSE);

  if (!loop) {
    __LOG(LOG_CRIT, "[GST][%s:%d] mainLoop create error", _FILE_, __LINE__);
  } else {
    __LOG(LOG_INFO, "[GST][%s:%d] mainLoop start", _FILE_, __LINE__);
    g_main_loop_run(loop);
  }
  //__LOG(LOG_INFO, "[GST][%s:%d] Main loop exit", _FILE_, __LINE__);

main_end:
  __LOG(LOG_INFO, "[GST][%s:%d] main loop end", _FILE_, __LINE__);

  /* fragment-closed worker 와 threadArgs 는 아래 EOS 대기가 꺼낸 ELEMENT 메시지를
   * bus_message_parse 로 넘길 때까지 살아 있어야 하므로 대기 뒤에 정리한다(#142). */

  /* 1) Terminal thread 종료 (stdin poll 중지) */
  if (terminalThread) {
    __LOG(LOG_INFO, "[GST][%s:%d] joining terminal thread...", __FILE__, __LINE__);
    g_thread_join(terminalThread);
    g_thread_unref(terminalThread);
  }
  if (srtTimer_id) {
    g_source_remove(srtTimer_id);
  }

  /* 2) RTSP 서버 중지 (클라이언트 세션 정리) */
  __LOG(LOG_INFO, "[GST][%s:%d] stopping RTSP server...", __FILE__, __LINE__);
  rtspServerStop();

  /* 3) Pipeline EOS 전송 후 타임아웃 대기 */
  __LOG(LOG_INFO, "[GST][%s:%d] sending EOS to pipeline...", _FILE_,
        __LINE__);
  gst_element_send_event(pipeline, gst_event_new_eos());

  /* 메인 루프가 멈춰 bus watch 가 돌지 않으므로 bus 에서 EOS/ERROR/ELEMENT 를 직접 꺼낸다.
   * PAUSED 미만이면 EOS 가 흐르지 않고, watch 가 이미 EOS 를 받았으면 bin 이
   * 다시 올리지 않으므로 기다리지 않는다.
   * ELEMENT(마지막 조각의 splitmuxsink-fragment-closed)는 bus watch 와 같은 경로인
   * bus_message_parse 로 넘겨 worker 큐에 들어가게 하고, ERROR 는 기록만 하고 남은
   * EOS_WAIT_SEC 예산 안에서 EOS 를 계속 기다린다. EOS 수신 또는 예산 소진 때에만
   * 대기를 끝낸다(#142). */
  if (pipeline && GST_STATE(pipeline) >= GST_STATE_PAUSED && !g_eos_msg_seen) {
    GstBus *eos_bus = gst_element_get_bus(pipeline);
    if (eos_bus) {
      gint64 deadline_us =
          g_get_monotonic_time() + (gint64)EOS_WAIT_SEC * G_USEC_PER_SEC;
      while (TRUE) {
        gint64 remain_us = deadline_us - g_get_monotonic_time();
        GstMessage *msg = NULL;
        if (remain_us > 0)
          msg = gst_bus_timed_pop_filtered(
              eos_bus, (GstClockTime)remain_us * GST_USECOND,
              (GstMessageType)(GST_MESSAGE_EOS | GST_MESSAGE_ERROR |
                               GST_MESSAGE_ELEMENT));
        if (!msg) {
          __LOG(LOG_WARNING, "[GST][%s:%d] EOS wait timeout (%d sec), going NULL",
                _FILE_, __LINE__, EOS_WAIT_SEC);
          break;
        }
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ELEMENT) {
          bus_message_parse(eos_bus, msg, threadArgs);
          gst_message_unref(msg);
          continue;
        }
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
          GError *err = NULL;
          gst_message_parse_error(msg, &err, NULL);
          __LOG(LOG_ERR,
                "[GST][%s:%d] error while waiting EOS: %s from element(%s), keep waiting",
                _FILE_, __LINE__, err ? err->message : "unknown",
                GST_MESSAGE_SRC_NAME(msg));
          if (err)
            g_error_free(err);
          gst_message_unref(msg);
          continue;
        }
        __LOG(LOG_INFO, "[GST][%s:%d] EOS received", _FILE_, __LINE__);
        gst_message_unref(msg);
        break;
      }
      gst_object_unref(eos_bus);
    }
  }

  /* 대기 중 큐에 넣은 fragment-closed 가 모두 처리된 뒤(worker join) 정리한다(#142). */
  stop_fragment_closed_worker();

  if (threadArgs)
    g_free(threadArgs);

  /* 3) Pipeline NULL 전환 (3초 타임아웃) */
  gst_element_set_state(pipeline, GST_STATE_NULL);
  {
    GstState state;
    GstStateChangeReturn ret;
    ret = gst_element_get_state(pipeline, &state, NULL, 3 * GST_SECOND);
    if (ret == GST_STATE_CHANGE_SUCCESS) {
      __LOG(LOG_INFO, "[GST][%s:%d] Pipeline unset successfully", _FILE_,
            __LINE__);
    } else {
      __LOG(LOG_CRIT, "[GST][%s:%d] Pipeline state change timeout, forcing exit",
            _FILE_, __LINE__);
    }
  }

  if (pipeline) {
    __LOG(LOG_NOTICE, "[GST][%s:%d] unreferencing pipeline...", __FILE__, __LINE__);
    gst_object_unref(pipeline);
    __LOG(LOG_CRIT, "[GST][%s:%d] pipeline unreferenced", __FILE__, __LINE__);
  }

  if (cmdArg.tcp_en) {
    __LOG(LOG_INFO, "[GST][%s:%d] destroying TCP server...", __FILE__, __LINE__);
    tcpServer->destroy();
  }

  if (cmdArg.ipc_en) {
    ipcInstance->destroy();
  }

  if (loop) {
    //__LOG(LOG_NOTICE, "[GST][%s:%d] g_main_loop_unref", _FILE_, __LINE__);
    g_main_loop_unref(loop);
  }

  removeSignalHandler();

  max9296_prepare_release_owner_lock(max9296_owner_fd);

  //__LOG(LOG_NOTICE, "[GST][%s:%d] exit", _FILE_, __LINE__);
  exit(app_exit_code);
}
