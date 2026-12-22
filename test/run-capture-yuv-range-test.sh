#!/bin/bash
# #171: direct_yuv 캡처가 카메라의 제한 범위 YUY2 를 전체 범위로 넓혀 평면에 담는지 본다.
# captureBin.cpp 의 함수 본문을 그대로 꺼내 빌드한다(로직을 시험에 복제하지 않는다).
#
# - 호스트 g++ : 스칼라 경로(나머지 화소 처리)를 시험한다. SDK·보드 없이 돈다.
# - 소스 검사 : NEON 루프가 넓힌 값만 저장하는지, NEON 계수가 스칼라와 같은지 본다(CI 에서도 돈다).
# - SDK + qemu : aarch64 로 빌드해 NEON 경로까지 시험한다. 둘 중 하나라도 없으면 건너뛴다고
#   찍고 넘어간다. REQUIRE_NEON=1 이면 건너뛰는 대신 실패한다.
set -euo pipefail

cd "$(dirname "$0")/.."
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

SDK_LOC=${SDK_LOC:-/shared/fsl-imx-xwayland/5.10-hardknott}
SDK_NAME=${SDK_NAME:-cortexa53-crypto-poky-linux}
QEMU=${QEMU:-qemu-aarch64}

python3 - "$BUILD_DIR/test_capture_yuv_range.cpp" <<'PY'
from pathlib import Path
import sys


def function_text(source, signature):
    start = source.find(signature)
    if start < 0:
        raise SystemExit(f'missing production function: {signature}')
    opening = source.find('{', start)
    depth = 1
    pos = opening + 1
    while pos < len(source) and depth:
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
        pos += 1
    if depth:
        raise SystemExit(f'unterminated production function: {signature}')
    return source[start:pos]


