/*
 * 분할 판정(splitCheck)과 파일명(format_location)의 실제 코드를 가상 시계로 돌린다 (이슈 #94).
 * run-split-minute-name-test.sh 가 @PRODUCTION@ 자리에 소스의 정의를 그대로 넣어 컴파일한다.
 *
 * 흉내 내는 것은 셋뿐이다.
 *   splitmuxsink  내용 시각(running-time)이 duration 을 채우거나 요청받은 시각을 지나면 새 파일을 연다.
 *   버스 메시지   fragment-opened 는 파일이 열린 뒤 msg_us 가 지나야 메인 루프에 닿는다.
 *   타이머        splitCheck 는 500ms 마다 한 번 돈다.
 */
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

/* ---- glib/gst 대역 ---- */
typedef int gint;
typedef unsigned int guint;
typedef int gboolean;
typedef char gchar;
typedef char *gchararray;
typedef unsigned char guint8;
typedef int64_t gint64;
typedef uint64_t guint64;
typedef void *gpointer;
typedef uint64_t GstClockTime;
struct GstElement {};
struct GstClock {};
struct GMutex {};
struct GDateTime { gint64 us; };
#define TRUE 1
#define FALSE 0
#define G_MININT INT_MIN
#define G_MAXINT INT_MAX
#define G_MAXUINT64 UINT64_MAX
#define G_GUINT64_FORMAT "lu"
#define ABS(a) (((a) < 0) ? -(a) : (a))
#define GST_SECOND ((GstClockTime)1000000000)
#define GST_MSECOND ((GstClockTime)1000000)
#define GST_CLOCK_TIME_NONE ((GstClockTime)-1)
#define GST_CLOCK_TIME_IS_VALID(t) ((t) != GST_CLOCK_TIME_NONE)
#define G_LOCK(x) ((void)0)
#define G_UNLOCK(x) ((void)0)
#define g_atomic_int_set(p, v) (*(p) = (v))
#define g_atomic_int_get(p) (*(p))
#define _FILE_ "test"
enum { LOG_ERR = 3, LOG_NOTICE = 5, LOG_INFO = 6, LOG_DEBUG = 7 };

static gint64 now_us;   /* 가상 벽시계 */
static gint64 base_us;  /* 파이프라인 base-time 에 해당하는 벽시계 */
static std::vector<std::string> logs;

static void sim_log(int level, const char *fmt, ...) {
  if (level > LOG_NOTICE) return;
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  logs.push_back(buf);
}
#define __LOG(...) sim_log(__VA_ARGS__)

static GDateTime *dt_new(gint64 us) { GDateTime *d = new GDateTime; d->us = us; return d; }
static GDateTime *g_date_time_new_now_local() { return dt_new(now_us); }
static GDateTime *g_date_time_new_from_unix_local(gint64 s) { return dt_new(s * 1000000); }
static GDateTime *g_date_time_add_minutes(GDateTime *d, gint m) { return dt_new(d->us + m * 60000000LL); }
static GDateTime *g_date_time_add_seconds(GDateTime *d, double s) { return dt_new(d->us + (gint64)(s * 1e6)); }
static gint g_date_time_get_second(GDateTime *d) { return (d->us / 1000000) % 60; }
static gint g_date_time_get_minute(GDateTime *d) { return (d->us / 60000000) % 60; }
static gint g_date_time_get_microsecond(GDateTime *d) { return d->us % 1000000; }
static gint64 g_date_time_to_unix(GDateTime *d) { return d->us / 1000000; }
static void g_date_time_unref(GDateTime *d) { delete d; }
static gchar *g_date_time_format(GDateTime *d, const gchar *f) {
  time_t s = d->us / 1000000;
  struct tm tm;
  char buf[64];
  gmtime_r(&s, &tm);
  strftime(buf, sizeof(buf), f, &tm);
  return strdup(buf);
}
static gint64 g_get_monotonic_time() { return now_us; }
static gchar *g_strdup(const gchar *s) { return s ? strdup(s) : NULL; }
static void g_free(gpointer p) { free(p); }
static size_t g_strlcpy(gchar *d, const gchar *s, size_t n) { snprintf(d, n, "%s", s); return strlen(s); }
static int g_strcmp0(const char *a, const char *b) { return (a && b) ? strcmp(a, b) : (a != b); }
static void g_mutex_lock(GMutex *) {}
static void g_mutex_unlock(GMutex *) {}

