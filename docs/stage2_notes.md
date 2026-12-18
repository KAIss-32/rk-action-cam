# Stage 2 学习与调试记录：camera_hal 拆分 + MPP 零拷贝硬编

这一阶段的目标是把 Stage 1 里的采图逻辑拆成方便跨板移植的硬件抽象层，再接上瑞芯微 MPP 硬件编码器，把 IMX415 的 1080P `NV12` 实时压成 `.h264` / `.h265` 裸流。

## 本阶段提交脉络

- `640378f`：拆分 `hal/camera_hal.{h,c}`，跑通 MPP H.264 / H.265 1080P 硬件编码（CPU `memcpy` 模式）
- `b00fbb1`：接入 `VIDIOC_EXPBUF` + `MPP_BUFFER_TYPE_EXT_DMA`，实现 DMA-BUF 零拷贝硬编
- `f3724ef`（tag: `v0.2-stage2`）：`mpp_encoder` 的 `frm_buf` 改成按需分配，省掉零拷贝模式下闲置的 DRM 缓冲

## 一、把 V4L2 封装进 `hal/camera_hal`

为了以后迁到 RK3566 等其他板卡时不改动上层录像逻辑，把设备节点、分辨率、帧率和缓冲区数量都收进了配置结构体里：

- `camera_config_t`：启动参数（`dev_path`、`width`、`height`、`fps`、`buf_count`）
- `camera_buf_t`：缓冲槽记录（`start`、`length`、`dmabuf_fd`）
- `camera_frame_t`：每取一帧返回给上层的信息（`data`、`bytesused`、`length`、`dmabuf_fd`、`index`、`width`、`height`、`stride`、`timestamp_us`）
- 四个对外接口：`camera_hal_init` / `camera_hal_dqbuf` / `camera_hal_qbuf` / `camera_hal_close`

使用规矩很简单：`dqbuf` 取走一帧用完后必须用 `qbuf` 归还，不然 4 个环形缓冲槽很快就会用空。

## 二、MPP 零拷贝思路与关键验证

最开始跑通硬编走的是 CPU 搬运：V4L2 `mmap` 拿指针 → CPU `memcpy` 把每帧约 3 MB 的 NV12 逐行拷进 MPP 自己申请的 DRM 缓冲（按 16 对齐到 1920×1088）。

改造成零拷贝后，少掉了一整趟 CPU 搬运：

1. `camera_hal_init()` 里多调一次 `VIDIOC_EXPBUF`，为每块 V4L2 缓冲导出一份 `dmabuf_fd`（相当于内核物理内存的“取件码”），关闭相机时统一 `close`。
2. `mpp_encoder.c` 新增 `mpp_encoder_encode_dmabuf()`，用 `mpp_buffer_import()`（类型 `MPP_BUFFER_TYPE_EXT_DMA`）把 `dmabuf_fd` 导入 MPP 并缓存在 `ext_bufs[16]` 里，4 块缓冲只需要导入 4 次。
3. 因为 `1080` 并非 `16` 的倍数，接完 `EXT_DMA` 后专门用 `MPP_ENC_GET_CFG` + `mpp_enc_cfg_get_s32` 回读确认实际生效的 `prep:hor_stride` / `prep:ver_stride` 为 `1920x1080`（没有被底层暗改回 `1088`），同时检查 `dmesg` 无 IOMMU 越界或 page fault 报错。
4. 拉回电脑用播放器检查高对比度边缘和画面底部，确认没有色度上下错位、溢色或底部杂线。
5. `main.c` 保留环境变量 `MPP_COPY=1` 开关，不加时默认走 DMA-BUF 零拷贝，加上就切回 `memcpy` 方便做对照。

### `frm_buf` 按需分配优化（`f3724ef`）

切到零拷贝之后，`mpp_encoder_create()` 里原本预分配并 `memset` 清零的 `enc->frm_buf`（1920×1088×1.5 = 3,133,440 字节，约 3.0 MB）在正常路径里用不到。这一步把申请逻辑挪进 `ensure_frm_buf()`，只在真正调用 `mpp_encoder_encode_nv12()` 时才申请，兼容 `MPP_COPY=1` 或回退拷贝，同时省掉零拷贝启动时的冗余 DRM 内存和清零开销。

## 三、150 帧 1080P 性能对比（`b00fbb1` 实测）

| 模式（150 帧 1080P） | 纯编码耗时 / 帧率 | user | sys | 总 CPU（折算单核） | real | 输出大小 / 平均码率 |
| --- | --- | --- | --- | --- | --- | --- |
| CPU memcpy（H.264 8M，写 `/tmp/`） | 5.01s / 29.95 fps | 0.447s | 0.458s | 0.905s（~18.1%） | 5.476s | 4.57 MB / 7.65 Mbps |
| DMA-BUF 零拷贝（H.264 8M，写当前目录） | 5.01s / 29.96 fps | 0.092s | 0.406s | 0.498s（~9.9%） | 6.011s | 4.65 MB / 7.80 Mbps |
| DMA-BUF 零拷贝（H.265 6M，写当前目录） | 5.00s / 29.97 fps | 0.057s | 0.420s | 0.477s（~9.5%） | 6.020s | 3.42 MB / 5.73 Mbps |

几点观察：

- user 态耗时降幅很明显：H.264 降了约 79%，H.265 降了约 87%；单核总占用从 ~18.1% 降到 ~10% 以下。
- 剩下的 ~0.41s `sys` 时间主要花在 V4L2/MPP `ioctl`、缓存同步和 `fwrite` 写盘系统调用上。
- 零拷贝 `real` 多出的约 0.54s 不在编码循环里（纯编码两边都是 5.01s），当时对照组写的是 `/tmp/`，零拷贝写的是当前目录（SD/eMMC），差额主要受落盘和收尾刷盘影响。

## 四、这一阶段的边界与留给 Stage 3 的事

- 当前 `mpp_rec` 输出的是 `.h264` / `.h265` 裸流，还没有封装成带索引表的 `.mp4`，也没有声音。
- 时间戳、ALSA 音频采集、AAC 编码以及音视频同步留到 Stage 3 解决。
- 当前 quark 账号已经在 `video` 组里，可直接读写 `/dev/rga` 与 `/dev/dma_heap/*`，后面 Stage 5 做水印/缩放/旋转时无需 `sudo` 即可接 RGA。
