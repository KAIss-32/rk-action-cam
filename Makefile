CC         := gcc
CFLAGS     := -Wall -Wextra -g -O2
MPP_CFLAGS := $(shell pkg-config --cflags rockchip_mpp 2>/dev/null)
MPP_LIBS   := $(shell pkg-config --libs rockchip_mpp 2>/dev/null)
ifeq ($(strip $(MPP_LIBS)),)
MPP_LIBS   := -lrockchip_mpp
endif

STAGE1_SRC := src/stage1_v4l2/main.c src/stage1_v4l2/camera.c
STAGE2_SRC := src/stage2_mpp/main.c src/stage2_mpp/mpp_encoder.c hal/camera_hal.c

.PHONY: all stage1 stage2 clean

all: stage2

stage1: camera_app

stage2: mpp_rec

camera_app: $(STAGE1_SRC)
	$(CC) $(CFLAGS) -Ithird_party $^ -o $@ -lm

mpp_rec: $(STAGE2_SRC)
	$(CC) $(CFLAGS) -Ihal -Isrc/stage2_mpp $(MPP_CFLAGS) $^ -o $@ $(MPP_LIBS)

clean:
	rm -f camera_app mpp_rec
