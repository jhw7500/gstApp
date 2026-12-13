/*
 *
 * Cantops videoBin.cpp support
 *
 * Copyright (C)2023 Pointimage, Inc. All rights reserved.
 *
 * Author:
 *   jhw <hwjo@cantops.biz>, 2023/09/18
 *
 * Description:
 */


#ifndef _VIDEO_H_
#define _VIDEO_H_

#include "util.h"

typedef struct _VideoData
{
    guint8 csi;
    guint8 ch;
} VideoData;

typedef struct _VideoElement
{
    GstElement *src;
    GstElement *teeCrop;
    GstElement *teeRaw;   // 변환 앞의 카메라 프레임을 캡처로 보내는 분기, 직접 압축 묶음에만 있다 (#158)
    GstElement *copyPin;  // G2D 복사 묶음: 카메라 출력(YUY2·크기·fps)을 고정하는 capsfilter (#168)
    GstElement *copySet;  // G2D 복사 묶음: 카메라 YUY2 를 RGB16 이라고 표기하는 capssetter (#168)
    GstElement *capsfilter;
    GstElement *convert;
    GstElement *rate;
    GstElement *convert2[MAX_CHANNEL/2];
    GstElement *crop[MAX_CHANNEL/2];
    GstElement *tee[MAX_CHANNEL/2];
    GstElement *overlay[MAX_CHANNEL/2];
    GstElement *queue[MAX_CHANNEL/2];
    GstElement *queue_main;
    GstElement *deinterlace;
    GstElement *watchdog;
    GstElement *bin;
} VideoElement;

int set_v4l2_subdev_fps(int csiNum, int fps);

class VideoBin
{
public :
	static VideoBin* getInstance();
    VideoBin();
    ~VideoBin();
	gboolean init(guint8 csiNum) ;
	gboolean build(guint8 csiNum);
    gboolean addCrop(CropDir dir);
    gboolean addBinRtspSrcPad(guint8 ch);
    gboolean addBinRecordSrcPad(guint8 ch);
    gboolean addBinCaptureSrcPad(guint8 ch);
    GstPad* getBinRtspSrcPad(guint8 ch);
    GstPad* getBinRecordSrcPad(guint8 ch);
    GstPad* getBinCaptureSrcPad(guint8 ch);
    void getIoMode();
    void setIoMode(guint16 data);
    void setFps(guint16 fps);

private :
	
public :
	gboolean m_flagDestroy;
    VideoElement be;
    //GstElement *pipeline[2];
	
private :
    VideoData videoData;
    GstPad *srcRtspPad;
    GstPad *srcRecordPad;
    GstPad *srcCapturePad;
};

#endif