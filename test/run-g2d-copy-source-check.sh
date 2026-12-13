#!/bin/bash
# G2D 묶음 단계가 카메라 YUY2 를 RGBx 로 바꾸지 않고 RGB16 표기로 복사만 하는 경로의 소스 계약 (#168).
#
# 왜 필요한가
#   두 채널 묶음(3840x1080 YUY2)을 G2D 가 RGBx 로 바꾸는 단계가 4채널 FHD 30fps 초과의 한계였다.
#   같은 2바이트 화소인 RGB16 이라고 알려 G2D 가 색 변환 없이 복사만 하게 하고, 채널을 잘라낸 뒤
#   인코더 앞에서 YUY2 로 되돌린다. 이 경로는 아래가 어긋나면 조용히 틀어진다.
#     1) 설정 키(VHL_CAM.g2d_copy, 기본 켬)로 끌 수 있어야 하고, 끄면 예전 연결 그대로여야 한다.
#     2) 판정은 한 곳(g2d_copy_enabled)에 있고 영상·인코더·캡처 묶음이 같은 판정을 써야 한다.
#        인코더 묶음이 G2D 로 잘라내지 않거나(g2d_crop 끔, 글자 덧씌우기, dual_enc, 한 채널),
#        캡처 변환 출력이 RGBx 로 고정되지 않거나 시험하지 않은 연결(raw·png, capture.g2d_crop 끔)은 예전처럼 RGBx 로 바꾼다.
#     3) capssetter 는 위쪽 질의에 조건을 넘기지 않으므로 앞에 카메라 출력(YUY2·크기·fps)을 고정하는
#        capsfilter 가 있어야 협상된다. 실행 중 fps 변경은 그 고정 캡스의 fps 도 바꾸고, 묶음 캡스의
#        형식(RGB16)을 잃으면 안 된다.
#     4) 인코더 앞에서 YUY2 로 되돌린다. 캡처는 appsrc 캡스를 YUY2 로 되돌려 캡처 G2D 가 RGBx 로 바꾸게 한다.
#        RGB16 으로 알리는 동안에도 색 정보(colorimetry)는 스트림 것을 그대로 둔다.
#     5) 직접 압축(teeRaw)은 변환 앞의 카메라 캡스를 그대로 받아야 하므로 새 요소는 teeRaw 뒤에 들어간다.
#
# 무엇을 검사하지 않나
#   소스 문자열 판정이다. 협상이 실제로 되는지, 녹화·스트리밍·캡처의 색이 예전과 같은지, fps·CPU 는 보드 시험이 본다.
#   설정 키의 읽기·정리 동작은 test/test_parser_config.cpp 가 본다.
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


def need(haystack, needle, message):
    if needle not in haystack:
        fail(message)


def in_order(haystack, needles, message):
    pos = -1
    for needle in needles:
        nxt = haystack.find(needle, pos + 1)
        if nxt < 0:
            fail(message)
        pos = nxt


parser_h = squash(without_comments(Path('parser.h').read_text()))
parser = squash(without_comments(Path('parser.cpp').read_text()))
util_h = squash(without_comments(Path('util.h').read_text()))
helper_h = squash(without_comments(Path('g2dCrop.h').read_text()))
helper = without_comments(Path('g2dCrop.cpp').read_text())
video = without_comments(Path('videoBin.cpp').read_text())
video_h = squash(without_comments(Path('videoBin.h').read_text()))
encoder = without_comments(Path('encoderBin.cpp').read_text())
capture = without_comments(Path('captureBin.cpp').read_text())
capture_h = squash(without_comments(Path('captureBin.h').read_text()))

# 1) 설정 키: 기본 켬, 설정 파일·명령줄로 받고 0/1 로 정리하며, 시작 로그에 남긴다.
need(parser_h, '#defineDEFAULT_G2D_COPY1', 'parser.h must define DEFAULT_G2D_COPY 1 (default on)')
need(util_h, 'gbooleang2d_copy;', 'util.h cmdArg must carry gboolean g2d_copy')
need(parser, 'arg.g2d_copy=DEFAULT_G2D_COPY;', 'init_arg must start g2d_copy from DEFAULT_G2D_COPY')
need(parser, 'json_object_get_bool_optional(hobj,"g2d_copy",&arg.g2d_copy);',
     'VHL_CAM.g2d_copy must be read as an optional boolean (a missing key keeps the default)')
