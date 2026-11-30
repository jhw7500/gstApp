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

#endif /* G2D_CROP_H */
