#ifndef __MPP_ENCODER_H
#define __MPP_ENCODER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    MPP_CODEC_H264 = 0,
    MPP_CODEC_H265 = 1
} mpp_codec_t;

typedef struct {
    int width;
    int height;
    int fps;
    int bps;              /* 目标码率，单位 bps，如 8 * 1000 * 1000 */
    int ver_stride;       /* 0=自动16对齐; DMA-BUF 紧凑 NV12 填 height */
    int gop;              /* 关键帧间隔，0 表示等于 fps */
    mpp_codec_t codec;
} mpp_enc_config_t;

typedef struct mpp_encoder mpp_encoder_t;

mpp_encoder_t *mpp_encoder_create(const mpp_enc_config_t *cfg);
int mpp_encoder_write_header(mpp_encoder_t *enc, FILE *fp, size_t *out_bytes);
int mpp_encoder_encode_nv12(mpp_encoder_t *enc,
                            const uint8_t *src_data,
                            size_t src_size,
                            int src_stride,
                            int src_height,
                            int64_t pts_us,
                            int is_eos,
                            FILE *fp,
                            size_t *out_bytes);
int mpp_encoder_encode_dmabuf(mpp_encoder_t *enc,
                              int dmabuf_fd,
                              size_t buf_size,
                              int src_stride,
                              int src_height,
                              int64_t pts_us,
                              int is_eos,
                              FILE *fp,
                              size_t *out_bytes);
int mpp_encoder_flush(mpp_encoder_t *enc, FILE *fp, size_t *out_bytes);
void mpp_encoder_destroy(mpp_encoder_t *enc);

#endif