need(parser, '{"g2dcopy",0,0,G_OPTION_ARG_INT,&arg.g2d_copy,', 'the --g2dcopy command-line option must set arg.g2d_copy')
need(parser, 'arg.g2d_copy=arg.g2d_copy?TRUE:FALSE;', 'check_arg must normalise g2d_copy to 0/1')
need(parser, 'g2dCopy:%d"', 'the startup NOTICE must print g2dCopy')
need(parser, 'arg.g2d_crop,arg.g2d_copy);', 'the startup NOTICE must pass arg.g2d_copy for g2dCopy')

# 2) 판정 한 곳: 키 → 인코더 G2D 잘라내기 → (변환 뒤에서 받는) 캡처가 RGBx 로 되돌릴 수 있는 구성.
need(helper_h, 'gbooleang2d_copy_enabled(guintpair,constgchar**reason);', 'g2dCrop.h must declare g2d_copy_enabled()')
dec = squash(body_of(helper, 'gboolean g2d_copy_enabled(guint pair, const gchar **reason)'))
in_order(dec, ('if(reason)*reason=NULL;', 'if(!cmdArg.g2d_copy)returnFALSE;',
               'if(!g2d_crop_encoder_enabled(pair))why=',
               'elseif(cmdArg.stream_en[STREAM_CAP]&&!capture_direct_yuv_enabled(pair,NULL)){',
               'if(!cmdArg.cap.g2d_crop)why=',
               'elseif(g_strcmp0(cmdArg.cap.encoder,"raw")==0||g_strcmp0(cmdArg.cap.encoder,"png")==0)why=',
               'if(reason)*reason=why;returnwhy==NULL;'),
         'g2d_copy_enabled must check the key first (no reason), then the encoder G2D crop, then the capture '
         'configuration (capture.g2d_crop, raw/png) only when capture takes frames after the converter')
calls = sum(squash(src).count('g2d_copy_enabled(') for src in (video, encoder, capture))
if calls != 3:
    fail(f'videoBin, encoderBin and captureBin must each ask g2d_copy_enabled() exactly once (found {calls})')

# 3) 영상 묶음: 판정이 참인 묶음에만 고정 capsfilter 와 표기 capssetter 를 만들고, teeRaw 뒤·변환 앞에 둔다.
build = squash(body_of(video, 'gboolean VideoBin::build('))
need(video_h, 'GstElement*copyPin;', 'VideoElement must keep copyPin (setFps updates its fps)')
need(video_h, 'GstElement*copySet;', 'VideoElement must keep copySet')
in_order(build, ('constgchar*g2d_copy_off=NULL;',
                 'constgbooleang2d_copy=g2d_copy_enabled(csiNum,&g2d_copy_off);',
                 'be.copyPin=NULL;be.copySet=NULL;',
                 'if(g2d_copy){be.copyPin=gst_element_factory_make("capsfilter","copyPin");'
                 'be.copySet=gst_element_factory_make("capssetter","copySet");'),
         'copyPin/copySet must be reset to NULL and created only when g2d_copy_enabled() is true for the pair')
ctor_v = squash(body_of(video, 'VideoBin::VideoBin()'))
need(ctor_v, 'be.copyPin=NULL;be.copySet=NULL;',
     'the VideoBin constructor must clear copyPin/copySet (setFps reads them even if build() returned early)')
for name in ('"copyPin"', '"copySet"'):
    if squash(video).count(name) != 1:
        fail(f'{name} must have exactly one creation site')
need(build, '}elseif(g2d_copy_off&&crop_en){__LOG(LOG_NOTICE,',
     'an ignored g2d_copy must log a NOTICE with the reason for a dual-wide pair')
