#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "camera.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

#define BUFFER_COUNT 4

static int xioctl(int fd, int request, void *arg) {
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static inline uint8_t clamp_u8(int val) {
    if (val < 0) return 0;
    if (val > 255) return 255;
    return (uint8_t)val;
}

// 将 RK3588 ISP 输出的 NV12 (YUV420SP) 转换为标准 RGB888 像素数组
static uint8_t *nv12_to_rgb888(const uint8_t *nv12, int width, int height, int stride) {
    uint8_t *rgb = (uint8_t *)malloc((size_t)width * height * 3);
    if (!rgb) {
        perror("malloc rgb buffer failed");
        return NULL;
    }

    const uint8_t *y_plane = nv12;
    const uint8_t *uv_plane = nv12 + (size_t)stride * height;

    for (int y = 0; y < height; y++) {
        const uint8_t *y_row = y_plane + (size_t)y * stride;
        const uint8_t *uv_row = uv_plane + (size_t)(y / 2) * stride;
        uint8_t *dst_row = rgb + (size_t)y * width * 3;

        for (int x = 0; x < width; x++) {
            int Y = y_row[x];
            int U = uv_row[(x & ~1)] - 128;
            int V = uv_row[(x & ~1) + 1] - 128;

            dst_row[x * 3 + 0] = clamp_u8((256 * Y + 359 * V) >> 8);           // R
            dst_row[x * 3 + 1] = clamp_u8((256 * Y - 88 * U - 183 * V) >> 8);  // G
            dst_row[x * 3 + 2] = clamp_u8((256 * Y + 454 * U) >> 8);           // B
        }
    }
    return rgb;
}

int camera_init(v4l2_camera_t *cam, const char *dev_path, int width, int height) {
    memset(cam, 0, sizeof(v4l2_camera_t));
    cam->fd = open(dev_path, O_RDWR | O_NONBLOCK);
    if (cam->fd < 0) {
        perror("open camera device failed");
        return -1;
    }

    struct v4l2_capability cap;
    if (xioctl(cam->fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP failed");
        close(cam->fd);
        return -1;
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;

    if (xioctl(cam->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT failed");
        close(cam->fd);
        return -1;
    }

    cam->width = fmt.fmt.pix_mp.width;
    cam->height = fmt.fmt.pix_mp.height;
    cam->stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (cam->stride <= 0) cam->stride = cam->width;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = BUFFER_COUNT;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(cam->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS failed");
        close(cam->fd);
        return -1;
    }

    cam->buf_count = req.count;
    cam->buffers = (cam_buffer_t *)calloc(req.count, sizeof(cam_buffer_t));
    if (!cam->buffers) {
        close(cam->fd);
        return -1;
    }

    for (unsigned int i = 0; i < req.count; i++) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));

        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        buf.m.planes = planes;
        buf.length = 1;

        if (xioctl(cam->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF failed");
            return -1;
        }

        cam->buffers[i].length = buf.m.planes[0].length;
        cam->buffers[i].start = mmap(NULL, cam->buffers[i].length,
                                     PROT_READ | PROT_WRITE, MAP_SHARED,
                                     cam->fd, buf.m.planes[0].m.mem_offset);
        if (cam->buffers[i].start == MAP_FAILED) {
            perror("mmap failed");
            return -1;
        }

        if (xioctl(cam->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF failed");
            return -1;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(cam->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON failed");
        return -1;
    }

    return 0;
}

static int capture_frame_internal(v4l2_camera_t *cam, const char *filename,
                                  int is_png, int quality, int skip_frames) {
    for (int f = 0; f <= skip_frames; f++) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(cam->fd, &fds);

        struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
        int r = select(cam->fd + 1, &fds, NULL, NULL, &tv);
        if (r <= 0) {
            fprintf(stderr, "等待摄像头出帧超时，请先运行 ./init_cam.sh 初始化链路\n");
            return -1;
        }

        struct v4l2_buffer buf;
        struct v4l2_plane planes[VIDEO_MAX_PLANES];
        memset(&buf, 0, sizeof(buf));
        memset(planes, 0, sizeof(planes));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.m.planes = planes;
        buf.length = 1;

        if (xioctl(cam->fd, VIDIOC_DQBUF, &buf) < 0) {
            perror("VIDIOC_DQBUF failed");
            return -1;
        }

        int ret = 0;
        if (f == skip_frames) {
            uint8_t *rgb = nv12_to_rgb888((const uint8_t *)cam->buffers[buf.index].start,
                                          cam->width, cam->height, cam->stride);
            if (!rgb) {
                ret = -1;
            } else {
                int ok = is_png
                    ? stbi_write_png(filename, cam->width, cam->height, 3, rgb, cam->width * 3)
                    : stbi_write_jpg(filename, cam->width, cam->height, 3, rgb, quality);
                free(rgb);
                if (!ok) {
                    fprintf(stderr, "编码保存图片 %s 失败\n", filename);
                    ret = -1;
                }
            }
        }

        if (xioctl(cam->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF re-queue failed");
        }

        if (f == skip_frames) return ret;
    }
    return -1;
}

int camera_capture_jpg(v4l2_camera_t *cam, const char *jpg_path, int quality, int skip_frames) {
    return capture_frame_internal(cam, jpg_path, 0, quality, skip_frames);
}

int camera_capture_png(v4l2_camera_t *cam, const char *png_path, int skip_frames) {
    return capture_frame_internal(cam, png_path, 1, 0, skip_frames);
}

void camera_close(v4l2_camera_t *cam) {
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(cam->fd, VIDIOC_STREAMOFF, &type);

    if (cam->buffers) {
        for (unsigned int i = 0; i < cam->buf_count; i++) {
            if (cam->buffers[i].start && cam->buffers[i].start != MAP_FAILED) {
                munmap(cam->buffers[i].start, cam->buffers[i].length);
            }
        }
        free(cam->buffers);
        cam->buffers = NULL;
    }
    if (cam->fd >= 0) {
        close(cam->fd);
        cam->fd = -1;
    }
}