production = Path('captureBin.cpp').read_text(encoding='utf-8')
scalar = '\n\n'.join(function_text(production, s) for s in (
    'static inline guint8 capture_range_y(',
    'static inline guint8 capture_range_c(',
))
vector = '\n\n'.join(function_text(production, s) for s in (
    'static inline uint8x16_t capture_range_y_q(',
    'static inline uint8x16_t capture_range_c_q(',
))
split = '\n\n'.join(function_text(production, s) for s in (
    'static inline void capture_yuy2_row(',
    'static inline void capture_yuy2_rows_420(',
))
test_source = r'''
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

typedef unsigned char guint8;
typedef int gint;

@SCALAR@

#ifdef __aarch64__
@VECTOR@
#endif

@SPLIT@

static int fails = 0;
#define CHECK(cond, ...)                                       \
    do {                                                       \
        if (!(cond)) {                                         \
            if (fails < 20) {                                  \
                fprintf(stderr, __VA_ARGS__);                  \
                fputc('\n', stderr);                           \
            }                                                  \
            fails++;                                           \
        }                                                      \
    } while (0)

static int clamp255(long v) { return v < 0 ? 0 : (v > 255 ? 255 : (int)v); }

static unsigned lcg = 12345u;
static guint8 next_byte(void)
{
    lcg = lcg * 1103515245u + 12345u;
    return (guint8)(lcg >> 16);
}

int main(void)
{
    // 1. 값 256개 전부: G2D 경로와 같은 BT.601 제한 범위 -> 전체 범위 식의 이상값과 1 이하, 단조 증가.
    for (int v = 0; v < 256; v++) {
        const int iy = clamp255(lround((v - 16) * 255.0 / 219.0));
        const int ic = clamp255(lround((v - 128) * 255.0 / 224.0) + 128);
        const int y = capture_range_y((guint8)v), c = capture_range_c((guint8)v);
        CHECK(abs(y - iy) <= 1, "luma %d -> %d, ideal %d", v, y, iy);
        CHECK(abs(c - ic) <= 1, "chroma %d -> %d, ideal %d", v, c, ic);
        if (v > 0) {
            CHECK(y >= capture_range_y((guint8)(v - 1)), "luma not monotonic at %d", v);
            CHECK(c >= capture_range_c((guint8)(v - 1)), "chroma not monotonic at %d", v);
        }
    }
    CHECK(capture_range_y(0) == 0 && capture_range_y(16) == 0, "luma black is not 0");
    CHECK(capture_range_y(235) == 255 && capture_range_y(255) == 255, "luma white is not 255");
    CHECK(capture_range_c(128) == 128, "chroma zero moved: %d", capture_range_c(128));
    CHECK(capture_range_c(16) == 0 && capture_range_c(240) == 255, "chroma ends not 0 and 255");

#ifdef __aarch64__
    // 2. NEON 식이 스칼라와 비트까지 같다.
    for (int base = 0; base < 256; base += 16) {
        guint8 in[16], oy[16], oc[16];
        for (int i = 0; i < 16; i++) in[i] = (guint8)(base + i);
        vst1q_u8(oy, capture_range_y_q(vld1q_u8(in)));
        vst1q_u8(oc, capture_range_c_q(vld1q_u8(in)));
        for (int i = 0; i < 16; i++) {
            CHECK(oy[i] == capture_range_y(in[i]), "NEON luma %d -> %d, scalar %d", in[i], oy[i],
                  capture_range_y(in[i]));
            CHECK(oc[i] == capture_range_c(in[i]), "NEON chroma %d -> %d, scalar %d", in[i], oc[i],
                  capture_range_c(in[i]));
        }
    }
#endif

    // 3. 평면을 나누는 함수가 넓힌 값을 담는다. 한 줄 색차 327개 = NEON 16개씩 20번 + 나머지 7개.
    enum { CW = 16 * 20 + 7, W = 2 * CW };
    static guint8 r0[4 * CW], r1[4 * CW];
    static guint8 y0[W], y1[W], u[CW], v[CW];
    for (int round = 0; round < 8; round++) {
        for (int i = 0; i < 4 * CW; i++) {
            r0[i] = next_byte();
            r1[i] = next_byte();
        }
        capture_yuy2_row(r0, CW, y0, u, v);
        for (int x = 0; x < CW; x++) {
            CHECK(y0[2 * x] == capture_range_y(r0[4 * x]), "422 luma at %d", 2 * x);
            CHECK(y0[2 * x + 1] == capture_range_y(r0[4 * x + 2]), "422 luma at %d", 2 * x + 1);
            CHECK(u[x] == capture_range_c(r0[4 * x + 1]), "422 Cb at %d", x);
            CHECK(v[x] == capture_range_c(r0[4 * x + 3]), "422 Cr at %d", x);
        }
        capture_yuy2_rows_420(r0, r1, CW, y0, y1, u, v);
        for (int x = 0; x < CW; x++) {
            CHECK(y0[2 * x] == capture_range_y(r0[4 * x]), "420 luma row 0 at %d", 2 * x);
            CHECK(y0[2 * x + 1] == capture_range_y(r0[4 * x + 2]), "420 luma row 0 at %d", 2 * x + 1);
            CHECK(y1[2 * x] == capture_range_y(r1[4 * x]), "420 luma row 1 at %d", 2 * x);
            CHECK(y1[2 * x + 1] == capture_range_y(r1[4 * x + 2]), "420 luma row 1 at %d", 2 * x + 1);
            CHECK(u[x] == capture_range_c((guint8)((r0[4 * x + 1] + r1[4 * x + 1] + 1) >> 1)),
                  "420 Cb at %d", x);
            CHECK(v[x] == capture_range_c((guint8)((r0[4 * x + 3] + r1[4 * x + 3] + 1) >> 1)),
                  "420 Cr at %d", x);
        }
    }

#ifdef __aarch64__
    const char *path = "NEON + scalar tail";
#else
    const char *path = "scalar";
#endif
    if (fails) {
        fprintf(stderr, "capture yuv range test (%s): FAILED (%d checks)\n", path, fails);
        return 1;
    }
    printf("capture yuv range test (%s): PASSED\n", path);
    return 0;
}
'''
test_source = (test_source.replace('@SCALAR@', scalar)
               .replace('@VECTOR@', vector).replace('@SPLIT@', split))