in_order(build, ('if(g2d_copy){GstCaps*pin=gst_caps_copy(caps);',
                 'gst_structure_remove_field(gst_caps_get_structure(pin,0),"pixel-aspect-ratio");',
                 'gst_caps_set_simple(pin,"format",G_TYPE_STRING,"YUY2",NULL);',
                 'g_object_set(be.copyPin,"caps",pin,NULL);',
                 'GstCaps*label=gst_caps_from_string("video/x-raw,format=RGB16");',
                 'g_object_set(be.copySet,"caps",label,"join",TRUE,"replace",FALSE,NULL);',
                 'gst_caps_set_simple(caps,"format",G_TYPE_STRING,"RGB16",NULL);',
                 '__LOG(LOG_NOTICE,'),
         'the pin must copy the bundle caps (size, fps) as YUY2 without pixel-aspect-ratio, the setter must relabel '
         'as RGB16 by merging (join TRUE, replace FALSE), and only then the bundle caps become RGB16')
need(build, 'elseif(g2d_copy)ret=gst_element_link_many(be.src,be.watchdog,be.copyPin,be.copySet,be.convert,'
            'be.capsfilter,be.teeCrop,NULL);',
     'without direct_yuv the copy elements must sit between the watchdog and the converter')
need(build, 'if(direct_yuv&&g2d_copy)ret=gst_element_link_many(be.src,be.watchdog,be.teeRaw,be.copyPin,'
            'be.copySet,be.convert,be.capsfilter,be.teeCrop,NULL);',
     'with direct_yuv the copy elements must sit after teeRaw (direct capture keeps the camera YUY2 caps)')
if 'be.copySet,be.teeRaw' in build or 'be.copyPin,be.teeRaw' in build:
    fail('teeRaw must stay before the copy elements')

# 4) 실행 중 fps 변경: 묶음 캡스의 형식을 지키고, 앞쪽 고정 캡스의 fps 도 READY 에서 바꾼다.
fps = squash(body_of(video, 'void VideoBin::setFps('))
need(fps, 'gchar*format=g_strdup(gst_structure_get_string(s,"format"));',
     'setFps must keep the format the bundle caps carry (RGB16 for a copy pair)')
need(fps, 'if(format)gst_caps_set_simple(new_caps,"format",G_TYPE_STRING,format,NULL);g_free(format);',
     'setFps must put the kept format into the new caps and free it')
early = fps.find('fpsunchanged",_FILE_,__LINE__,videoData.csi,width,height);')
if early < 0 or not fps[early:].split('return;', 1)[0].endswith('g_free(format);'):
    fail('setFps must free the kept format on the invalid-caps early return')
in_order(fps, ('if(be.copyPin){', 'g_object_get(be.copyPin,"caps",&old_pin,NULL);',
               'new_pin=gst_caps_copy(old_pin);',
               'gst_caps_set_simple(new_pin,"framerate",GST_TYPE_FRACTION,(gint)fps,1,NULL);',
               'GST_STATE_READY',
               'g_object_set(be.capsfilter,"caps",new_caps,NULL);',
               'if(new_pin){g_object_set(be.copyPin,"caps",new_pin,NULL);gst_caps_unref(new_pin);}',
               'gst_element_sync_state_with_parent(be.bin)'),
         'setFps must copy the pin caps with the new fps and apply them together with the bundle caps while READY')
if fps.count('if(new_pin)gst_caps_unref(new_pin);') != 2:
    fail('setFps must release the new pin caps on both READY failure paths')

# 5) 인코더 묶음: 같은 판정으로 잘라낸 채널을 RGB16 으로 고정하고 인코더 앞에서 YUY2 로 되돌린다.
init = squash(body_of(encoder, 'gboolean EncoderBin::init('))
need(init, 'constgbooleang2d_copy=g2d_crop&&g2d_copy_enabled(ch/2,NULL);',
     'the encoder bin must use the same decision, only on top of g2d_crop')
