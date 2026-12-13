/*
 * 두 채널 묶음(가로 2배 폭) 버퍼에서 한 채널을 G2D 가 잘라내게 하는 도우미 (#156).
 *
 * videocrop 은 채널 크기만큼을 CPU 로 복사한다. 여기서는 버퍼를 복사하지 않고
 * "잘라낼 영역"(GstVideoCropMeta)만 붙여 imxvideoconvert_g2d 에 넘긴다.
 * G2D 요소는 그 영역만 떠서 출력하므로, 출력 크기는 뒤의 capsfilter 가 한 채널
 * 크기로 고정해 두어야 한다.
 */
#ifndef G2D_CROP_H
#define G2D_CROP_H

#include <gst/gst.h>

/* convert(imxvideoconvert_g2d)의 sink/src 패드에 프로브를 단다.
 *   x      : 묶음 버퍼에서 이 채널이 시작하는 화소 열
 *   width  : 한 채널의 폭,  height : 높이
 *   tag/ch : 로그에 쓸 이름과 채널 번호
 * 성공하면 TRUE. 프로브가 떨어질 때(패드가 사라질 때) 내부 상태는 스스로 정리된다. */
gboolean g2d_crop_install(GstElement *convert, guint x, guint width, guint height,
                          const gchar *tag, guint ch);

/* 녹화·스트리밍 인코더 묶음이 이 도우미로 잘라내는 구성인가 (#157).
 *   pair : 묶음 번호(= 채널 번호 / 2 = CSI 번호)
 * 설정 키 VHL_CAM.g2d_crop 이 켜져 있고, 그 묶음에 두 채널이 다 켜져 있으며,
 * 글자 덧씌우기와 인코더 분리 구성(dual_enc)이 아닐 때 TRUE.
 * 인코더 묶음의 연결(encoderBin)과 묶음 쪽 캡스(videoBin)가 같은 판정을 써야 해서 한 곳에 둔다. */
gboolean g2d_crop_encoder_enabled(guint pair);

/* turbo 캡처가 이 묶음의 카메라 YUV 를 RGB 로 바꾸지 않고 바로 압축하는가 (#158).
 *   pair   : 묶음 번호(= 채널 번호 / 2 = CSI 번호)
 *   reason : NULL 이 아니면 결과의 이유를 담는다. 설정 키 VHL_CAM.capture.direct_yuv 가 켜져
 *            있는데 FALSE 일 때만 이유 문자열이고, 키가 꺼져 있거나 TRUE 이면 NULL 이다.
 * 키가 켜져 있고, 캡처가 켜져 있고, 그 묶음에 두 채널이 다 켜져 있으며, 캡처 인코더가 turbo 이고,
 * capture.g2d_crop 이 켜져 있고, 즉시 캡처(capture.instant 1·2)가 꺼져 있을 때 TRUE.
 * 영상 묶음의 분기(videoBin)와 캡처 묶음의 캡스·압축(captureBin)이 같은 판정을 써야 해서 한 곳에 둔다. */
gboolean capture_direct_yuv_enabled(guint pair, const gchar **reason);

/* G2D 묶음 단계가 카메라 YUY2 를 RGBx 로 바꾸지 않고 RGB16 이라고 표기해 복사만 하는가 (#168).
 *   pair   : 묶음 번호(= 채널 번호 / 2 = CSI 번호)
 *   reason : NULL 이 아니면 결과의 이유를 담는다. 설정 키 VHL_CAM.g2d_copy 가 켜져 있는데
 *            FALSE 일 때만 이유 문자열이고, 키가 꺼져 있거나 TRUE 이면 NULL 이다.
 * 키가 켜져 있고, 인코더 묶음이 G2D 로 잘라내며(g2d_crop_encoder_enabled), 캡처가 이 묶음의 변환 뒤
 * 프레임(teeCrop)을 받는다면 캡처도 G2D 로 잘라내고(capture.g2d_crop) 인코더가 jpeg 또는 turbo 일 때 TRUE.
 * 그 밖의 구성은 캡처 변환 출력이 RGBx 로 고정되지 않거나(raw·png, jpeg 의 videocrop 연결) 이 복사와 함께
 * 시험하지 않은 연결(turbo 의 videocrop 연결)이라 지금처럼 RGBx 로 바꾼다.
 * 영상 묶음의 캡스(videoBin), 인코더 묶음의 표기 되돌림(encoderBin), 캡처 묶음의 캡스(captureBin)가
 * 같은 판정을 써야 해서 한 곳에 둔다. */
gboolean g2d_copy_enabled(guint pair, const gchar **reason);

#endif /* G2D_CROP_H */
