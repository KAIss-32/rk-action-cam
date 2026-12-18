#include "mpp_encoder.h"

#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cfg.h>
#include <stdlib.h>
#include <string.h>

#ifndef MPP_ALIGN
#define MPP_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#endif

struct mpp_encoder {
    MppCtx ctx;
    MppApi *mpi;
    MppEncCfg cfg;
    MppBufferGroup buf_grp;
    MppBuffer frm_buf;
    MppBuffer pkt_buf;
    MppCodingType coding_type;

    int width;
    int height;
    int hor_stride;
    int ver_stride;
    int fps;
    int bps;
    int gop;
    int eos_sent;

    struct {
        int fd;
        size_t size;
        MppBuffer buf;
    } ext_bufs[16];
    int ext_buf_count;
};

static int copy_nv12_to_mpp_buf(const mpp_encoder_t *enc,
                                const uint8_t *src_data,
                                size_t src_size,
                                int src_stride,
                                int src_height) {
    if (!src_data || src_height < enc->height || src_stride < enc->width) {
        fprintf(stderr, "invalid NV12 input geometry: stride=%d height=%d\n",
                src_stride, src_height);
        return -1;
    }

    size_t min_bytes = (size_t)src_stride * (size_t)(src_height + enc->height / 2);
    if (src_size < min_bytes) {
        fprintf(stderr, "NV12 buffer too small: got %zu, need %zu\n",
                src_size, min_bytes);
        return -1;
    }

    uint8_t *dst_base = (uint8_t *)mpp_buffer_get_ptr(enc->frm_buf);
    if (!dst_base) {
        fprintf(stderr, "mpp_buffer_get_ptr failed\n");
        return -1;
    }

    if (src_stride == enc->hor_stride && src_height == enc->ver_stride) {
        memcpy(dst_base, src_data, (size_t)enc->hor_stride * (size_t)enc->ver_stride * 3 / 2);
        return 0;
    }

    /* 分平面按行拷贝，防止 V4L2 紧排的 UV 平面在 MPP 16 字节对齐后发生错位 */
    const uint8_t *src_y = src_data;
    const uint8_t *src_uv = src_data + (size_t)src_stride * (size_t)src_height;
    uint8_t *dst_y = dst_base;
    uint8_t *dst_uv = dst_base + (size_t)enc->hor_stride * (size_t)enc->ver_stride;

    for (int y = 0; y < enc->height; y++) {
        memcpy(dst_y + (size_t)y * (size_t)enc->hor_stride,
               src_y + (size_t)y * (size_t)src_stride,
               (size_t)enc->width);
    }
    for (int y = 0; y < enc->height / 2; y++) {
        memcpy(dst_uv + (size_t)y * (size_t)enc->hor_stride,
               src_uv + (size_t)y * (size_t)src_stride,
               (size_t)enc->width);
    }
    return 0;
}

static int drain_packets(mpp_encoder_t *enc, int wait_eos, FILE *fp, size_t *out_bytes) {
    int got = 0;
    int got_eos = 0;
    int loops = 0;
    RK_U32 eoi = 1;

    do {
        if (++loops > 32) {
            fprintf(stderr, "drain_packets: too many iterations\n");
            break;
        }

        MppPacket packet = NULL;
        MPP_RET ret = enc->mpi->encode_get_packet(enc->ctx, &packet);
        if (ret != MPP_OK || !packet) {
            if (got > 0) {
                return 0;
            }
            fprintf(stderr, "encode_get_packet failed: ret=%d\n", ret);
            return -1;
        }

        void *pos = mpp_packet_get_pos(packet);
        size_t len = mpp_packet_get_length(packet);
        if (len > 0 && fp) {
            if (fwrite(pos, 1, len, fp) != len) {
                perror("fwrite encoded packet failed");
                mpp_packet_deinit(&packet);
                return -1;
            }
            if (out_bytes) {
                *out_bytes += len;
            }
        }

        if (mpp_packet_is_partition(packet)) {
            eoi = mpp_packet_is_eoi(packet);
        } else {
            eoi = 1;
        }
        if (mpp_packet_get_eos(packet)) {
            got_eos = 1;
        }

        got++;
        mpp_packet_deinit(&packet);
    } while (!eoi || (wait_eos && !got_eos));

    return 0;
}

