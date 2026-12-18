#include "camera_hal.h"
#include "mpp_encoder.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DEFAULT_DEV        "/dev/video34"
#define DEFAULT_WIDTH      1920
#define DEFAULT_HEIGHT     1080
#define DEFAULT_FPS        30
#define DEFAULT_BUF_COUNT  4
#define SKIP_FRAMES        8

static volatile sig_atomic_t g_stop = 0;

static void handle_sigint(int sig) {
    (void)sig;
    g_stop = 1;
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char *argv[]) {
    const char *out_path = (argc > 1) ? argv[1] : "test_mpp.h264";
    int total_frames = (argc > 2) ? atoi(argv[2]) : 150;
    const char *codec_str = (argc > 3) ? argv[3] : "h264";
    int bitrate_mbps = (argc > 4) ? atoi(argv[4]) : 8;

    if (total_frames <= 0 || bitrate_mbps <= 0) {
        fprintf(stderr, "用法: %s [输出文件] [帧数] [h264|h265] [码率Mbps]\n", argv[0]);
        return 1;
    }

    mpp_codec_t codec = MPP_CODEC_H264;
    if (strcmp(codec_str, "h265") == 0 || strcmp(codec_str, "hevc") == 0) {
        codec = MPP_CODEC_H265;
    } else if (strcmp(codec_str, "h264") != 0) {
        fprintf(stderr, "不支持的编码格式: %s (仅支持 h264 或 h265)\n", codec_str);
        return 1;
    }

    signal(SIGINT, handle_sigint);

    camera_config_t cam_cfg = {
        .dev_path = DEFAULT_DEV,
        .width = DEFAULT_WIDTH,
        .height = DEFAULT_HEIGHT,
        .fps = DEFAULT_FPS,
        .buf_count = DEFAULT_BUF_COUNT,
    };

    camera_hal_t cam;
    if (camera_hal_init(&cam, &cam_cfg) < 0) {
        fprintf(stderr, "camera_hal_init 失败\n");
        return 1;
    }
    printf("[CAM] %s 就绪: %dx%d stride=%d fps=%d\n",
           cam_cfg.dev_path, cam.width, cam.height, cam.stride, cam.fps);

    mpp_enc_config_t enc_cfg = {
        .width = cam.width,
        .height = cam.height,
        .fps = cam.fps,
        .bps = bitrate_mbps * 1000 * 1000,
        .gop = cam.fps,
        .codec = codec,
    };

    int force_copy = (getenv("MPP_COPY") && atoi(getenv("MPP_COPY")) != 0);
    int use_dmabuf = (!force_copy && cam.buf_count > 0 && cam.buffers && cam.buffers[0].dmabuf_fd >= 0);
    enc_cfg.ver_stride = use_dmabuf ? cam.height : 0;
    printf("[MPP] 输入模式: %s (ver_stride=%d)\n",
           use_dmabuf ? "DMA-BUF zero-copy" : "CPU memcpy",
           use_dmabuf ? cam.height : ((cam.height + 15) & ~15));
    mpp_encoder_t *enc = mpp_encoder_create(&enc_cfg);
    if (!enc) {
        fprintf(stderr, "mpp_encoder_create 失败\n");
        camera_hal_close(&cam);
        return 1;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        perror("fopen output file failed");
        mpp_encoder_destroy(enc);
        camera_hal_close(&cam);
        return 1;
    }

    /* 先丢弃开流前几帧，等 ISP 曝光/白平衡稳定 */
    for (int i = 0; i < SKIP_FRAMES && !g_stop; i++) {
        camera_frame_t frame;
        if (camera_hal_dqbuf(&cam, &frame, 5000) == 0) {
            camera_hal_qbuf(&cam, &frame);
        }
    }

    size_t total_bytes = 0;
    if (mpp_encoder_write_header(enc, fp, &total_bytes) < 0) {
        fprintf(stderr, "写入编码头(SPS/PPS)失败\n");
        fclose(fp);
        mpp_encoder_destroy(enc);
        camera_hal_close(&cam);
        return 1;
    }

    printf("[MPP] 开始录制 %d 帧 (%s, %d Mbps) -> %s\n",
           total_frames, (codec == MPP_CODEC_H265) ? "H.265" : "H.264",
           bitrate_mbps, out_path);

    int encoded = 0;
    int eos_sent = 0;
    int ret = 0;
    double t_start = now_sec();

    for (int i = 0; i < total_frames && !g_stop; i++) {
        camera_frame_t frame;
        if (camera_hal_dqbuf(&cam, &frame, 5000) < 0) {
            if (errno == EINTR && g_stop) {
                break;
            }
            ret = -1;
            break;
        }

        int is_eos = (i == total_frames - 1) ? 1 : 0;
        int64_t pts_us = (int64_t)i * (1000000LL / cam.fps);
        int enc_rc = (use_dmabuf && frame.dmabuf_fd >= 0)
            ? mpp_encoder_encode_dmabuf(enc, frame.dmabuf_fd, frame.length,
                                        frame.stride, frame.height,
                                        pts_us, is_eos, fp, &total_bytes)
            : mpp_encoder_encode_nv12(enc, (const uint8_t *)frame.data,
                                      frame.bytesused, frame.stride, frame.height,
                                      pts_us, is_eos, fp, &total_bytes);
        camera_hal_qbuf(&cam, &frame);

        if (enc_rc < 0) {
            ret = -1;
            break;
        }
        if (is_eos) {
            eos_sent = 1;
        }
        encoded++;
    }

    if (ret == 0 && encoded > 0 && !eos_sent) {
        mpp_encoder_flush(enc, fp, &total_bytes);
    }

    double elapsed = now_sec() - t_start;
    fflush(fp);
    fclose(fp);
    mpp_encoder_destroy(enc);
    camera_hal_close(&cam);

    if (ret == 0 && encoded > 0 && elapsed > 0.0) {
        double real_fps = (double)encoded / elapsed;
        double avg_mbps = ((double)total_bytes * 8.0) / elapsed / 1e6;
        printf("[DONE] 编码 %d 帧 | 耗时 %.2fs (%.2f fps) | 大小 %.2f MB | 平均码率 %.2f Mbps\n",
               encoded, elapsed, real_fps,
               (double)total_bytes / (1024.0 * 1024.0), avg_mbps);
        return 0;
    }

    fprintf(stderr, "[FAIL] 录制异常结束，已编码 %d 帧\n", encoded);
    return 1;
}
