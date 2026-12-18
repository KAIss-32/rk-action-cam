#include "camera_hal.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long request, void *arg) {
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

int camera_hal_init(camera_hal_t *cam, const camera_config_t *cfg) {
    if (!cam || !cfg || !cfg->dev_path || cfg->width <= 0 || cfg->height <= 0) {
        fprintf(stderr, "camera_hal_init: invalid config\n");
        return -1;
    }

    memset(cam, 0, sizeof(*cam));
    cam->fd = -1;

    cam->fd = open(cfg->dev_path, O_RDWR | O_NONBLOCK);
    if (cam->fd < 0) {
        perror("open camera device failed");
        return -1;
    }

    struct v4l2_capability cap;
    if (xioctl(cam->fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP failed");
        goto err;
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = (uint32_t)cfg->width;
    fmt.fmt.pix_mp.height = (uint32_t)cfg->height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;

    if (xioctl(cam->fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT failed");
        goto err;
    }

    cam->width = (int)fmt.fmt.pix_mp.width;
    cam->height = (int)fmt.fmt.pix_mp.height;
    cam->stride = (int)fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (cam->stride <= 0) {
        cam->stride = cam->width;
    }

    if (cfg->fps > 0) {
        struct v4l2_streamparm parm;
        memset(&parm, 0, sizeof(parm));
        parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        parm.parm.capture.timeperframe.numerator = 1;
        parm.parm.capture.timeperframe.denominator = (uint32_t)cfg->fps;
        if (xioctl(cam->fd, VIDIOC_S_PARM, &parm) < 0) {
            fprintf(stderr, "[WARN] VIDIOC_S_PARM (%dfps) unsupported, keep sensor fps\n",
                    cfg->fps);
        }
        cam->fps = cfg->fps;
    } else {
        cam->fps = 30;
    }

    unsigned int req_count = cfg->buf_count > 0 ? cfg->buf_count : 4;
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = req_count;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(cam->fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS failed");
        goto err;
    }
    if (req.count < 2) {
        fprintf(stderr, "insufficient V4L2 buffers: %u\n", req.count);
        goto err;
    }

    cam->buf_count = req.count;
    cam->buffers = (camera_buf_t *)calloc(req.count, sizeof(camera_buf_t));
    if (!cam->buffers) {
        perror("calloc camera buffers failed");
        goto err;
    }
    for (unsigned int i = 0; i < req.count; i++) {
        cam->buffers[i].dmabuf_fd = -1;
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
            goto err;
        }

        cam->buffers[i].length = buf.m.planes[0].length;
        cam->buffers[i].start = mmap(NULL, cam->buffers[i].length,
                                     PROT_READ | PROT_WRITE, MAP_SHARED,
                                     cam->fd, buf.m.planes[0].m.mem_offset);
        if (cam->buffers[i].start == MAP_FAILED) {
            perror("mmap failed");
            goto err;
        }

        struct v4l2_exportbuffer exp;
        memset(&exp, 0, sizeof(exp));
        exp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        exp.index = i;
        exp.plane = 0;
        exp.flags = O_CLOEXEC | O_RDWR;
        if (xioctl(cam->fd, VIDIOC_EXPBUF, &exp) == 0) {
            cam->buffers[i].dmabuf_fd = exp.fd;
        } else {
            fprintf(stderr, "[WARN] VIDIOC_EXPBUF buf[%u] failed: %s\n", i, strerror(errno));
            cam->buffers[i].dmabuf_fd = -1;
        }

        if (xioctl(cam->fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF failed");
            goto err;
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(cam->fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON failed");
        goto err;
    }
    cam->streaming = 1;

    return 0;

err:
    camera_hal_close(cam);
    return -1;
}

int camera_hal_dqbuf(camera_hal_t *cam, camera_frame_t *frame, int timeout_ms) {
    if (!cam || !frame || cam->fd < 0) {
        return -1;
    }

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(cam->fd, &fds);

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    int r = select(cam->fd + 1, &fds, NULL, NULL, timeout_ms >= 0 ? &tv : NULL);
    if (r < 0) {
        return -1;
    }
    if (r == 0) {
        fprintf(stderr, "等待摄像头出帧超时，请确认已运行 ./scripts/init_cam.sh\n");
        errno = ETIMEDOUT;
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

    frame->index = buf.index;
    frame->data = cam->buffers[buf.index].start;
    frame->length = cam->buffers[buf.index].length;
    frame->dmabuf_fd = cam->buffers[buf.index].dmabuf_fd;
    frame->bytesused = buf.m.planes[0].bytesused > 0
                           ? buf.m.planes[0].bytesused
                           : buf.m.planes[0].length;
    frame->width = cam->width;
    frame->height = cam->height;
    frame->stride = cam->stride;
    frame->timestamp_us = (uint64_t)buf.timestamp.tv_sec * 1000000ULL +
                          (uint64_t)buf.timestamp.tv_usec;
    return 0;
}

int camera_hal_qbuf(camera_hal_t *cam, const camera_frame_t *frame) {
    if (!cam || !frame || cam->fd < 0 || frame->index >= cam->buf_count) {
        return -1;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[VIDEO_MAX_PLANES];
    memset(&buf, 0, sizeof(buf));
    memset(planes, 0, sizeof(planes));

    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = frame->index;
    buf.m.planes = planes;
    buf.length = 1;

    if (xioctl(cam->fd, VIDIOC_QBUF, &buf) < 0) {
        perror("VIDIOC_QBUF re-queue failed");
        return -1;
    }
    return 0;
}

void camera_hal_close(camera_hal_t *cam) {
    if (!cam) {
        return;
    }

    if (cam->fd >= 0 && cam->streaming) {
        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(cam->fd, VIDIOC_STREAMOFF, &type);
        cam->streaming = 0;
    }

    if (cam->buffers) {
        for (unsigned int i = 0; i < cam->buf_count; i++) {
            if (cam->buffers[i].start && cam->buffers[i].start != MAP_FAILED) {
                munmap(cam->buffers[i].start, cam->buffers[i].length);
            }
            if (cam->buffers[i].dmabuf_fd >= 0) {
                close(cam->buffers[i].dmabuf_fd);
                cam->buffers[i].dmabuf_fd = -1;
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
