#!/bin/bash
# 같은 채널이 같은 분 파일명을 두 번 여는지(= 앞 조각이 덮어써지는지) 가상 시계로 확인한다 (이슈 #94).
#
# main.cpp 의 splitCheck() 와 muxSinkBin.cpp 의 format_location() 등을 소스에서 그대로 꺼내
# 컴파일하고, splitmuxsink·버스 메시지·500ms 타이머만 흉내 낸다. SDK·GStreamer·보드가 필요 없다.
#   SPLIT_SRC=<dir>  이 소스 대신 다른 작업본의 소스를 시험한다(수정 전 코드 대조용).
set -euo pipefail

cd "$(dirname "$0")/.."
SRC="${SPLIT_SRC:-.}"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

python3 - "$SRC" "$BUILD_DIR/split_test.cpp" <<'PY'
import re
import sys
from pathlib import Path

root, out = Path(sys.argv[1]), Path(sys.argv[2])
main = (root / 'main.cpp').read_text(encoding='utf-8')
mux = (root / 'muxSinkBin.cpp').read_text(encoding='utf-8')
header = (root / 'muxSinkBin.h').read_text(encoding='utf-8')


def block(source, signature, required=True):
    """signature 로 시작하는 정의를 닫는 중괄호까지 그대로 꺼낸다."""
    start = source.find(signature)
    if start < 0:
        if required:
            raise SystemExit(f'missing production code: {signature}')
        return ''
    pos = source.index('{', start) + 1
    depth = 1
    while depth:
        if pos >= len(source):
            raise SystemExit(f'unterminated production code: {signature}')
        depth += {'{': 1, '}': -1}.get(source[pos], 0)
        pos += 1
    return source[start:pos] + '\n'


def define(name):
    m = re.search(rf'^#define\s+{name}\b.*$', main, re.M)
    if not m:
        raise SystemExit(f'missing production constant: {name}')
    return m.group(0) + '\n'


parts = {
    'DEFINES': ''.join(define(n) for n in (
        'MAX_SNAPBACK_DRIFT_MS', 'MIN_SPLIT_INTERVAL_SEC', 'SNAP_BACK_GRACE_PERIOD_MS',
        'MILLISECONDS_IN_MINUTE', 'SPLIT_MSEC_UNSET', 'SPLIT_COMMON_RT_MARGIN_MS')),
    'DATA': block(header, 'typedef struct _MuxSinkData') + 'MuxSinkData;\n',
    'MUX': (block(mux, 'void setSplitTargetEpoch(') + block(mux, 'gint64 getSplitTargetEpoch(')
            + ''.join(block(mux, s) for s in (
                'void MuxSinkBin::setSplitMsec(', 'gint MuxSinkBin::getSplitMsec(',
                'GstClockTime MuxSinkBin::getSplitRunningTime(', 'void MuxSinkBin::setSplitRunningTime(',
                'gboolean MuxSinkBin::isSplitRunningTimeFresh('))
            + block(mux, 'gint MuxSinkBin::getSplitNameMinute(', required=False)
            + block(mux, 'gchararray format_location(')
            + block(mux, 'void MuxSinkBin::handleFragmentOpened(')),
    'MAIN': (block(main, 'static GstClockTime split_common_running_time(')
             + block(main, 'static gint split_rel_msec(')
             + block(main, 'static gboolean split_repeats_minute(', required=False)
             + block(main, 'static void splitCheck(')),
}
template = Path('test/test_splitMinuteName.cpp').read_text(encoding='utf-8')
for key, text in parts.items():
    marker = f'/* @PRODUCTION:{key}@ */'
    if template.count(marker) != 1:
        raise SystemExit(f'test template needs exactly one {marker}')
    template = template.replace(marker, text)
out.write_text(template, encoding='utf-8')
PY

g++ -std=c++14 -O1 -g -Wall -Wno-unused-function -Wno-unused-result -Wno-format \
  -o "$BUILD_DIR/split_test" "$BUILD_DIR/split_test.cpp"
"$BUILD_DIR/split_test" "$@"
