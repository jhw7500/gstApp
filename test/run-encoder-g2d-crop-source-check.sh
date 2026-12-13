#!/bin/bash
# 녹화·스트리밍 인코더 묶음의 채널 잘라내기를 G2D 에 맡기는 경로의 소스 계약 (#157).
#
# 왜 필요한가
#   인코더 묶음은 두 채널 묶음에서 채널을 videocrop(CPU 복사)으로 떼어 냈다. 이것을 G2D 가 하게 했다.
#   이 경로는 네 가지가 어긋나면 조용히 틀어진다.
#     1) 설정으로 끌 수 있어야 하고, 끄면 예전 연결 그대로여야 한다.
#     2) 글자 덧씌우기와 인코더 분리 구성(dual_enc)은 예전 연결을 유지한다.
#     3) videocrop 이 없으므로 출력 크기와 화소 비율을 인코더 앞 capsfilter 가 고정하고,
#        묶음 쪽 캡스도 화소 비율을 1:1 로 고정해야 한다(안 하면 1/2147483647 로 협상된다).
#     4) 인코더 묶음의 연결과 묶음 쪽 캡스가 같은 판정을 써야 한다.
#     5) 실행 중 fps 변경(set fps rec, set fps main)이 인코더 앞 capsfilter 의 캡스를 새로 만들면
#        3)의 고정이 사라진다. 지금 캡스를 복사해 framerate 만 바꿔야 한다.
#     6) 실행 중 회전(set rotate rec)은 videocrop 연결에서 화면을 바꾸지 않았다(변환 요소가 통과 모드).
#        G2D 가 잘라낼 때 그 속성을 쓰면 회전이 실제로 먹고 90/270도는 한 채널 크기에 눌려 담긴다.
#
# 무엇을 검사하지 않나
#   소스 문자열 판정이다. 잘린 화면이 맞는지, 프레임이 줄지 않는지, CPU 가 주는지는 보드 시험이 본다.
#   도우미(g2dCrop.cpp)의 버퍼 수명은 run-capture-g2d-crop-source-check.sh 가 본다.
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


parser_h = without_comments(Path('parser.h').read_text())
parser = squash(without_comments(Path('parser.cpp').read_text()))
encoder = without_comments(Path('encoderBin.cpp').read_text())
video = without_comments(Path('videoBin.cpp').read_text())
helper = without_comments(Path('g2dCrop.cpp').read_text())

# 1) 설정: 기본 켬, 없는 키는 조용히 기본값.
if not re.search(r'#define\s+DEFAULT_G2D_CROP\s+1\b', parser_h):
    fail('DEFAULT_G2D_CROP must be 1 (default on)')
if 'arg.g2d_crop=DEFAULT_G2D_CROP;' not in parser:
    fail('parser must initialise g2d_crop from DEFAULT_G2D_CROP')
if 'json_object_get_bool_optional(hobj,"g2d_crop",&arg.g2d_crop);' not in parser:
    fail('VHL_CAM.g2d_crop must be read with the optional bool accessor (a missing key is not an error)')
if 'json_get_bool(hobj,"g2d_crop"' in parser:
    fail('VHL_CAM.g2d_crop must not use json_get_bool: it logs CRIT when the key is missing')
if 'arg.g2d_crop=arg.g2d_crop?TRUE:FALSE;' not in parser:
    fail('check_arg must normalise the command-line integer to 0/1')

# 2) 판정은 한 곳에: 키, 두 채널 묶음, 글자 덧씌우기 없음, 인코더 분리 구성 아님.
enabled = squash(body_of(helper, 'gboolean g2d_crop_encoder_enabled('))
if 'returncmdArg.crop_en[pair]&&cmdArg.g2d_crop&&!cmdArg.overlay_en&&!cmdArg.dual_enc;' not in enabled:
    fail('g2d_crop_encoder_enabled must require the pair crop, the config key, no overlay and no dual_enc')
if 'if(pair>=G_N_ELEMENTS(cmdArg.crop_en))returnFALSE;' not in enabled:
    fail('g2d_crop_encoder_enabled must reject a pair index outside crop_en')

# 3) 인코더 묶음: 켜졌을 때만 새 연결, 예전 연결은 그대로 남는다.
init = squash(body_of(encoder, 'gboolean EncoderBin::init('))
if 'constgbooleang2d_crop=g2d_crop_encoder_enabled(ch/2);' not in init:
    fail('EncoderBin::init must take the decision from g2d_crop_encoder_enabled(ch/2)')
new_branch = ('elseif(g2d_crop){if(cmdArg.videorate_en)ret=gst_element_link_many(re.queue,re.convert,re.rate,re.capsfilter,re.enc,re.tee,NULL);'
              'elseret=gst_element_link_many(re.queue,re.convert,re.capsfilter,re.enc,re.tee,NULL);}')
old_branch = ('elseif(crop_en){if(cmdArg.videorate_en)ret=gst_element_link_many(re.queue,re.crop,re.convert,re.rate,re.capsfilter,re.enc,re.tee,NULL);'
              'elseret=gst_element_link_many(re.queue,re.crop,re.convert,re.capsfilter,re.enc,re.tee,NULL);}')
if new_branch not in init:
    fail('the g2d_crop link must go queue -> convert -> (rate) -> capsfilter -> enc (no videocrop)')
if old_branch not in init:
    fail('the videocrop link must stay as the fallback when g2d_crop is off')
if init.find(new_branch) > init.find(old_branch):
    fail('the g2d_crop branch must be tested before the videocrop branch')