mpp_encoder_t *mpp_encoder_create(const mpp_enc_config_t *cfg) {
    if (!cfg || cfg->width <= 0 || cfg->height <= 0 || cfg->fps <= 0 || cfg->bps <= 0) {
        fprintf(stderr, "mpp_encoder_create: invalid config\n");
        return NULL;
    }

    mpp_encoder_t *enc = (mpp_encoder_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        perror("calloc mpp_encoder failed");
        return NULL;
    }

    enc->width = cfg->width;
    enc->height = cfg->height;
    enc->hor_stride = MPP_ALIGN(cfg->width, 16);
    enc->ver_stride = (cfg->ver_stride > 0) ? cfg->ver_stride : MPP_ALIGN(cfg->height, 16);
    enc->fps = cfg->fps;
    enc->bps = cfg->bps;
    enc->gop = cfg->gop > 0 ? cfg->gop : cfg->fps;
    enc->coding_type = (cfg->codec == MPP_CODEC_H265)
                           ? MPP_VIDEO_CodingHEVC
                           : MPP_VIDEO_CodingAVC;

    MPP_RET ret = mpp_buffer_group_get_internal(&enc->buf_grp, MPP_BUFFER_TYPE_DRM);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_buffer_group_get_internal(DRM) failed: %d\n", ret);
        goto err;
    }

    size_t pkt_buf_size = (size_t)enc->width * (size_t)enc->height;

    ret = mpp_buffer_get(enc->buf_grp, &enc->pkt_buf, pkt_buf_size);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_buffer_get(pkt_buf) failed: %d\n", ret);
        goto err;
    }

    ret = mpp_create(&enc->ctx, &enc->mpi);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_create failed: %d\n", ret);
        goto err;
    }

    RK_S64 timeout = 500;
    ret = enc->mpi->control(enc->ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);
    if (ret != MPP_OK) {
        fprintf(stderr, "[WARN] MPP_SET_OUTPUT_TIMEOUT failed: %d\n", ret);
    }

    ret = mpp_init(enc->ctx, MPP_CTX_ENC, enc->coding_type);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_init failed: %d\n", ret);
        goto err;
    }

    ret = mpp_enc_cfg_init(&enc->cfg);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_enc_cfg_init failed: %d\n", ret);
        goto err;
    }
    ret = enc->mpi->control(enc->ctx, MPP_ENC_GET_CFG, enc->cfg);
    if (ret != MPP_OK) {
        fprintf(stderr, "MPP_ENC_GET_CFG failed: %d\n", ret);
        goto err;
    }

    RK_S32 bps_max = (RK_S32)((int64_t)enc->bps * 17 / 16);
    RK_S32 bps_min = (RK_S32)((int64_t)enc->bps * 15 / 16);

    mpp_enc_cfg_set_s32(enc->cfg, "prep:width", enc->width);
    mpp_enc_cfg_set_s32(enc->cfg, "prep:height", enc->height);
    mpp_enc_cfg_set_s32(enc->cfg, "prep:hor_stride", enc->hor_stride);
    mpp_enc_cfg_set_s32(enc->cfg, "prep:ver_stride", enc->ver_stride);
    mpp_enc_cfg_set_s32(enc->cfg, "prep:format", MPP_FMT_YUV420SP);

    mpp_enc_cfg_set_s32(enc->cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:bps_target", enc->bps);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:bps_max", bps_max);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:bps_min", bps_min);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:fps_in_num", enc->fps);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:fps_in_denorm", 1);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:fps_out_num", enc->fps);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:fps_out_denorm", 1);
    mpp_enc_cfg_set_s32(enc->cfg, "rc:gop", enc->gop);

    mpp_enc_cfg_set_s32(enc->cfg, "codec:type", enc->coding_type);
    if (enc->coding_type == MPP_VIDEO_CodingAVC) {
        mpp_enc_cfg_set_s32(enc->cfg, "h264:profile", 100);
        mpp_enc_cfg_set_s32(enc->cfg, "h264:level", 40);
        mpp_enc_cfg_set_s32(enc->cfg, "h264:cabac_en", 1);
        mpp_enc_cfg_set_s32(enc->cfg, "h264:cabac_idc", 0);
        mpp_enc_cfg_set_s32(enc->cfg, "h264:trans8x8", 1);
    }

    ret = enc->mpi->control(enc->ctx, MPP_ENC_SET_CFG, enc->cfg);
    if (ret != MPP_OK) {
        fprintf(stderr, "MPP_ENC_SET_CFG failed: %d\n", ret);
        goto err;
    }

    RK_S32 act_hs = 0, act_vs = 0;
    if (enc->mpi->control(enc->ctx, MPP_ENC_GET_CFG, enc->cfg) == MPP_OK) {
        mpp_enc_cfg_get_s32(enc->cfg, "prep:hor_stride", &act_hs);
        mpp_enc_cfg_get_s32(enc->cfg, "prep:ver_stride", &act_vs);
        fprintf(stderr, "[MPP] stride cfg: req=%dx%d actual=%dx%d\n",
                enc->hor_stride, enc->ver_stride, act_hs, act_vs);
    }

    MppEncHeaderMode header_mode = MPP_ENC_HEADER_MODE_EACH_IDR;
    ret = enc->mpi->control(enc->ctx, MPP_ENC_SET_HEADER_MODE, &header_mode);
    if (ret != MPP_OK) {
        fprintf(stderr, "[WARN] MPP_ENC_SET_HEADER_MODE failed: %d\n", ret);
    }

    return enc;