static GstElement pipeline_obj, *pipeline = &pipeline_obj;
static GstClock clock_obj;
static GstClock *gst_element_get_clock(GstElement *) { return &clock_obj; }
static GstClockTime gst_clock_get_time(GstClock *) { return (GstClockTime)now_us * 1000; }
static GstClockTime gst_element_get_base_time(GstElement *) { return (GstClockTime)base_us * 1000; }
static void gst_object_unref(gpointer) {}

/* ---- 파일 입출력은 호스트의 /tmp 를 건드리지 않게 막는다 ---- */
#define O_WRONLY 1
#define O_CREAT 0100
#define O_TRUNC 01000
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
static int sim_open(const char *, int, int) { return -1; }
#define open sim_open
#define flock(fd, op) (-1)
static int safe_write_file(const char *, const char *) { return 0; }
#define DEFAULT_START_VIDEO_TIME_PATH "unused"

/* ---- 앱 전역 ---- */
#define MAX_CHANNEL 4
static struct {
  struct { gboolean enable; } cam[MAX_CHANNEL];
  gint split_max_msec = 5000, split_diff_msec = 200, duration = 1, split_audio_min_msec = 1000;
  gboolean dual_enc = FALSE, audio_en = FALSE;
  const char *muxer = "mp4", *mntDir = "/dev/shm", *ohtName = "T";
} cmdArg;
static guint8 g_link_disconnect_mask = 0;
struct ThreadArgs { void *arg1, *arg2, *arg3, *arg4, *arg5; };

/* @PRODUCTION:DEFINES@ */
/* @PRODUCTION:DATA@ */

class MuxSinkBin {
 public:
  MuxSinkBin() {
    memset(&muxSinkData, 0, sizeof(muxSinkData));
    muxSinkData.split_running_time = muxSinkData.last_running_time = GST_CLOCK_TIME_NONE;
    muxSinkData.last_end_time = muxSinkData.last_duration = GST_CLOCK_TIME_NONE;
    muxSinkData.split_rt_stale = 1;
  }
  guint8 getStartFlag() { return muxSinkData.start_f; }
  gboolean splitNow(gpointer, gboolean, GstClockTime rt) { requests.push_back((gint64)(rt / 1000)); return TRUE; }
  gint getSplitMsec();
  void setSplitMsec(gint msec);
  GstClockTime getSplitRunningTime();
  void setSplitRunningTime(GstClockTime rt);
  gboolean isSplitRunningTimeFresh();
  gint getSplitNameMinute();
  void handleFragmentOpened(const gchar *location, GstClockTime running_time);

  MuxSinkData muxSinkData;
  std::vector<gint64> requests; /* 요청받은 분할 시각(running-time, us) */
};
class EncoderBin {
 public:
  void forceKeyframe(GstClockTime) {}
};

static GMutex timestamp_cache_mutex;
static gint64 last_cache_unix_sec = -1, last_marked_epoch = -1, split_target_epoch_sec = 0;
static gchar cached_date_str[32], cached_timestamp_str[32];

/* @PRODUCTION:MUX@ */
/* @PRODUCTION:MAIN@ */

/* ---- 가상 실행 ---- */
struct Channel {
  gint64 first_open_us; /* 첫 파일이 열리는 벽시계 (기동 지연 포함) */
  gint64 lag_us;        /* 이후 내용이 muxer 에 닿기까지의 지연 */
  gint64 msg_us;        /* fragment-opened 가 메인 루프에 닿기까지의 지연 */
  gint64 first_rt_us;   /* 첫 버퍼의 running-time (채널마다 한두 프레임 다를 수 있다) */
};
struct Scenario {
  gint64 base_us, tick_us, run_us; /* base-time, 첫 타이머 시각, 실행 길이 */
  std::vector<Channel> ch;
  gint extra_ch = -1;       /* 이 채널만 extra_rt_us 에서 한 번 더 자른다(실제 어긋남 만들기) */
  gint64 extra_rt_us = 0;
  gint64 stream_lead_us = 0; /* STREAM_START 가 첫 파일보다 이만큼 먼저 온다 */
};
struct File { gint ch; std::string name; gint64 wall_us, rt_us; };
struct Result {
  std::vector<File> files;
  gint reopened = 0;       /* 같은 이름을 다시 연 횟수 */
  gint64 lost_us = 0;      /* 그 때문에 덮인 분량 */
};

