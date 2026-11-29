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

#endif /* G2D_CROP_H */
