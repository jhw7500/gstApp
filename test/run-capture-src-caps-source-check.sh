#!/bin/bash
# 캡처 appsrc 가 선언하는 캡스와 실제 버퍼가 어긋나지 않게 하는 소스 계약 (#152).
#
# 왜 필요한가
#   한 묶음에서 한 채널만 켠 구성(비-crop)은 영상 경로가 화소 형식을 고정하지 않는데
#   캡처 appsrc 는 RGBx 라고 고정 선언했다. turbo 압축이 2바이트 화소 버퍼를 4바이트로
#   읽어 첫 프레임에서 SIGSEGV 로 멈췄다.
#
# 무엇을 검사하지 않나
#   이것은 소스 문자열 판정이다. 실제로 파일이 저장되는지와 색이 맞는지는 보드 시험이 본다.
#
# 보드 불필요.
set -euo pipefail

cd "$(dirname "$0")/.."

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


src = without_comments(Path('captureBin.cpp').read_text(encoding='utf-8'))
checks = 0

# 1) 비-crop 분기는 appsrc 캡스에 화소 형식을 고정하지 않는다.
#    init() 의 "if(crop_en) { srccaps ... } else { ... }" 에서 else 쪽에 캡스 설정이 없어야 한다.
init = body_of(src, 'gboolean CaptureBin::init(guint8 ch)')
m = re.search(r'if\s*\(\s*crop_en\s*\)\s*\{\s*srccaps\s*=', init)
if not m:
    fail('missing source contract: if(crop_en) { srccaps = ... } in CaptureBin::init')
crop_block_start = init.find('{', m.start())
depth = 0
for pos in range(crop_block_start, len(init)):
    if init[pos] == '{':
        depth += 1
    elif init[pos] == '}':
        depth -= 1
        if depth == 0:
            crop_block_end = pos
            break
after = init[crop_block_end + 1:]
m_else = re.match(r'\s*else\s*\{', after)
if not m_else:
    fail('missing source contract: else branch after the crop appsrc caps block')
else_start = after.find('{', m_else.start())
depth = 0
for pos in range(else_start, len(after)):
    if after[pos] == '{':
        depth += 1
    elif after[pos] == '}':
        depth -= 1
        if depth == 0:
            else_block = after[else_start:pos + 1]
            break
if re.search(r'gst_caps_new|"caps"|gst_app_src_set_caps', else_block):
    fail('non-crop branch must not set fixed appsrc caps in init — '
         '영상 경로가 형식을 고정하지 않으므로 실제 스트림 캡스를 따라야 한다')
checks += 1

# 2) 실제 스트림 캡스로 맞추는 함수가 있고, crop 구성은 건드리지 않으며 한 번만 한다.
sync = body_of(src, 'static void capture_sync_src_caps(CaptureData *cd, GstCaps *real)')
if not re.search(r'cd->crop_en', sync):
    fail('capture_sync_src_caps must leave the crop configuration alone (cd->crop_en)')
if not re.search(r'g_atomic_int_get\s*\(\s*&cd->src_caps_set\s*\)', sync):
    fail('capture_sync_src_caps must run once (src_caps_set)')
if not re.search(r'gst_caps_copy\s*\(\s*real\s*\)', sync):
    fail('capture_sync_src_caps must start from the real stream caps')
if not re.search(r'"framerate"\s*,\s*GST_TYPE_FRACTION\s*,\s*cd->fps', sync):
    fail('capture_sync_src_caps must keep the capture framerate the capsfilter requires')
if not re.search(r'gst_app_src_set_caps\s*\(', sync):
    fail('capture_sync_src_caps must set the appsrc caps')
checks += 1

# 3) 콜백은 버퍼링 분기보다 먼저 캡스를 맞춘다. 뒤에 두면 PNG 버퍼링 경로가
#    캡스 없이 appsrc 에 넣는다.
cb = body_of(src, 'static GstFlowReturn on_new_sample_from_sink(GstElement *sink, gpointer userData)')
at_sync = cb.find('capture_sync_src_caps(')
at_buffering = cb.find('info->buffering_active')
at_push = cb.find('"push-buffer"')
if at_sync < 0:
    fail('on_new_sample_from_sink must call capture_sync_src_caps')
if at_buffering < 0 or at_push < 0:
    fail('missing source contract: buffering branch / push-buffer in on_new_sample_from_sink')
if not (at_sync < at_buffering and at_sync < at_push):
    fail('capture_sync_src_caps must run before the buffering branch and before any push-buffer')
checks += 1

# 4) 즉시 캡처 경로: 캡스가 정해지기 전에는 보관 프레임을 넣지 않는다.
inject = body_of(src, 'static gboolean inject_last_src_buffer(CaptureData *cd)')
guard = re.search(r'if\s*\(\s*!cd->crop_en\s*&&\s*!g_atomic_int_get\s*\(\s*&cd->src_caps_set\s*\)\s*\)', inject)
push = inject.find('gst_app_src_push_buffer(')
if not guard or push < 0 or guard.start() > push:
    fail('inject_last_src_buffer must refuse to push before the non-crop caps are set')
checks += 1

# 5) init 이 다시 불리면 새 appsrc 에 다시 맞추도록 상태를 되돌린다.
if not re.search(r'g_atomic_int_set\s*\(\s*&captureData\.src_caps_set\s*,\s*0\s*\)', init):
    fail('CaptureBin::init must reset src_caps_set')
if not re.search(r'captureData\.crop_en\s*=\s*crop_en\s*;', init):
    fail('CaptureBin::init must record crop_en in captureData')
checks += 1

# 6) 비-crop turbo 는 변환 요소를 거쳐 RGBx 로 만든다.
turbo = re.search(r'case\s+CAP_ENC_TURBO\s*:(.*?)break\s*;', init, flags=re.DOTALL)
if not turbo:
    fail('missing source contract: case CAP_ENC_TURBO in CaptureBin::init')
links = re.findall(r'gst_element_link_many\s*\(([^;]*?)\)\s*;', turbo.group(1))
# #156 부터 crop 구성의 연결이 둘이다: G2D 가 잘라내는 연결과, 설정으로 되돌리는 videocrop 연결.
if len(links) != 3:
    fail(f'CAP_ENC_TURBO must have exactly the g2d-crop, videocrop and non-crop links (found {len(links)})')
for args in links:
    names = [a.strip() for a in args.split(',')]
    if 'be.imx_convert' not in names:
        fail('every CAP_ENC_TURBO link must pass through be.imx_convert — '
             'turbo 압축은 RGBx 만 받는다')
    if names.index('be.imx_convert') > names.index('be.capsfilter'):
        fail('be.imx_convert must come before the RGBx capsfilter in the turbo link')
checks += 1

# 7) 압축 전에 버퍼 크기를 확인한다.
comp = body_of(src, 'unsigned char *compress_frame_to_jpeg(GstSample *sample, long *jpeg_size, CaptureData *info)')
size_check = re.search(r'if\s*\(\s*map\.size\s*<\s*\(gsize\)\s*width\s*\*\s*4\s*\*\s*\(gsize\)\s*height\s*\)', comp)
call = comp.find('tjCompress2(')
if not size_check or call < 0 or size_check.start() > call:
    fail('compress_frame_to_jpeg must reject a buffer smaller than width*4*height before tjCompress2')
checks += 1

print(f'capture src caps source contract: {checks} checks -> PASSED')
PY