static const gint64 S = 1000000, M = 60 * S;
/* 2026-10-21 15:15:00 을 UTC 로 둔 기준. 분 단위 값만 쓰이므로 날짜 자체는 뜻이 없다. */
static const gint64 T0 = 1792595700LL * S;

struct Mux { /* splitmuxsink 하나 */
  bool started = false;
  gint64 frag_rt = 0;
  std::vector<std::pair<gint64, gint64>> msgs; /* 메인 루프 도착 시각, running-time */
};

/* 다음 새 파일의 running-time: duration 을 채우는 때와 요청받은 때 중 빠른 쪽 */
static gint64 next_cut_rt(const Mux &m, const std::vector<gint64> &requests) {
  gint64 rt = m.frag_rt + (gint64)cmdArg.duration * M;
  for (gint64 q : requests) rt = std::min(rt, std::max(q, m.frag_rt));
  return rt;
}

static Result simulate(const Scenario &sc) {
  MuxSinkBin mux[MAX_CHANNEL];
  EncoderBin enc[MAX_CHANNEL];
  ThreadArgs args = {NULL, NULL, mux, NULL, enc};
  Mux st[MAX_CHANNEL];
  Result r;
  const gint n = sc.ch.size();
  const gint64 end = sc.base_us + sc.run_us;
  gint64 tick = sc.tick_us;

  base_us = sc.base_us;
  for (gint i = 0; i < MAX_CHANNEL; i++) { cmdArg.cam[i].enable = i < n; mux[i].muxSinkData.ch = i; }
  if (sc.extra_ch >= 0) mux[sc.extra_ch].requests.push_back(sc.extra_rt_us);

  while (true) {
    gint64 at = tick;
    gint who = -1;
    enum { TIMER, OPEN, MESSAGE } what = TIMER;
    for (gint i = 0; i < n; i++) {
      gint64 cut = sc.ch[i].first_open_us;
      if (st[i].started)
        cut = std::max(sc.base_us + next_cut_rt(st[i], mux[i].requests) + sc.ch[i].lag_us, now_us);
      if (cut < at) { at = cut; who = i; what = OPEN; }
      if (!st[i].msgs.empty() && st[i].msgs.front().first <= at) { at = st[i].msgs.front().first; who = i; what = MESSAGE; }
    }
    if (at >= end) break;
    now_us = at;
    if (what == TIMER) {
      for (gint i = 0; i < n; i++)
        if (now_us > sc.ch[i].first_open_us - sc.stream_lead_us) mux[i].muxSinkData.start_f = 1;
      splitCheck(&args, 0);
      tick += 500000;
    } else if (what == MESSAGE) {
      mux[who].handleFragmentOpened("f", (GstClockTime)st[who].msgs.front().second * 1000);
      st[who].msgs.erase(st[who].msgs.begin());
    } else {
      std::vector<gint64> &rq = mux[who].requests;
      const gint64 rt = st[who].started ? next_cut_rt(st[who], rq) : sc.ch[who].first_rt_us;
      rq.erase(std::remove_if(rq.begin(), rq.end(), [&](gint64 q) { return q <= rt; }), rq.end());
      gchar *loc = format_location(NULL, 0, &mux[who].muxSinkData);
      for (const File &f : r.files)
        if (f.ch == who && f.name == loc) { r.reopened++; r.lost_us += rt - st[who].frag_rt; break; }
      r.files.push_back({who, loc, now_us, rt});
      free(loc);
      st[who].started = true;
      st[who].frag_rt = rt;
      mux[who].muxSinkData.start_f = 1;
      st[who].msgs.push_back({now_us + sc.ch[who].msg_us, rt});
    }
  }
  return r;
}