overlay_branch = 'if(crop_en&&cmdArg.overlay_en){if(cmdArg.videorate_en)ret=gst_element_link_many(re.queue,re.crop,re.overlay,re.convert,re.rate,re.capsfilter,re.enc,re.tee,NULL);'
if overlay_branch not in init or init.find(overlay_branch) > init.find(new_branch):
    fail('the overlay link must keep videocrop and be tested first')

# 출력 크기와 화소 비율 고정, 잘라낼 절반.
# #168: 사이에는 G2D 복사 묶음의 RGB16 표기 고정 한 줄만 올 수 있다.
if ('if(g2d_crop)gst_caps_set_simple(caps,"width",G_TYPE_INT,(gint)cmdArg.width,"height",G_TYPE_INT,(gint)cmdArg.height,'
        '"pixel-aspect-ratio",GST_TYPE_FRACTION,1,1,NULL);'
        'if(g2d_copy)gst_caps_set_simple(caps,"format",G_TYPE_STRING,"RGB16",NULL);'
        'g_object_set(re.capsfilter,"caps",caps,NULL);') not in init:
    fail('the encoder capsfilter must pin one channel size and pixel-aspect-ratio 1/1 when g2d_crop is on')
if ('if(g2d_crop&&!g2d_crop_install(re.convert,(ch%2==0)?(guint)cmdArg.width:0,'
        '(guint)cmdArg.width,(guint)cmdArg.height,"GST",ch)){') not in init:
    fail('g2d_crop_install must use x = width for even channels, 0 for odd channels')
if ('if(ch%2==0)g_object_set(re.crop,"top",0,"bottom",0,"left",cmdArg.width,"right",0,NULL);'
        'elseg_object_set(re.crop,"top",0,"bottom",0,"left",0,"right",cmdArg.width,NULL);') not in init:
    fail('videocrop halves changed: keep g2d_crop_install in step with them')
if ('if(g2d_crop)install_channel_sync_trace(re.convert,"src",ch,"crop_out",FALSE);'
        'elseif(crop_en)install_channel_sync_trace(re.crop,"src",ch,"crop_out",FALSE);') not in init:
    fail('the crop_out trace point must follow the element that crops')

# 5) 실행 중 fps 변경: 캡스를 새로 만들지 않고, 지금 캡스에서 framerate 만 바꾼다.
set_fps = squash(body_of(encoder, 'void EncoderBin::setFps('))
if re.search(r'gst_caps_(new_[a-z_]+|from_string)\(', set_fps):
    fail('EncoderBin::setFps must not build new caps: that drops the size and pixel-aspect-ratio pin of the g2d_crop link')
if ('g_object_get(re.capsfilter,"caps",&cur,NULL);' not in set_fps
        or 'caps=gst_caps_copy(cur);' not in set_fps
        or ('gst_caps_set_simple(caps,"framerate",GST_TYPE_FRACTION,data,1,NULL);'
            'g_object_set(re.capsfilter,"caps",caps,NULL);') not in set_fps):
    fail('EncoderBin::setFps must copy the current capsfilter caps and replace only framerate')
if 'if(cur==NULL||gst_caps_is_any(cur)||gst_caps_is_empty(cur)){' not in set_fps:
    fail('EncoderBin::setFps must leave the caps alone when there are none to copy')
# 인코더 capsfilter 의 캡스를 쓰는 곳은 init 과 setFps 둘뿐이다. 늘어나면 고정이 남는지 여기서 다시 정한다.
if len(re.findall(r'g_object_set\(re\.capsfilter,"caps"', squash(encoder))) != 2:
    fail('only EncoderBin::init and EncoderBin::setFps may write the encoder capsfilter caps')

# 6) 실행 중 회전: G2D 가 잘라내는 채널에는 적용하지 않는다. 변환 요소의 rotation 을 쓰는 곳은 setRotation 하나다.
set_rot = squash(body_of(encoder, 'void EncoderBin::setRotation('))
guard = 'if(g2d_crop_encoder_enabled(encData.ch/2)){'
write = 'g_object_set(re.convert,"rotation",data,NULL);'
if guard not in set_rot or write not in set_rot:
    fail('EncoderBin::setRotation must test g2d_crop_encoder_enabled(encData.ch/2) and keep the videocrop-path write')
guard_body = set_rot[set_rot.find(guard):set_rot.find(write)]
if 'return;}' not in guard_body:
    fail('EncoderBin::setRotation must return before writing the rotation when G2D crops the channel')
if len(re.findall(r'g_object_set\(re\.convert,', squash(encoder))) != 1:
    fail('only EncoderBin::setRotation may write a property of the encoder bin convert element')

# 4) 묶음 쪽 캡스: 같은 판정으로 화소 비율 1:1 고정, fps 변경 때 유지.
video_s = squash(video)
if 'if(g2d_crop_encoder_enabled(csiNum))gst_caps_set_simple(caps,"pixel-aspect-ratio",GST_TYPE_FRACTION,1,1,NULL);' not in video_s:
    fail('the bundle caps must pin pixel-aspect-ratio 1/1 under the same decision as the encoder bin')
if ('constgbooleanhas_par=gst_structure_get_fraction(s,"pixel-aspect-ratio",&par_n,&par_d);' not in video_s
        or 'if(has_par)gst_caps_set_simple(new_caps,"pixel-aspect-ratio",GST_TYPE_FRACTION,par_n,par_d,NULL);' not in video_s):
    fail('the fps change must keep the pixel-aspect-ratio the bundle caps already carry')

print('encoder g2d crop source contract: OK')
PY