err:
    mpp_encoder_destroy(enc);
    return NULL;
}

int mpp_encoder_write_header(mpp_encoder_t *enc, FILE *fp, size_t *out_bytes) {
    if (!enc || !fp) {
        return -1;
    }

    MppPacket packet = NULL;
    mpp_packet_init_with_buffer(&packet, enc->pkt_buf);
    mpp_packet_set_length(packet, 0);

    MPP_RET ret = enc->mpi->control(enc->ctx, MPP_ENC_GET_HDR_SYNC, packet);
    if (ret != MPP_OK) {
        fprintf(stderr, "MPP_ENC_GET_HDR_SYNC failed: %d\n", ret);
        mpp_packet_deinit(&packet);
        return -1;
    }

    void *pos = mpp_packet_get_pos(packet);
    size_t len = mpp_packet_get_length(packet);
    if (len > 0) {
        if (fwrite(pos, 1, len, fp) != len) {
            perror("fwrite header failed");
            mpp_packet_deinit(&packet);
            return -1;
        }
        if (out_bytes) {
            *out_bytes += len;
        }
    }

    mpp_packet_deinit(&packet);
    return 0;
}

static MppBuffer get_or_import_dmabuf(mpp_encoder_t *enc, int fd, size_t size) {
    for (int i = 0; i < enc->ext_buf_count; i++) {
        if (enc->ext_bufs[i].fd == fd && enc->ext_bufs[i].size == size) {
            return enc->ext_bufs[i].buf;
        }
    }
    if (enc->ext_buf_count >= 16) {
        fprintf(stderr, "too many imported DMA-BUFs\n");
        return NULL;
    }

    MppBufferInfo info;
    memset(&info, 0, sizeof(info));
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.size = size;
    info.fd = fd;

    MppBuffer buf = NULL;
    MPP_RET ret = mpp_buffer_import(&buf, &info);
    if (ret != MPP_OK || !buf) {
        fprintf(stderr, "mpp_buffer_import(fd=%d, size=%zu) failed: %d\n", fd, size, ret);
        return NULL;
    }

    enc->ext_bufs[enc->ext_buf_count].fd = fd;
    enc->ext_bufs[enc->ext_buf_count].size = size;
    enc->ext_bufs[enc->ext_buf_count].buf = buf;
    enc->ext_buf_count++;
    return buf;
}

static int submit_mpp_frame(mpp_encoder_t *enc, MppBuffer buf, int64_t pts_us,
                            int is_eos, FILE *fp, size_t *out_bytes) {
    MppFrame frame = NULL;
    MPP_RET ret = mpp_frame_init(&frame);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_frame_init failed: %d\n", ret);
        return -1;
    }

    mpp_frame_set_width(frame, enc->width);
    mpp_frame_set_height(frame, enc->height);
    mpp_frame_set_hor_stride(frame, enc->hor_stride);
    mpp_frame_set_ver_stride(frame, enc->ver_stride);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_eos(frame, is_eos ? 1 : 0);
    mpp_frame_set_pts(frame, pts_us);
    mpp_frame_set_buffer(frame, buf);

    ret = enc->mpi->encode_put_frame(enc->ctx, frame);
    mpp_frame_deinit(&frame);
    if (ret != MPP_OK) {
        fprintf(stderr, "encode_put_frame failed: %d\n", ret);
        return -1;
    }

    if (is_eos) {
        enc->eos_sent = 1;
    }
    return drain_packets(enc, is_eos ? 1 : 0, fp, out_bytes);
}