Path(sys.argv[1]).write_text(test_source, encoding='utf-8')
PY

# 보드의 1080p·720p 는 cw 가 16 의 배수라 NEON 루프만 탄다. 그런데 호스트 g++ 는 NEON 코드를
# 빌드하지 않고 CI 에는 SDK·qemu 가 없어 아래 NEON 단계가 건너뛰어진다. 그래서 두 NEON 루프가
# 넓힘 함수를 거친 값만 저장하는지, NEON 넓힘의 계수·자리이동·오프셋이 스칼라와 같은지를 소스에서
# 본다. 값 자체는 NEON 단계가 확인하므로, NEON 넓힘을 바꿀 때는 REQUIRE_NEON=1 로 돌리고 이 검사를
# 같이 고친다.
python3 - <<'PY'
from pathlib import Path
import re

source = Path('captureBin.cpp').read_text(encoding='utf-8')
errors = []


def function_text(signature):
    start = source.find(signature)
    if start < 0:
        raise SystemExit(f'missing production function: {signature}')
    opening = source.find('{', start)
    depth = 1
    pos = opening + 1
    while pos < len(source) and depth:
        if source[pos] == '{':
            depth += 1
        elif source[pos] == '}':
            depth -= 1
        pos += 1
    if depth:
        raise SystemExit(f'unterminated production function: {signature}')
    return source[start:pos]


def compact(text):
    return re.sub(r'\s+', '', text)


def neon_loop(signature, name):
    match = re.search(r'#ifdef __aarch64__\n(.*?)\n#endif', function_text(signature), re.S)
    if not match:
        errors.append(f'{name}: NEON loop not found')
        return ''
    return compact(match.group(1))


loops = {
    'capture_yuy2_row': (
        neon_loop('static inline void capture_yuy2_row(', 'capture_yuy2_row'),
        ['capture_range_y_q(q.val[0])', 'capture_range_y_q(q.val[2])',
         'capture_range_c_q(q.val[1])', 'capture_range_c_q(q.val[3])'], 1),
    'capture_yuy2_rows_420': (
        neon_loop('static inline void capture_yuy2_rows_420(', 'capture_yuy2_rows_420'),
        ['capture_range_y_q(a.val[0])', 'capture_range_y_q(a.val[2])',
         'capture_range_y_q(b.val[0])', 'capture_range_y_q(b.val[2])',
         'capture_range_c_q(vrhaddq_u8(a.val[1],b.val[1]))',
         'capture_range_c_q(vrhaddq_u8(a.val[3],b.val[3]))'], 2),
}
luma_pair = re.compile(r'capture_range_y_q\(\w+\.val\[[02]\]\),capture_range_y_q\(\w+\.val\[[02]\]\)')
for name, (loop, expressions, luma_stores) in loops.items():
    for expression in expressions:
        if expression not in loop:
            errors.append(f'{name}: NEON loop lacks {expression}')
    chroma = re.findall(r'vst1q_u8\([^,]+,(.*?)\);', loop)
    if len(chroma) != 2:
        errors.append(f'{name}: expected 2 NEON chroma stores, found {len(chroma)}')
    for value in chroma:
        if not value.startswith('capture_range_c_q('):
            errors.append(f'{name}: NEON chroma store without expansion: {value}')
    luma = re.findall(r'vst2q_u8\([^,]+,(\w+)\);', loop)
    if len(luma) != luma_stores:
        errors.append(f'{name}: expected {luma_stores} NEON luma stores, found {len(luma)}')
    for variable in luma:
        init = re.search(r'uint8x16x2_t' + re.escape(variable) + r'=\{\{(.*?)\}\};', loop)
        if not init or not luma_pair.fullmatch(init.group(1)):
            errors.append(f'{name}: NEON luma store {variable} is not built from capture_range_y_q')