/* splitCheck 와 format_location 의 상태가 함수 안 static 이라 실행마다 새 프로세스가 필요하다. */
struct Brief { gint reopened; gint64 lost_us, late_us, spread_us; gint forced, gaps; };
static Brief run(const Scenario &sc, bool verbose = false) {
  int fd[2];
  if (pipe(fd) != 0) exit(2);
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) exit(2);
  if (pid == 0) {
    Result r = simulate(sc);
    Brief b = {r.reopened, r.lost_us, 0, 0, 0, 0};
    /* 채널별 마지막 파일이 분 시작에서 얼마나 떨어져 열렸고, 채널끼리 내용이 얼마나 다른가 */
    std::map<gint, File> last;
    for (const File &f : r.files) last[f.ch] = f;
    gint64 lo = INT64_MAX, hi = INT64_MIN;
    for (auto &kv : last) {
      gint64 off = kv.second.wall_us % M;
      if (off > M / 2) off = M - off;
      b.late_us = std::max(b.late_us, off);
      lo = std::min(lo, kv.second.rt_us);
      hi = std::max(hi, kv.second.rt_us);
    }
    b.spread_us = hi - lo;
    /* 파일이 없는 채널이 있는 분의 수. 앱은 모든 채널이 같은 분의 파일을 닫아야 그 분을 완료로 표시한다.
     * 첫 분은 이름이 갈린 시작에서 어차피 채우지 못하고, 마지막 분은 실행이 끝나 잘리므로 세지 않는다. */
    std::map<std::string, std::set<gint>> minutes;
    for (const File &f : r.files) minutes[f.name.substr(0, f.name.find("-ch"))].insert(f.ch);
    for (auto it = minutes.begin(); it != minutes.end(); ++it)
      b.gaps += it != minutes.begin() && std::next(it) != minutes.end() && it->second.size() < sc.ch.size();
    for (const std::string &l : logs) b.forced += l.find("Snap-back split") != std::string::npos;
    if (verbose) {
      for (const std::string &l : logs) printf("      log %s\n", l.c_str());
      for (const File &f : r.files)
        printf("      ch%d %s opened :%06.3f content %.3fs\n", f.ch, f.name.c_str(), (f.wall_us % M) / 1e6, f.rt_us / 1e6);
    }
    fflush(stdout);
    _exit(write(fd[1], &b, sizeof(b)) == (ssize_t)sizeof(b) ? 0 : 3);
  }
  close(fd[1]);
  Brief b;
  const bool ok = read(fd[0], &b, sizeof(b)) == (ssize_t)sizeof(b);
  close(fd[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (!ok || status != 0) { printf("FAIL simulation died (status %d)\n", status); exit(2); }
  return b;
}

static gint failures = 0;
static void expect(const char *kind, const char *name, bool ok, const Brief &b) {
  printf("%-4s [%s] %s (reopened %d, lost %.2fs, last file %.2fs from the minute, spread %.2fs, forced %d, gaps %d)\n",
         ok ? "ok" : "FAIL", kind, name, b.reopened, b.lost_us / 1e6, b.late_us / 1e6, b.spread_us / 1e6, b.forced, b.gaps);
  failures += !ok;
}

/* base 는 분 시작에서의 오프셋, open 은 첫 파일이 열리는 오프셋, tick 은 타이머 위상 (모두 초) */
static Scenario start_at(double base, double open, double tick, double lag = 0.15, gint channels = 2, double run_s = 250) {
  Scenario sc;
  sc.base_us = T0 + (gint64)(base * S);
  sc.run_us = (gint64)(run_s * S);
  sc.tick_us = T0 + (gint64)(tick * S);
  while (sc.tick_us > sc.base_us) sc.tick_us -= 500000;
  sc.tick_us += 500000;
  for (gint i = 0; i < channels; i++)
    sc.ch.push_back({T0 + (gint64)(open * S) + i * 4000, (gint64)(lag * S) + i * 4000, 3000, 0});
  return sc;
}

int main(int argc, char **argv) {
  const bool verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
  now_us = T0 - M;

  /* 1. 정상 녹화 중(값은 2026-11-27 11:56 로그에서 가져왔다): 한 채널은 :00.403 에 새 파일을 열었고 다른 채널은
   *    :00.459 에 연다. 타이머가 그 사이 :00.427 에 돌아 서로 다른 조각의 내용 시각을 비교했다. */
  Scenario sc;
  Brief b;
  for (gint first : {0, 1})
    for (gint64 frame : {0, 67000}) { /* 뒤 채널의 내용이 15fps 한 프레임 늦은 경우까지 */
      sc = start_at(0, 0.403, 0.427, 0.403);
      sc.ch[first].lag_us = 403000;
      sc.ch[first].first_open_us = T0 + 403000;
      sc.ch[!first].lag_us = 459000;
      sc.ch[!first].first_open_us = T0 + 459000;
      sc.ch[!first].first_rt_us = frame;
      b = run(sc, verbose);
      expect("change", first ? (frame ? "timer between rollovers, ch1 first, one frame apart" : "timer between rollovers, ch1 first")
                             : (frame ? "timer between rollovers, ch0 first, one frame apart" : "timer between rollovers, ch0 first"),
             b.reopened == 0 && b.forced == 0, b);
    }

  /*    두 채널이 파일을 여는 벽시계만 0.35초 벌어져 있어도(내용은 같다) 자르지 않는다. */
  for (double tick : {0.02, 0.3}) {
    sc = start_at(0, 0.15, tick);
    sc.ch[1].lag_us = 500000;
    sc.ch[1].first_open_us = T0 + 500000;
    b = run(sc, verbose);
    expect(tick < 0.1 ? "keep" : "change", tick < 0.1 ? "late file opening alone, timer before both" : "late file opening alone, timer in between",
           b.reopened == 0 && b.forced == 0, b);
  }

  /* 2. 값은 2026-10-21 15:16 로그에서 가져왔다(4채널): 시작 정렬 분할이 자연 분할 0.78초 뒤를 다시 잘랐다. */
  b = run(start_at(-0.491, 3.135, 0.092, 0.91, 4), verbose);
  expect("change", "start alignment right after a due rollover", b.reopened == 0, b);

  /*    채널의 내용이 15fps 한 프레임 다르고, 시작 정렬이 자르려는 시각이 두 채널의 자연 분할 사이에 든다. */
  for (gint later : {0, 1}) {
    sc = start_at(0.3, 1.2, 0.12, 0.9);
    sc.ch[later].first_rt_us = 67000;
    b = run(sc, verbose);
    expect("change", later ? "start alignment between two due rollovers, ch1 one frame later" : "start alignment between two due rollovers, ch0 one frame later",
           b.reopened == 0 && b.gaps == 0, b);
  }

  /* 3. 자연 분할이 분 시작 몇 초 전에 이미 새 분 이름으로 열렸는데 시작 정렬이 다시 잘랐다. */
  b = run(start_at(-3, 1.2, 0.1, 0.9), verbose);
  expect("change", "start alignment after the minute's file is open", b.reopened == 0, b);

  /* 4. :59 초에 켜면 첫 파일이 이미 다음 분 이름을 쓴다. */
  b = run(start_at(59 - 60, 59.151 - 60, 0.006), verbose);
  expect("change", "app started in the last second of a minute", b.reopened == 0, b);

  /* 5~9. 정렬 자체는 그대로 일어나야 한다. */
  b = run(start_at(20, 20.2, 0.1), verbose);
  expect("keep", "start at :20 is still aligned to the minute", b.reopened == 0 && b.late_us < 1500000, b);
  b = run(start_at(1.8, 2.0, 0.1), verbose);
  expect("keep", "start at :02 is still aligned to the minute", b.reopened == 0 && b.late_us < 1500000, b);
  b = run(start_at(57 - 60, 57.2 - 60, 0.1), verbose);
  expect("keep", "start at :57 is still aligned to the minute", b.reopened == 0 && b.late_us < 1500000, b);
  for (gint late : {0, 1})
    for (double extra : {3.0, 35.0}) {
      sc = start_at(0.1, 0.3, 0.45);
      sc.extra_ch = late;
      sc.extra_rt_us = M + (gint64)(extra * S);
      b = run(sc, verbose);
      expect("keep", extra < 30 ? (late ? "ch1 really 3s late is cut again" : "ch0 really 3s late is cut again")
                                : (late ? "ch1 really 35s late is cut again" : "ch0 really 35s late is cut again"),
             b.forced > 0 && b.spread_us == 0, b);
    }

  /*    한 채널만 3초 늦고, 타이머가 정상인 두 채널의 사이에 돈다: 접은 뒤에도 3초가 보여야 한다. */
  sc = start_at(0, 0.403, 0.427, 0.403, 3);
  sc.ch[2].lag_us = 459000;
  sc.ch[2].first_open_us = T0 + 459000;
  sc.extra_ch = 1;
  sc.extra_rt_us = M + 3 * S;
  b = run(sc, verbose);
  expect("keep", "a 3s late channel is seen while the others roll over", b.forced > 0 && b.spread_us == 0, b);

  /*    첫 파일이 :59.0 을 사이에 두고 열려 채널마다 이름의 분이 다르면(값은 2026-10-17 10:58 로그에서 가져왔다)
   *    정렬해야 한다. 건너뛰면 다음 분의 파일이 없는 채널이 생겨 그 분이 완료되지 않는다. */
  for (gint late : {0, 2}) {
    sc = start_at(-1.600, -1.328, 0.104, 0.272, 4);
    for (gint i = late; i < late + 2; i++) sc.ch[i].first_open_us += 919000;
    b = run(sc, verbose);
    expect("keep", late ? "first files in two minutes, ch2 and ch3 later" : "first files in two minutes, ch0 and ch1 later",
           b.gaps == 0 && b.late_us < 1500000, b);
  }

  /* 10. 타이머는 STREAM_START 만 보고 첫 목표를 정하므로, 첫 파일이 열리기 전에 돌 수 있다. 그 뒤에 연
   *     첫 파일도 지금 분의 이름이어야 한다. 목표 분의 이름을 쓰면 분 시작의 강제 분할이 그 파일을 덮어쓴다.
   *     값은 2026-10-19 19:40 로그(4채널, 타이머가 채널들 사이)와 2026-08-10 05:51 로그(타이머가 두 채널보다 먼저)에서 가져왔다. */
  sc = start_at(-26.700, -26.345, -26.322, 0.355, 4);
  sc.stream_lead_us = 100000;
  sc.ch[3].first_open_us = T0 - 26336000;
  sc.ch[0].first_open_us = T0 - 26315000;
  sc.ch[1].first_open_us = T0 - 26304000;
  b = run(sc, verbose);
  expect("change", "timer between the first files, ch0 and ch1 later", b.reopened == 0 && b.gaps == 0 && b.late_us < 1500000, b);
  sc = start_at(-19.600, -19.230, -19.294, 0.370);
  sc.stream_lead_us = 200000;
  sc.ch[0].first_open_us = T0 - 19156000;
  b = run(sc, verbose);
  expect("change", "timer before both first files", b.reopened == 0 && b.gaps == 0 && b.late_us < 1500000, b);

  /* 11. 시작 시각 0.1초 간격 x 타이머 위상 5가지 x 기동 지연 3가지(3.6초까지) x STREAM_START 2가지:
   *     두 채널이 함께 열리면 같은 이름을 다시 열지 않고 빠지는 분도 없다. */
  gint runs = 0, bad = 0, misaligned = 0, gaps = 0;
  gint64 lost = 0;
  for (gint start = 0; start < 600; start++)
    for (double phase : {0.02, 0.12, 0.22, 0.32, 0.42})
      for (double boot : {0.15, 0.9, 3.6}) for (gint64 lead : {0, 300000}) {
        const double base = start / 10.0 - 60;
        sc = start_at(base, base + boot, phase, std::min(boot, 0.9), 2, 200);
        sc.stream_lead_us = lead;
        b = run(sc);
        runs++;
        bad += b.reopened > 0;
        lost += b.lost_us;
        misaligned += b.late_us >= 5000000;
        gaps += b.gaps > 0;
      }
  printf("%-4s [change] sweep: %d starts, %d reopened a minute (%.1fs lost), %d left 5s or more from the minute, %d with gaps\n",
         bad || misaligned || gaps ? "FAIL" : "ok", runs, bad, lost / 1e6, misaligned, gaps);
  failures += bad || misaligned || gaps;

  printf("split minute name test: %s\n", failures ? "FAILED" : "PASSED");
  return failures ? 1 : 0;
}
