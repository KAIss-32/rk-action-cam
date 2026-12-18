#ifndef __CAMERA_HAL_H
#define __CAMERA_HAL_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *dev_path;    /* 如 "/dev/video34" */
    int width;               /* 如 1920 */
    int height;              /* 如 1080 */
    int fps;                 /* 如 30，填 0 表示沿用驱动默认 */
    unsigned int buf_count;  /* 推荐 4 */
} camera_config_t;

typedef struct {
    void *start;
    size_t length;
    int dmabuf_fd;
} camera_buf_t;

typedef struct {
    int fd;
    int width;
    int height;
    int stride;
    int fps;
    int streaming;
    unsigned int buf_count;
    camera_buf_t *buffers;
} camera_hal_t;

typedef struct {
    void *data;
    size_t bytesused;
    size_t length;
    int dmabuf_fd;
    unsigned int index;
    int width;
    int height;
    int stride;
    uint64_t timestamp_us;
} camera_frame_t;

int camera_hal_init(camera_hal_t *cam, const camera_config_t *cfg);
int camera_hal_dqbuf(camera_hal_t *cam, camera_frame_t *frame, int timeout_ms);
int camera_hal_qbuf(camera_hal_t *cam, const camera_frame_t *frame);
void camera_hal_close(camera_hal_t *cam);

#endif