static int ensure_frm_buf(mpp_encoder_t *enc) {
    if (enc->frm_buf) {
        return 0;
    }
    size_t frm_buf_size = (size_t)MPP_ALIGN(enc->hor_stride, 64) *
                          (size_t)MPP_ALIGN(enc->ver_stride, 64) * 3 / 2;
    MPP_RET ret = mpp_buffer_get(enc->buf_grp, &enc->frm_buf, frm_buf_size);
    if (ret != MPP_OK) {
        fprintf(stderr, "mpp_buffer_get(frm_buf) failed: %d\n", ret);
        return -1;
    }
    memset(mpp_buffer_get_ptr(enc->frm_buf), 0, mpp_buffer_get_size(enc->frm_buf));
    return 0;
}

int mpp_encoder_encode_nv12(mpp_encoder_t *enc,
                            const uint8_t *src_data,
                            size_t src_size,
                            int src_stride,
                            int src_height,
                            int64_t pts_us,
                            int is_eos,
                            FILE *fp,
                            size_t *out_bytes) {
    if (!enc || !fp) {
        return -1;
    }
    if (ensure_frm_buf(enc) < 0) {
        return -1;
    }
    if (copy_nv12_to_mpp_buf(enc, src_data, src_size, src_stride, src_height) < 0) {
        return -1;
    }
    return submit_mpp_frame(enc, enc->frm_buf, pts_us, is_eos, fp, out_bytes);
}

int mpp_encoder_encode_dmabuf(mpp_encoder_t *enc,
                              int dmabuf_fd,
                              size_t buf_size,
                              int src_stride,
                              int src_height,
                              int64_t pts_us,
                              int is_eos,
                              FILE *fp,
                              size_t *out_bytes) {
    if (!enc || !fp || dmabuf_fd < 0) {
        return -1;
    }
    size_t needed = (size_t)enc->hor_stride * (size_t)enc->ver_stride * 3 / 2;
    if (src_stride != enc->hor_stride || src_height != enc->ver_stride || buf_size < needed) {
        fprintf(stderr, "dmabuf layout mismatch: src=%dx%d size=%zu enc=%dx%d need=%zu\n",
                src_stride, src_height, buf_size, enc->hor_stride, enc->ver_stride, needed);
        return -1;
    }
    MppBuffer buf = get_or_import_dmabuf(enc, dmabuf_fd, buf_size);
    if (!buf) {
        return -1;
    }
    return submit_mpp_frame(enc, buf, pts_us, is_eos, fp, out_bytes);
}

int mpp_encoder_flush(mpp_encoder_t *enc, FILE *fp, size_t *out_bytes) {
    if (!enc || !fp || enc->eos_sent) {
        return 0;
    }

    MppFrame frame = NULL;
    MPP_RET ret = mpp_frame_init(&frame);
    if (ret != MPP_OK) {
        return -1;
    }

    mpp_frame_set_eos(frame, 1);
    mpp_frame_set_buffer(frame, NULL);

    ret = enc->mpi->encode_put_frame(enc->ctx, frame);
    mpp_frame_deinit(&frame);
    if (ret != MPP_OK) {
        fprintf(stderr, "flush encode_put_frame failed: %d\n", ret);
        return -1;
    }

    enc->eos_sent = 1;
    return drain_packets(enc, 1, fp, out_bytes);
}

void mpp_encoder_destroy(mpp_encoder_t *enc) {
    if (!enc) {
        return;
    }

    if (enc->ctx) {
        if (enc->mpi) {
            enc->mpi->reset(enc->ctx);
        }
        mpp_destroy(enc->ctx);
        enc->ctx = NULL;
        enc->mpi = NULL;
    }
    if (enc->cfg) {
        mpp_enc_cfg_deinit(enc->cfg);
        enc->cfg = NULL;
    }
    if (enc->frm_buf) {
        mpp_buffer_put(enc->frm_buf);
        enc->frm_buf = NULL;
    }
    if (enc->pkt_buf) {
        mpp_buffer_put(enc->pkt_buf);
        enc->pkt_buf = NULL;
    }
    for (int i = 0; i < enc->ext_buf_count; i++) {
        if (enc->ext_bufs[i].buf) {
            mpp_buffer_put(enc->ext_bufs[i].buf);
            enc->ext_bufs[i].buf = NULL;
        }
    }
    enc->ext_buf_count = 0;
    if (enc->buf_grp) {
        mpp_buffer_group_put(enc->buf_grp);
        enc->buf_grp = NULL;
    }
    free(enc);
}