scalar_y = compact(function_text('static inline guint8 capture_range_y('))
scalar_c = compact(function_text('static inline guint8 capture_range_c('))
vector_y = compact(function_text('static inline uint8x16_t capture_range_y_q('))
vector_c = compact(function_text('static inline uint8x16_t capture_range_c_q('))
match_y = re.search(r'\(\(y>(\d+)\?y-(\d+):0\)\*(\d+)\+(\d+)\)>>(\d+);', scalar_y)
match_c = re.search(r'\(\(c-(\d+)\)\*(\d+)\+(\d+)\)>>(\d+);', scalar_c)
if not match_y or not match_c:
    errors.append('scalar expansion formula not recognised')
else:
    low, offset, mult, rounding, shift = (int(v) for v in match_y.groups())
    if low != offset or rounding != 1 << (shift - 1):
        errors.append('scalar luma expansion is not a rounded shift of (y - offset)')
    for token in (f'vqsubq_u8(y,vdupq_n_u8({offset}))',
                  f'vmull_u8(vget_low_u8(d),vdup_n_u8({mult}))',
                  f'vmull_high_u8(d,vdupq_n_u8({mult}))',
                  f'vqrshrn_high_n_u16(vqrshrn_n_u16(lo,{shift}),hi,{shift})'):
        if token not in vector_y:
            errors.append(f'capture_range_y_q differs from capture_range_y: lacks {token}')
    bias, mult, rounding, shift = (int(v) for v in match_c.groups())
    if rounding != 1 << (shift - 1):
        errors.append('scalar chroma expansion is not a rounded shift')
    for token in (f'vdupq_n_u8({bias})',
                  'vsubl_u8(vget_low_u8(c),vget_low_u8(bias))', 'vsubl_high_u8(c,bias)',
                  f'lo=vrshrq_n_s16(vmulq_n_s16(lo,{mult}),{shift})',
                  f'hi=vrshrq_n_s16(vmulq_n_s16(hi,{mult}),{shift})',
                  'vqmovn_high_s16(vqmovn_s16(lo),hi)', 'veorq_u8(vreinterpretq_u8_s8(s),bias)'):
        if token not in vector_c:
            errors.append(f'capture_range_c_q differs from capture_range_c: lacks {token}')

if errors:
    for error in errors:
        print(error)
    raise SystemExit('capture yuv range test (NEON source check): FAILED')
print('capture yuv range test (NEON source check): PASSED')
PY

${CXX:-g++} -std=c++11 -O2 -Wall -Wextra -Werror \
  -o "$BUILD_DIR/test_capture_yuv_range" "$BUILD_DIR/test_capture_yuv_range.cpp" -lm
"$BUILD_DIR/test_capture_yuv_range"

SETUP="${SDK_LOC}/environment-setup-${SDK_NAME}"
if [ ! -e "$SETUP" ] || ! command -v "$QEMU" >/dev/null 2>&1; then
  if [ "${REQUIRE_NEON:-0}" = 1 ]; then
    echo "NEON path: SDK ($SETUP) or $QEMU missing" >&2
    exit 1
  fi
  echo "capture yuv range test (NEON): SKIPPED - SDK or $QEMU not found"
  exit 0
fi
(
  set +u   # SDK 설정 스크립트는 정의되지 않은 변수(LD_LIBRARY_PATH 등)를 읽는다
  # shellcheck disable=SC1090
  . "$SETUP"
  # CXX 는 SDK 가 정한 교차 컴파일러와 그 플래그(--sysroot 등)를 함께 담고 있어 따옴표 없이 쓴다.
  # shellcheck disable=SC2086
  $CXX -std=c++11 -O2 -Wall -Wextra -Werror \
    -o "$BUILD_DIR/test_capture_yuv_range.aarch64" "$BUILD_DIR/test_capture_yuv_range.cpp" -lm
)
"$QEMU" -L "${SDK_LOC}/sysroots/${SDK_NAME}" "$BUILD_DIR/test_capture_yuv_range.aarch64"
