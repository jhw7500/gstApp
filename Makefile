
#TOP_DIR = $(shell pwd)
# 호스트별 경로는 저장소에 넣지 않는다. `.env`(gitignore 대상)에서 읽는다 —
# `cp .env.example .env` 로 시작한다.
#
# make 는 .env 를 makefile 소스로 읽는다. 그래서 여기 적힌 값이 환경변수를 이긴다 —
# 우선순위는 명령줄 > .env > 환경변수다. 일회성으로 바꾸려면 환경변수가 아니라 make
# 인자로 넘긴다: ./make-for-imx8 RNNOISE_DIR=/다른/경로
# 래퍼는 argv 를 그대로만 넘기고 make 변수를 대신 주입하지 않는다
# (test/run-make-for-imx8-test.sh 가 그 계약을 고정한다).
-include .env

OUTPUT = bin
OBJ = obj
#SOURCE=main.cpp util.cpp util.h videoBin.cpp videoBin.h recordBin.cpp recordBin.h audioBin.cpp audioBin.h muxSinkBin.cpp muxSinkBin.h rtspServerBin.cpp rtspServerBin.h captureBin.cpp captureBin.h

#ROOTFS += /opt/desktop/build-desktop/tmp/work/imx8mpevk-fsl-linux/imx-image-desktop/20.04.2-r0/rootfs
#SYSROOT += /shared/fsl-imx-xwayland/5.10-hardknott/sysroots/cortexa53-crypto-poky-linux
#PKG_CONFIG_PATH = /shared/fsl-imx-xwayland/5.10-hardknott/sysroots/cortexa53-crypto-poky-linux/usr/lib/pkgconfig/
#CROSS_COMPILE += /shared/fsl-imx-xwayland/5.10-hardknott/sysroots/x86_64-pokysdk-linux/usr/bin/aarch64-poky-linux/aarch64-poky-linux-
#CFLAGS += -W -Wall
#CFLAGS += -Wno-unused-parameter
#CFLAGS += -Wno-unused-variable
#CFLAGS += `pkg-config --cflags --libs gstreamer-1.0`
#CFLAGS += --sysroot=$(SYSROOT)
#CFLAGS += -I/usr/include/glib-2.0 -I/usr/lib/glib-2.0/include -lglib-2.0
#CFLAGS += -I/opt/desktop/build-desktop/tmp/sysroots-components/cortexa53-crypto/glib-2.0/usr/include/glib-2.0/
#CFLAGS += -I/opt/desktop/build-desktop/tmp/sysroots-components/cortexa53-crypto/glib-2.0/usr/lib/glib-2.0/include/
#CFLAGS += -I/shared/fsl-imx-xwayland/5.10-hardknott/sysroots/cortexa53-crypto-poky-linux/usr/include/gstreamer-1.0
#CFLAGS += -I/shared/fsl-imx-xwayland/5.10-hardknott/sysroots/cortexa53-crypto-poky-linux/usr/include/gstreamer-1.0/gst/audio/
#CFLAGS += -I/opt/desktop/build-desktop/tmp/sysroots-components/cortexa53-crypto-mx8mp/gstreamer1.0-plugins-base/usr/include/gstreamer-1.0
#IFLAGS += -I$(ROOTFS)/usr/include
#IDIR += $(SYSROOT)/usr/include #-I$(ROOTFS)/usr/include
LIBS += gstreamer-1.0 gstreamer-rtsp-server-1.0 glib-2.0 gstreamer-plugins-base-1.0 gstreamer-app-1.0 gstreamer-codecparsers-1.0 check json-c openssl gstreamer-video-1.0
#LIBS += gstreamer-audio-1.0
#LIBS += gstreamer-pbutils-1.0
LDFLAGS+="-Wl,--copy-dt-needed-entries"

# 성능 최적화 플래그 (아키텍처 감지 및 조건부 적용)
ARCH := $(shell uname -m)
ifeq ($(ARCH),aarch64)
    # i.MX8MP / Cortex-A53 (Native/Cross Build)
    OPT_FLAGS = -O3 -flto -march=armv8-a+crc+crypto -mtune=cortex-a53
else
    # x86_64 or others (Dev Host)
    OPT_FLAGS = -O3 -flto
endif

# C++ 오버헤드 제거
CPP_PERF_FLAGS = -fno-exceptions -fno-rtti

LDFLAGS+=$(shell pkg-config --libs $(LIBS))
# rnnoise 는 호스트 종속 외부 라이브러리다. RNNOISE_DIR 이 비면 링크하지 않는다.
ifneq ($(strip $(RNNOISE_DIR)),)
LDFLAGS+=-L$(strip $(RNNOISE_DIR))/lib -lrnnoise
endif
# LDFLAGS+=$(OPT_FLAGS) # 컴파일러가 링크 시 자동 처리하므로 중복 제거
ALL_LDFLAGS=$(LDFLAGS)

