#ifndef __CAMERA_H
#define __CAMERA_H

#include <stddef.h>

typedef struct {
    void *start;
    size_t length;
} cam_buffer_t;

typedef struct {
    int fd;
    int width;
    int height;
    int stride;
    unsigned int buf_count;
    cam_buffer_t *buffers;
} v4l2_camera_t;

/**
 * @brief 初始化 V4L2 多平面摄像头 (/dev/video34, NV12)
 */
int camera_init(v4l2_camera_t *cam, const char *dev_path, int width, int height);

/**
 * @brief 抓拍一帧画面并保存为 JPEG 图片
 * @param quality 压缩画质 (1~100，推荐 90)
 * @param skip_frames 跳过开流前几帧不稳定画面 (推荐 8)
 */
int camera_capture_jpg(v4l2_camera_t *cam, const char *jpg_path, int quality, int skip_frames);

/**
 * @brief 抓拍一帧画面并保存为无损 PNG 图片
 */
int camera_capture_png(v4l2_camera_t *cam, const char *png_path, int skip_frames);

/**
 * @brief 停止视频流并释放内存映射与设备句柄
 */
void camera_close(v4l2_camera_t *cam);

#endif
