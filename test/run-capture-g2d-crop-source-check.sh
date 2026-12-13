#!/bin/bash
# 캡처의 채널 잘라내기를 G2D 에 맡기는 경로의 소스 계약 (#156).
#
# 왜 필요한가
#   두 채널 묶음에서 채널을 떼어 내는 일을 videocrop(CPU 복사) 대신 G2D 가 하게 했다.
#   이 경로는 세 가지가 어긋나면 조용히 틀어진다.
#     1) 설정으로 끌 수 있어야 하고, 끄면 예전 연결 그대로여야 한다.
#     2) videocrop 이 없으므로 출력 크기·형식·화소 비율을 capsfilter 가 고정해야 한다.
#     3) 원본 버퍼는 G2D 가 출력을 낸 직후에 놓아야 한다. 먼저 놓으면 풀이 버퍼를 버리고,
#        다음 프레임까지 쥐면 3개뿐인 풀을 붙잡는다.
#     4) 압축이 밀릴 때 G2D 출력 버퍼를 계속 쥐면 G2D 가 멈추고 녹화 입력까지 느려진다.
#        앞 표본이 처리 중이면 복사해서 넘겨야 한다.
#     5) 직접 압축(#158)은 이 연결을 그대로 쓰고, 켜졌을 때만 변환 앞 분기·RGB16 캡스·YUY2 압축이 붙는다.
#        판정은 capture_direct_yuv_enabled() 한 곳이고, libjpeg 없이 TurboJPEG 만 쓴다.
#
# 무엇을 검사하지 않나
#   이것은 소스 문자열 판정이다. 실제로 잘린 화면이 맞는지와 CPU 가 주는지는 보드 시험이 본다.
#
# 보드 불필요. 다른 소스 폴더를 검사하려면 SRC_DIR 로 준다(검사 자체의 변이 시험용).
set -euo pipefail

cd "${SRC_DIR:-$(dirname "$0")/..}"

python3 - <<'PY'
import re
from pathlib import Path


def fail(message):
    raise SystemExit(message)


def without_comments(source):
    return re.sub(r'//[^\n]*|/\*.*?\*/', '', source, flags=re.DOTALL)