CFLAGS+=-Wall
CFLAGS+=$(shell pkg-config --cflags $(LIBS))
ifneq ($(strip $(RNNOISE_DIR)),)
CFLAGS+=-I$(strip $(RNNOISE_DIR))/include
endif
CFLAGS+=$(OPT_FLAGS)
ALL_CFLAGS=-I$(IDIR) $(CFLAGS)

CXXFLAGS += $(ALL_CFLAGS) $(CPP_PERF_FLAGS)

ALLFLAGS=$(ALL_CFLAGS) $(ALL_LDFLAGS) -lturbojpeg
#OBJS = videoBin.o recordBin.o muxSinkBin.o rtspServerBin.o audioBin.o muxBin.o
OBJS = videoBin.o recordBin.o muxSinkBin.o rtspServerBin.o rtspSync.o testBin.o captureBin.o util.o parser.o cfgjson.o aes.o tcpServer.o audioBin.o ipc.o encoderBin.o encoderStat.o healthProducer.o max9296Prepare.o max9296Controls.o g2dCrop.o

$(OUTPUT)/gstApp : $(OBJS) main.cpp | $(OUTPUT) $(OBJ)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ $^ $(ALLFLAGS)
	mv *.o $(OBJ)

# 빌드가 실패하면 오브젝트가 남는다. 그 뒤 헤더, Makefile, make-for-imx8, .env 를 고쳐 이어서
# 빌드해도 옛 오브젝트가 섞이지 않게, 모든 오브젝트를 이 파일들에 묶는다. 성공한 빌드는
# 오브젝트를 옮겨 늘 전부 다시 만들므로 느려지지 않는다. test/run-make-deps-test.sh 가 확인한다.
# make 인자나 환경변수를 바꾸거나 .env 를 지운 것은 알아차리지 못한다. 그때는 clean 을 먼저 한다.
$(OBJS) : $(wildcard *.h) Makefile make-for-imx8 $(wildcard .env)

# RTSP 계정 확인 명령. gstApp 과 같은 aes.cpp 로 비밀번호 파일을 읽는다. GStreamer 는 헤더만 쓴다.
$(OUTPUT)/rtspAccount : rtspAccount.cpp aes.cpp aes.h parser.h util.h | $(OUTPUT)
	$(CXX) $(CXXFLAGS) -o $@ rtspAccount.cpp aes.cpp $(shell pkg-config --libs json-c)

$(OUTPUT)/writeRtspPasswd : test/writeRtspPasswd.cpp aes.cpp aes.h util.h | $(OUTPUT)
	$(CXX) $(CXXFLAGS) -o $@ test/writeRtspPasswd.cpp aes.cpp

$(OUTPUT)/rtspFrameSyncClient : test/rtspFrameSyncClient.cpp test/rtspValidation.cpp test/rtspValidation.h rtspFrameId.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ test/rtspFrameSyncClient.cpp test/rtspValidation.cpp $(ALLFLAGS)

$(OUTPUT)/decoderRecoveryClient : test/decoderRecoveryClient.cpp test/rtspValidation.cpp test/rtspValidation.h rtspFrameId.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ test/decoderRecoveryClient.cpp test/rtspValidation.cpp $(ALLFLAGS)

$(OUTPUT)/testRtspSync : test/test_rtspSync.cpp rtspSync.cpp rtspSync.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ test/test_rtspSync.cpp rtspSync.cpp $(ALLFLAGS)

$(OUTPUT)/testRtspValidation : test/test_rtspValidation.cpp test/rtspValidation.cpp test/rtspValidation.h rtspFrameId.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ test/test_rtspValidation.cpp test/rtspValidation.cpp $(ALLFLAGS)

$(OUTPUT)/testCfgjson : test/test_cfgjson.cpp cfgjson.cpp cfgjson.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ test/test_cfgjson.cpp cfgjson.cpp $(ALLFLAGS)

$(OUTPUT)/testParserConfig : test/test_parser_config.cpp parser.cpp parser.h \
                              cfgjson.cpp cfgjson.h \
                              max9296Controls.cpp max9296Controls.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -ffunction-sections -fdata-sections \
	  -Wl,--gc-sections -o $@ test/test_parser_config.cpp parser.cpp \
	  cfgjson.cpp max9296Controls.cpp $(ALLFLAGS)

