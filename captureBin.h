#ifndef _CAPTUREBIN_H_
#define _CAPTUREBIN_H_

#include "util.h"
#include <turbojpeg.h>
#include <deque>
#include <mutex>
#include <memory>
#include <atomic>

#define CAP_LOG_KEY "CAP"
#define TURBO_JPEG

// Forward declaration for async capture task
typedef struct _AsyncCaptureTask AsyncCaptureTask;

typedef struct {
    void* arg0;
    void* arg1;
} CapArgs;

typedef enum
{
    CAP_ENC_JPEG = 0,
    CAP_ENC_TURBO =1,
    CAP_ENC_RAW =2,
    CAP_ENC_PNG =3
} CapEncType;

// Completion callback type
typedef void (*CaptureCompleteCallback)(guint8 ch, gint completed_count, gpointer user_data);

typedef struct _CaptureRequest {
    gint maxCnt;
    gchar *filePath;
    gpointer userData;
    guint8 mode;
    gint captureCnt; // Written count (atomic)
    gint64 startTime;
    gint timeoutMs;
    std::atomic<bool> responseSent;  // Atomic for thread-safe callback prevention
    std::atomic<bool> timed_out;  // Skip pending I/O after timeout
    std::atomic<gint> droppedCnt;  // Dropped frames during this request (queue full, etc.)
    std::atomic<gint> g2dZeroCopyCnt;  // G2D 가 잘라낸 표본을 복사 없이 넘긴 장수 (#156)
    std::atomic<gint> g2dCopyCnt;      // 앞 표본이 처리 중이라 복사해서 넘긴 장수 (#156)

    _CaptureRequest() : maxCnt(0), filePath(NULL), userData(NULL), mode(0),
                        captureCnt(0), startTime(0), timeoutMs(0), responseSent(false),
                        timed_out(false), droppedCnt(0), g2dZeroCopyCnt(0), g2dCopyCnt(0) {}
    ~_CaptureRequest() { if(filePath) g_free(filePath); }
} CaptureRequest;

typedef struct _CaptureData
{
    GstElement *appsrc;
    guint8 ch;
    gint captureCnt;
    gint captureCnt_;
    gint captureMaxCnt;
    GstBuffer *buf;
    guint8 mode;
    gint fps;
    gboolean debug;
    tjhandle tjCompressor;
    CapEncType enc_type;
    gchar *filePath; 
    const gchar *extention;
    gint quality;
    gint subsamp;   // turbo: TJSAMP_* (cap.subsampling 444/422/420 에서 변환, #153)
    gboolean crop_en;   // 이 채널의 묶음에서 두 채널을 다 켰는가 (init 에서 설정)
    gint src_caps_set;  // 비-crop: appsrc 캡스를 실제 스트림 캡스로 맞췄는가 (g_atomic_int, #152)
    gboolean g2d_out;   // G2D 가 잘라낸 버퍼가 이 채널의 appsink 로 온다 (init 에서 설정, #156)
    gint g2d_zc_busy;   // 복사 없이 넘긴 G2D 표본을 작업이 쥐고 있는가 (g_atomic_int, #156)
    gint g2d_behind_reported;   // 마지막으로 알린 상태: 0 = 압축이 따라감, 1 = 밀림 (g_atomic_int, #156)
    gboolean direct_yuv;    // turbo 가 카메라 YUY2 를 RGB 변환 없이 바로 압축한다 (init 에서 설정, #158)
    gboolean g2d_copy;      // 영상 묶음이 카메라 YUY2 를 RGB16 표기로 보낸다: 캡처 G2D 가 RGBx 로 바꾼다 (init 에서 설정, #168)
    guint8 *yuv_planes;     // 직접 압축의 Y·U·V 평면 버퍼, 다시 쓴다 (작업 스레드만 쓴다, #158)
    gsize yuv_planes_size;
    // Async capture support
    GAsyncQueue *task_queue;
    GThread *worker_thread;
    std::atomic<bool> worker_running;
    std::atomic<gint> push_index;  // Index for pushed frames (incremented at push time)
    // Completion callback
    CaptureCompleteCallback complete_callback;
    gpointer callback_user_data;
    
    // Request Queue
    std::unique_ptr<std::deque<std::shared_ptr<CaptureRequest>>> request_queue;
    std::shared_ptr<CaptureRequest> current_request;
    std::unique_ptr<std::mutex> queue_mutex;
    GstElement *valve;

    // Debug/metrics
    GstClockTime last_saved_pts;  // for delta between saved frames
    gint64 last_drop_log_us;

    // Buffered capture mode (for stable PTS spacing under heavy encoders like PNG)
    gboolean buffering_active;
    std::shared_ptr<CaptureRequest> buffering_req;
    std::deque<GstBuffer*> buffering_buffers; // holds refs; consumed by appsrc
    GstClockTime buffering_first_pts;
    GstClockTime buffering_next_pts;
    GstClockTime buffering_period;
    GThread *buffering_feeder_thread;
    std::atomic<bool> buffering_feeder_running;

    // [instant-snapshot] Holds the most-recent raw source frame, refreshed each frame by a
    // probe upstream of the valve so a single-shot capture can start with zero wait for the
    // next frame. Depending on cmdArg.cap.instant this is either a deep copy (COPY/2, pins no
    // pool buffer) or just a ref (REF/1, pins one shared pool buffer). Guarded by last_src_mutex.
    GstBuffer *last_src_buffer;
    std::unique_ptr<std::mutex> last_src_mutex;
} CaptureData;

typedef struct _CaptureElement
{
    GstElement *enc;
    GstElement *queue;
    GstElement *queue2;
    GstElement *imx_convert;
    GstElement *bin;
    GstElement *appsink;
    GstElement *crop;
    GstElement *overlay;
    GstElement *capsfilter;
    GstElement *queue_sink;
    GstElement *appsrc;
    GstElement *valve;  // Valve for zero-CPU buffer dropping when not capturing
}
CaptureElement;

class CaptureBin
{
public :
	static CaptureBin* getInstance();
    CaptureBin();
    ~CaptureBin();
	gboolean init(guint8 num);
    gint setFilePath(const gchar *prefix); 
    gint startCapture(gint maxCnt);
    gint stopCapture();
    void addCaptureRequest(gint maxCnt, const gchar *prefix, gpointer userData, guint8 mode, gint timeoutMs);
    void setMode(guint8 mode);
    guint8 getMode();
    guint8 getFPS();
    gint getCaptureCnt();
    gint getCaptureCnt_();
    const gchar* getCaptureFilePath();
    GstPad* getBinSinkPad();
    void setQueueSize(guint size);
    GstStateChangeReturn setState(GstState state);
    GstState getState();
    gboolean addBinToPipe(GstElement *pipe);
    gboolean removeBinToPipe(GstElement *pipe);
    void setTimeStampDebug();
    void setAppsrc(GstElement *appsrc);
    void setMaxCnt(guint16 maxCnt);
    void startWorker();
    void stopWorker();
    gboolean isQueueEmpty();
    void setCompleteCallback(CaptureCompleteCallback callback, gpointer user_data);
    gboolean checkTimeout();

private :
    void processNextRequest();

public :
	gboolean m_flagDestroy;
    //GstElement *pipeline[2];
	CaptureElement be;
    gboolean add_cap_f = 0;
    gulong probe_id;
    GstPad *probe_pad;   // [instant-snapshot] owned ref to the probed valve sink pad (teardown-safe)
    GstPad *queue_src_pad;
    //CaptureData captureData;

private :
    GstPad *sinkPad;
    CaptureData captureData;
    std::atomic<guint> timeout_source_id;
};

#endif