def body_of(source, signature):
    """signature 로 시작하는 함수의 본문(중괄호 짝 기준)을 돌려준다."""
    start = source.find(signature)
    if start < 0:
        fail(f'missing source contract: {signature}')
    brace = source.find('{', start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
            if depth == 0:
                return source[brace:pos + 1]
    fail(f'unbalanced braces after: {signature}')


def squash(text):
    return re.sub(r'\s+', '', text)


parser_h = without_comments(Path('parser.h').read_text())
parser = without_comments(Path('parser.cpp').read_text())
capture = without_comments(Path('captureBin.cpp').read_text())
helper = without_comments(Path('g2dCrop.cpp').read_text())

# 1) 설정: 기본 켬, 없는 키는 조용히 기본값(예전 설정 파일에는 이 키가 없다).
if not re.search(r'#define\s+DEFAULT_CAPTURE_G2D_CROP\s+1\b', parser_h):
    fail('DEFAULT_CAPTURE_G2D_CROP must be 1 (default on)')
if 'arg.cap.g2d_crop=DEFAULT_CAPTURE_G2D_CROP;' not in squash(parser):
    fail('parser must initialise cap.g2d_crop from DEFAULT_CAPTURE_G2D_CROP')
if 'json_object_get_bool_optional(sobj,"g2d_crop",&arg.cap.g2d_crop);' not in squash(parser):
    fail('capture.g2d_crop must be read with the optional bool accessor (a missing key is not an error)')
if 'json_get_bool(sobj,"g2d_crop"' in squash(parser):
    fail('capture.g2d_crop must not use json_get_bool: it logs CRIT when the key is missing')

# 2) 캡처 연결: 켜졌을 때만 새 경로, 꺼지면 예전 경로가 그대로 남는다.
init = squash(body_of(capture, 'CaptureBin::init('))
if ('constgbooleang2d_crop=crop_en&&cmdArg.cap.g2d_crop&&'
        '(captureData.enc_type==CAP_ENC_TURBO||captureData.enc_type==CAP_ENC_JPEG);') not in init:
    fail('g2d_crop must require crop_en, the config key, and the turbo or JPEG encoder')

new_links = {
    'jpeg': 'if(g2d_crop)ret=gst_element_link_many(be.appsrc,be.imx_convert,be.capsfilter,be.enc,be.queue2,be.appsink,NULL);',
    'turbo': 'if(g2d_crop)ret=gst_element_link_many(be.appsrc,be.imx_convert,be.capsfilter,be.queue2,be.appsink,NULL);',
}
if init.count(new_links['jpeg']) != 1:
    fail('JPEG: the g2d_crop link must go appsrc -> imx_convert -> capsfilter -> enc (no videocrop)')
if init.count(new_links['turbo']) != 1:
    fail('TURBO: the g2d_crop link must go appsrc -> imx_convert -> capsfilter (no videocrop), and only there')
old_links = [
    'elseif(crop_en)ret=gst_element_link_many(be.appsrc,be.crop,be.imx_convert,be.capsfilter,be.enc,be.queue2,be.appsink,NULL);',
    'elseif(crop_en)ret=gst_element_link_many(be.appsrc,be.crop,be.imx_convert,be.capsfilter,be.queue2,be.appsink,NULL);',
]
if init.count(old_links[0]) != 1 or init.count(old_links[1]) != 1:
    fail('the videocrop links must stay as the fallback when g2d_crop is off')
# RAW 는 버퍼를 통째로 파일에 쓰므로(G2D 출력은 높이 정렬 여백이 붙는다) 예전 연결만 있어야 한다.
if ('if(crop_en)ret=gst_element_link_many(be.appsrc,be.crop,be.imx_convert,be.capsfilter,be.queue2,be.appsink,NULL);'
        'elseret=gst_element_link_many(be.appsrc,be.queue2,be.appsink,NULL);') not in init:
    fail('RAW must keep the videocrop link')
# PNG 는 소프트웨어 변환이라 예전 연결만 있어야 한다.
if 'if(crop_en)ret=gst_element_link_many(be.appsrc,be.crop,be.imx_convert,be.capsfilter,be.enc,be.queue2,be.appsink,NULL);' not in init:
    fail('PNG must keep the videocrop link')

# 출력 형식·화소 비율 고정: 세 인코더 경로 모두.
pin = squash(body_of(capture, 'static void capture_g2d_crop_pin_caps('))
if '"format",G_TYPE_STRING,"RGBx"' not in pin or '"pixel-aspect-ratio",GST_TYPE_FRACTION,1,1' not in pin:
    fail('capture_g2d_crop_pin_caps must pin format RGBx and pixel-aspect-ratio 1/1')
if init.count('if(g2d_crop)capture_g2d_crop_pin_caps(caps);') != 2:
    fail('JPEG and TURBO must each pin the capsfilter caps when g2d_crop is on (and nothing else)')

# 잘라낼 영역은 videocrop 설정과 같은 절반이어야 한다(짝수 채널 = 오른쪽).
if ('g2d_crop_install(be.imx_convert,(captureData.ch%2==0)?(guint)cmdArg.width:0,'
        '(guint)cmdArg.width,(guint)cmdArg.height,CAP_LOG_KEY,captureData.ch)') not in init:
    fail('g2d_crop_install must use x = width for even channels, 0 for odd channels')
if ('if(captureData.ch%2==0)g_object_set(be.crop,"top",0,"bottom",0,"left",cmdArg.width,"right",0,NULL);'
        'elseg_object_set(be.crop,"top",0,"bottom",0,"left",0,"right",cmdArg.width,NULL);') not in init:
    fail('videocrop halves changed: keep g2d_crop_install in step with them')

# 3) 원본 버퍼를 놓는 순서.
sink = squash(body_of(helper, 'static GstPadProbeReturn g2d_crop_sink_probe('))
src = squash(body_of(helper, 'static GstPadProbeReturn g2d_crop_src_probe('))
if 'if(!(GST_PAD_PROBE_INFO_TYPE(info)&GST_PAD_PROBE_TYPE_BUFFER))' not in sink:
    fail('sink probe must not treat events as buffers')
if 'gc->held=buf;' not in sink:
    fail('sink probe must keep the original buffer in held')
if 'gst_buffer_unref(buf)' in sink:
    fail('sink probe must not release the original: the pool would discard it every frame')
if 'cm->x=gc->x;' not in sink or 'cm->width=gc->w;' not in sink or 'cm->height=gc->h;' not in sink:
    fail('sink probe must attach the crop region')
if 'if(!cm){gst_buffer_unref(cb);returnGST_PAD_PROBE_OK;}' not in sink:
    fail('sink probe must pass the original through when the crop meta cannot be attached')
if 'GST_PAD_PROBE_INFO_DATA(info)=cb;' not in sink:
    fail('sink probe must hand the wrapped buffer downstream')
if 'gc->held=NULL;' not in src or 'gst_buffer_unref(orig);' not in src:
    fail('src probe must release the original once G2D has produced its output')
if 'g2d_crop_check_first(' not in src:
    fail('src probe must run the first-frame crop check')
drop = squash(body_of(helper, 'static void g2d_crop_unref('))
if 'g2d_crop_drop_held(gc);' not in drop:
    fail('probe teardown must release a held buffer')
check = body_of(helper, 'static void g2d_crop_check_first(')
if 'LOG_ERR' not in check or 'g2d crop check FAILED' not in check:
    fail('first-frame check must log an error when the output is not the cropped channel')

# 4) 압축이 밀릴 때: 앞 표본을 작업이 쥐고 있으면 복사해서 넘기고 G2D 버퍼를 바로 놓는다.
#    G2D 출력 풀이 바닥나면 묶음 버퍼가 캡처 쪽에 쌓여 녹화 입력이 캡처 속도로 떨어진다(보드에서 확인).
detach = squash(body_of(capture, 'static GstSample *capture_g2d_detach_if_busy('))
if 'if(g_atomic_int_compare_and_exchange(&info->g2d_zc_busy,0,1)){*zero_copy=TRUE;returnsample;}' not in detach:
    fail('detach must pass a sample through without a copy only when no zero-copy sample is held')
if 'gst_buffer_copy_deep(src)' not in detach or 'gst_sample_unref(sample);returndetached;' not in detach:
    fail('detach must deep-copy and release the pooled sample when one is already held')
if 'qdata' in detach or 'weak_ref' in detach:
    fail('appsink reuses one sample object: do not track the hold with a destroy notify on the sample')
release = squash(body_of(capture, 'static void capture_task_release_sample('))
if 'gst_sample_unref(task->sample);' not in release or 'g_atomic_int_set(&task->info->g2d_zc_busy,0);' not in release:
    fail('capture_task_release_sample must drop the sample and clear the held mark')
all_code = squash(capture)
if all_code.count('gst_sample_unref(task->sample)') != 1:
    fail('every task discard must go through capture_task_release_sample (found a direct unref of task->sample)')
if all_code.count('capture_task_release_sample(task);') != 3:
    fail('expected the three task discard sites (timed-out task, finished task, queue flush) to use the helper')
to_file = squash(body_of(capture, 'static GstFlowReturn on_new_sample_to_file('))
lock_at = to_file.find('std::lock_guard<std::mutex>lock(*info->queue_mutex);')
call_at = to_file.find('sample=capture_g2d_detach_if_busy(info,sample,&g2d_zero_copy);')
if call_at < 0 or lock_at < 0 or call_at > lock_at:
    fail('the copy decision must run before queue_mutex is taken (an 8 MB copy under the lock stalls requests)')
if 'if(info->g2d_out){GstSample*pulled=sample;' not in to_file:
    fail('the copy rule must apply only when G2D pool buffers reach this appsink')
if 'task->g2d_zero_copy=g2d_zero_copy;' not in to_file:
    fail('the task must record that it holds the zero-copy sample')
if 'gst_sample_unref(sample);if(g2d_zero_copy)g_atomic_int_set(&info->g2d_zc_busy,0);' not in to_file:
    fail('a sample dropped without a task must clear the held mark')
if 'captureData.g2d_out=(g2d_crop&&captureData.enc_type==CAP_ENC_TURBO);' not in init:
    fail('g2d_out must be set only for the turbo G2D crop link (JPEG hands encoder output to the appsink)')
if 'captureData.g2d_out=FALSE;g_atomic_int_set(&captureData.g2d_zc_busy,0);g_atomic_int_set(&captureData.g2d_behind_reported,0);' not in init:
    fail('init must reset g2d_out, the held mark and the last reported state')
# 로그: 요청마다의 숫자는 DEBUG, NOTICE 는 상태가 바뀔 때만 (AGENTS.md 의 로그 규칙).
report = squash(body_of(capture, 'static void capture_g2d_report_request('))
if report.count('__LOG(LOG_DEBUG,') != 1 or 'g2dcropsamples:zero-copy%d,copied%d' not in report:
    fail('the per-request sample counts must be logged at DEBUG')
gate = 'if(!g_atomic_int_compare_and_exchange(&info->g2d_behind_reported,behind?0:1,behind)){return;}'
if gate not in report:
    fail('the notice lines must be emitted only when the reported state changes')
if report.count('__LOG(LOG_NOTICE,') != 2 or report.find('__LOG(LOG_NOTICE,') < report.find(gate):
    fail('the two notice lines (fell behind, keeps up again) must come after the change-only gate')
if 'LOG_INFO' in report or 'LOG_WARNING' in report:
    fail('use DEBUG for counts and NOTICE for the two transitions only')
if all_code.count('capture_g2d_report_request(') != 3:
    fail('expected the report helper to be defined once and called from the DONE and TIMEOUT paths')
if all_code.count('g2dcropsamples:') != 1:
    fail('the per-request counts line must exist only inside capture_g2d_report_request')

# 5) #158 직접 압축.
video = without_comments(Path('videoBin.cpp').read_text())
parser_s = squash(parser)
if not re.search(r'#define\s+DEFAULT_CAPTURE_DIRECT_YUV\s+0\b', parser_h):
    fail('DEFAULT_CAPTURE_DIRECT_YUV must be 0 (default off)')
if ('arg.cap.direct_yuv=DEFAULT_CAPTURE_DIRECT_YUV;' not in parser_s
        or 'json_object_get_bool_optional(sobj,"direct_yuv",&arg.cap.direct_yuv);' not in parser_s):
    fail('capture.direct_yuv must default from DEFAULT_CAPTURE_DIRECT_YUV and use the optional bool accessor')
if ('{"capdirectyuv",0,0,G_OPTION_ARG_INT,&arg.cap.direct_yuv,' not in parser_s
        or 'arg.cap.direct_yuv=arg.cap.direct_yuv?TRUE:FALSE;' not in parser_s):
    fail('--capdirectyuv must exist and check_arg() must normalise it to 0/1')

# 판정은 한 곳이다. 조건: 키, 캡처 켬, 묶음의 두 채널, turbo(캡처 묶음과 같은 비교), capture.g2d_crop, 즉시 캡처 끔.
decide = squash(body_of(helper, 'gboolean capture_direct_yuv_enabled('))
turbo_test = ('g_strcmp0(cmdArg.cap.encoder,"turbo")==0||g_strcmp0(cmdArg.cap.encoder,"turbojpeg")==0||'
              'g_strcmp0(cmdArg.cap.encoder,"turbojpg")==0')
for needle, what in (
        ('if(!cmdArg.cap.direct_yuv)returnFALSE;', 'the config key'),
        ('if(!cmdArg.stream_en[STREAM_CAP])why=', 'capture on'),
        ('if(pair>=G_N_ELEMENTS(cmdArg.crop_en)||!cmdArg.crop_en[pair])why=', 'both channels of the pair'),
        ('if(!(' + turbo_test + '))why=', 'the turbo encoder'),
        ('if(!cmdArg.cap.g2d_crop)why=', 'capture.g2d_crop on'),
        ('if(cmdArg.cap.instant==CAP_INSTANT_REF||cmdArg.cap.instant==CAP_INSTANT_COPY)why=', 'instant capture off'),
        ('returnwhy==NULL;', 'every condition (TRUE only when none failed)')):
    if needle not in decide:
        fail(f'capture_direct_yuv_enabled must require {what}')
if ('elseif(' + turbo_test + '){captureData.enc_type=CAP_ENC_TURBO;') not in init:
    fail('capture_direct_yuv_enabled must use the same turbo test CaptureBin::init uses for CAP_ENC_TURBO')
if 'constgbooleandirect_yuv=capture_direct_yuv_enabled(ch/2,&direct_yuv_off);captureData.direct_yuv=direct_yuv;' not in init:
    fail('CaptureBin::init must take the decision from capture_direct_yuv_enabled(ch/2, ...)')
for name, text in (('captureBin.cpp', capture), ('videoBin.cpp', video)):
    if 'cmdArg.cap.direct_yuv' in text:
        fail(f'{name} must ask capture_direct_yuv_enabled() instead of reading cmdArg.cap.direct_yuv')

# 캡처 묶음: 4:4:4 요청은 4:2:2 로, RGB16 은 켜졌을 때의 두 곳(출력 capsfilter, appsrc 캡스)에만.
if 'if(direct_yuv&&captureData.subsamp==TJSAMP_444){captureData.subsamp=TJSAMP_422;' not in init:
    fail('with direct_yuv a 444 request must be stored as 4:2:2')
turbo_case = re.search(r'caseCAP_ENC_TURBO:(.*?)break;', init)
if not turbo_case or ('if(g2d_crop)capture_g2d_crop_pin_caps(caps);'
                      'if(direct_yuv)gst_caps_set_simple(caps,"format",G_TYPE_STRING,"RGB16",NULL);'
                      'g_object_set(be.capsfilter,"caps",caps,NULL);') not in turbo_case.group(1):
    fail('TURBO capsfilter must switch to RGB16 only when direct_yuv is on, after the RGBx pin')
# #168: 세 번째는 G2D 복사 묶음의 스트림 형식 확인(capture_sync_src_caps 의 g2d_copy 분기)이다.
if (all_code.count('"RGB16"') != 3
        or 'if(g_strcmp0(real_format,"RGB16")!=0)' not in all_code):
    fail('RGB16 must appear only in the direct_yuv capsfilter, the direct_yuv appsrc caps and the g2d_copy stream-format check')
comp = squash(body_of(capture, 'unsigned char *compress_frame_to_jpeg('))
if not comp.startswith('{if(info->direct_yuv)returncompress_yuy2_to_jpeg(sample,jpeg_size,info);'):
    fail('compress_frame_to_jpeg must hand only direct_yuv samples to the YUY2 compressor, before the RGBx path')
# 로그: 키가 켜져 있으면 채널마다 init 에서 NOTICE 한 줄(켬 / 444 를 4:2:2 로 / 무시와 이유). 압축은 오류만.
for needle, what in (
        ('captureData.subsamp=TJSAMP_422;__LOG(LOG_NOTICE,', 'the 444 notice'),
        ('}elseif(direct_yuv){__LOG(LOG_NOTICE,', 'the ON notice'),
        ('}elseif(direct_yuv_off){__LOG(LOG_NOTICE,', 'the ignored-with-reason notice')):
    if needle not in init:
        fail(f'CaptureBin::init must log {what} once per channel')
if re.search(r'LOG_(NOTICE|INFO|WARNING|DEBUG)', body_of(capture, 'static unsigned char *compress_yuy2_to_jpeg(')):
    fail('the per-frame YUY2 compressor must log errors only')

# 영상 묶음: 변환 앞 분기(teeRaw)는 판정이 참인 묶음에만 있고, 캡처 패드만 거기서 받는다.
build = squash(body_of(video, 'gboolean VideoBin::build('))
if ('constgbooleandirect_yuv=capture_direct_yuv_enabled(csiNum,NULL);'
        'be.teeRaw=direct_yuv?gst_element_factory_make("tee","teeRaw"):NULL;') not in build:
    fail('teeRaw must be created only when capture_direct_yuv_enabled() is true for the pair')
if squash(video).count('"teeRaw"') != 1:
    fail('teeRaw must have exactly one creation site')
# #168: G2D 복사 묶음의 고정·표기 요소(copyPin, copySet)는 teeRaw 뒤, 변환 앞에 들어간다.
if ('if(direct_yuv&&g2d_copy)ret=gst_element_link_many(be.src,be.watchdog,be.teeRaw,be.copyPin,be.copySet,be.convert,be.capsfilter,be.teeCrop,NULL);'
        'elseif(direct_yuv)ret=gst_element_link_many(be.src,be.watchdog,be.teeRaw,be.convert,be.capsfilter,be.teeCrop,NULL);'
        'elseif(g2d_copy)ret=gst_element_link_many(be.src,be.watchdog,be.copyPin,be.copySet,be.convert,be.capsfilter,be.teeCrop,NULL);'
        'elseret=gst_element_link_many(be.src,be.watchdog,be.convert,be.capsfilter,be.teeCrop,NULL);') not in build:
    fail('the dual-wide main link must put teeRaw before the converter only for direct_yuv and keep the old link otherwise')
cap_pad = squash(body_of(video, 'gboolean VideoBin::addBinCaptureSrcPad('))
if ('GstElement*capture_tee=capture_direct_yuv_enabled(ch/2,NULL)?be.teeRaw:be.teeCrop;' not in cap_pad
        or 'gst_element_get_request_pad(capture_tee,"src_%u")' not in cap_pad):
    fail('the capture pad must come from teeRaw only for direct_yuv pairs')
if (squash(video).count('gst_element_get_request_pad(be.teeCrop,"src_%u")') != 2
        or 'gst_element_get_request_pad(be.teeRaw' in squash(video)):
    fail('recording and RTSP pads must stay on teeCrop (after the converter)')

# libjpeg 없이 TurboJPEG 만 쓴다.
for path in sorted(Path('.').glob('*.cpp')) + sorted(Path('.').glob('*.h')):
    if re.search(r'#\s*include\s*[<"]jpeglib\.h[>"]', path.read_text(errors='replace')):
        fail(f'{path}: must not use the libjpeg API (#158 compresses with tjCompressFromYUVPlanes)')
for name in ('Makefile', 'make-for-imx8'):
    if re.search(r'-ljpeg\b', Path(name).read_text()):
        fail(f'{name}: must not link -ljpeg (#158 uses TurboJPEG only)')

print('capture g2d crop source contract: OK')
PY
