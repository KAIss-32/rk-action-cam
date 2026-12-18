#include "camera.h"
#include <stdio.h>

#define DEVICE_PATH "/dev/video34"
#define IMG_WIDTH   1920
#define IMG_HEIGHT  1080
#define JPG_QUALITY 90
#define SKIP_FRAMES 45

int main(int argc, char *argv[]) {
    const char *out_file = (argc > 1) ? argv[1] : "output.jpg";
    v4l2_camera_t cam;

    printf("正在打开摄像头 %s ...\n", DEVICE_PATH);
    if (camera_init(&cam, DEVICE_PATH, IMG_WIDTH, IMG_HEIGHT) < 0) {
        fprintf(stderr, "摄像头初始化失败！请确认已执行 ./init_cam.sh\n");
        return 1;
    }
    printf("采集参数就绪: %dx%d (stride=%d, NV12)\n", cam.width, cam.height, cam.stride);

    printf("正在抓拍并编码为 JPEG (画质=%d) ...\n", JPG_QUALITY);
    if (camera_capture_jpg(&cam, out_file, JPG_QUALITY, SKIP_FRAMES) == 0) {
        printf("拍照成功！照片已保存至: %s\n", out_file);
    } else {
        fprintf(stderr, "拍照失败！\n");
    }

    camera_close(&cam);
    return 0;
}