copy_branch = 'elseif(g2d_crop&&g2d_copy){'
crop_branch = 'elseif(g2d_crop){'
if init.find(copy_branch) < 0 or init.find(crop_branch) < 0 or init.find(copy_branch) > init.find(crop_branch):
    fail('the g2d_copy encoder link must be tested before the plain g2d_crop link')
branch = init[init.find(copy_branch):init.find(crop_branch)]
in_order(branch, ('GstElement*copyBack=gst_element_factory_make("capssetter","copyBack");',
                  'GstCaps*back=gst_caps_from_string("video/x-raw,format=YUY2,colorimetry=bt601");',
                  'g_object_set(copyBack,"caps",back,"join",TRUE,"replace",FALSE,NULL);',
                  'if(cmdArg.videorate_en)ret=gst_element_link_many(re.queue,re.convert,re.rate,re.capsfilter,'
                  'copyBack,re.enc,re.tee,NULL);',
                  'elseret=gst_element_link_many(re.queue,re.convert,re.capsfilter,copyBack,re.enc,re.tee,NULL);'),
         'the g2d_copy encoder link must relabel YUY2 with narrow-range bt601 colorimetry (merge) between the capsfilter '
         'and the encoder, with and without videorate; without bt601 the encoder tags the stream full range')
need(init, 'if(g2d_copy)gst_caps_set_simple(caps,"format",G_TYPE_STRING,"RGB16",NULL);',
     'the encoder capsfilter must keep the RGB16 label so G2D does not convert colours')

# 6) 캡처 묶음: 변환 뒤에서 받는 G2D 복사 묶음은 appsrc 캡스를 스트림 캡스에서 YUY2 로 되돌려 정한다.
need(capture_h, 'gbooleang2d_copy;', 'CaptureData must carry g2d_copy')
ctor = squash(body_of(capture, 'CaptureBin::CaptureBin('))
need(ctor, 'captureData.g2d_copy=FALSE;', 'the CaptureBin constructor must start g2d_copy FALSE')
cinit = squash(body_of(capture, 'gboolean CaptureBin::init('))
need(cinit, 'captureData.g2d_copy=crop_en&&!direct_yuv&&g2d_copy_enabled(ch/2,NULL);',
     'capture must use the same decision, only for a dual-wide pair that is not direct_yuv')
if cinit.find('captureData.g2d_copy=') > cinit.find('elseif(captureData.g2d_copy){'):
    fail('captureData.g2d_copy must be decided before the appsrc caps branches')
sync = squash(body_of(capture, 'static void capture_sync_src_caps(CaptureData *cd, GstCaps *real)'))
need(sync, '(cd->crop_en&&!cd->direct_yuv&&!cd->g2d_copy)', 'capture_sync_src_caps must handle g2d_copy pairs')
m = re.search(r'}elseif\(cd->g2d_copy\)\{(?P<body>[^{}]*)\}gst_app_src_set_caps', sync)
if not m:
    fail('capture_sync_src_caps must have a g2d_copy branch right before gst_app_src_set_caps')
copy = m.group('body')
in_order(copy, ('constgchar*real_format=gst_structure_get_string(gst_caps_get_structure(caps,0),"format");',
                'if(g_strcmp0(real_format,"RGB16")!=0)__LOG(LOG_ERR,',
                'gst_caps_set_simple(caps,"format",G_TYPE_STRING,"YUY2",NULL);'),
         'the g2d_copy branch must check the stream is labelled RGB16 and relabel the appsrc caps as YUY2')
if 'colorimetry' in copy:
    fail('the g2d_copy branch must keep the stream colorimetry (relabelling back to YUY2 restores the camera YUV colorimetry)')
probe = squash(body_of(capture, 'static GstPadProbeReturn capture_latest_probe('))
need(probe, 'if(buf&&cd&&(!cd->crop_en||cd->g2d_copy)&&!g_atomic_int_get(&cd->src_caps_set)){',
     'the instant-capture probe must set the appsrc caps for g2d_copy pairs too')

print('g2d copy source contract: OK')
PY