$(OUTPUT)/testEncoderStat : test/test_encoderStat.cpp encoderStat.cpp encoderStat.h | $(OUTPUT)
	$(CXX) -Wall $(CPP_PERF_FLAGS) $(OPT_FLAGS) $(shell pkg-config --cflags glib-2.0) -o $@ test/test_encoderStat.cpp encoderStat.cpp $(shell pkg-config --libs glib-2.0)

# healthProducer 는 gstApp 본체를 링크하지 않는다. 시험 파일이 cmdArg /
# encoderQueueInputTotal / mylog 를 직접 정의한다. 실제 publish() 를 돌려야
# 하므로 로직을 시험 쪽에 복제하지 않는다.
$(OUTPUT)/testHealthProducer : test/test_healthProducer.cpp healthProducer.cpp healthProducer.h | $(OUTPUT)
	$(CXX) $(CPP_PERF_FLAGS) -o $@ test/test_healthProducer.cpp healthProducer.cpp $(ALLFLAGS)

$(OUTPUT)/testMax9296Prepare : test/test_max9296Prepare.cpp \
                              max9296Prepare.cpp max9296Prepare.h | $(OUTPUT)
	$(CXX) -Wall -Wextra $(CPP_PERF_FLAGS) -pthread -o $@ \
	  test/test_max9296Prepare.cpp max9296Prepare.cpp

$(OUTPUT)/testMax9296Controls : test/test_max9296Controls.cpp \
                               max9296Controls.cpp max9296Controls.h | $(OUTPUT)
	$(CXX) -Wall -Wextra $(CPP_PERF_FLAGS) -o $@ \
	  test/test_max9296Controls.cpp max9296Controls.cpp

$(OUTPUT) $(OBJ) :
	mkdir -p $@

videoBin.o : videoBin.cpp videoBin.h max9296Controls.h g2dCrop.h
	$(CXX) $(CXXFLAGS) -c videoBin.cpp

recordBin.o : recordBin.cpp recordBin.h
	$(CXX) $(CXXFLAGS) -c recordBin.cpp

muxSinkBin.o : muxSinkBin.cpp muxSinkBin.h
	$(CXX) $(CXXFLAGS) -c muxSinkBin.cpp

rtspServerBin.o : rtspServerBin.cpp rtspServerBin.h rtspFrameId.h rtspSync.h
	$(CXX) $(CXXFLAGS) -c rtspServerBin.cpp

rtspSync.o : rtspSync.cpp rtspSync.h util.h
	$(CXX) $(CXXFLAGS) -c rtspSync.cpp

#muxBin.o : muxBin.cpp muxBin.h
#	$(CXX) $(CXXFLAGS) -c muxBin.cpp

testBin.o : testBin.cpp testBin.h
	$(CXX) $(CXXFLAGS) -c testBin.cpp

captureBin.o : captureBin.cpp captureBin.h g2dCrop.h
	$(CXX) $(CXXFLAGS) -c captureBin.cpp

util.o : util.cpp util.h
	$(CXX) $(CXXFLAGS) -c util.cpp

g2dCrop.o : g2dCrop.cpp g2dCrop.h util.h
	$(CXX) $(CXXFLAGS) -c g2dCrop.cpp

parser.o : parser.cpp parser.h cfgjson.h max9296Controls.h
	$(CXX) $(CXXFLAGS) -c parser.cpp

cfgjson.o : cfgjson.cpp cfgjson.h
	$(CXX) $(CXXFLAGS) -c cfgjson.cpp

aes.o : aes.cpp aes.h
	$(CXX) $(CXXFLAGS) -c aes.cpp

tcpServer.o : tcpServer.cpp tcpServer.h
	$(CXX) $(CXXFLAGS) -c tcpServer.cpp

audioBin.o : audioBin.cpp audioBin.h
	$(CXX) $(CXXFLAGS) -c audioBin.cpp

ipc.o : ipc.cpp ipc.h
	$(CXX) $(CXXFLAGS) -c ipc.cpp

encoderBin.o : encoderBin.cpp encoderBin.h encoderStat.h g2dCrop.h
	$(CXX) $(CXXFLAGS) -c encoderBin.cpp

encoderStat.o : encoderStat.cpp encoderStat.h
	$(CXX) $(CXXFLAGS) -c encoderStat.cpp

max9296Prepare.o : max9296Prepare.cpp max9296Prepare.h
	$(CXX) $(CXXFLAGS) -c max9296Prepare.cpp

max9296Controls.o : max9296Controls.cpp max9296Controls.h
	$(CXX) $(CXXFLAGS) -c max9296Controls.cpp

#json_c.o : json_c.cpp json_c.h
#	$(CXX) $(ALLFLAGS) -c json_c.cpp

clean :
	rm -f $(OUTPUT)/*
	rm -f *.o
