# rk-action-cam

我想做一台小巧、能拍 1080P 视频的开源运动相机，整体架构参考了 [tspi_action_source](https://github.com/Code0bug/tspi_action_source)。

建这个仓库主要想解决三个实际问题：

1. 把嵌入式相机从传感器出图、ISP 处理、硬件编码到录像封装的整条数据流拆开跑通，搞清楚每一层到底在做什么。
2. 手头目前只有一块正点原子 QuarkPi-CA2（RK3588S），体积偏大，但我正好借这个机会练一练跨开发板移植的工程能力——先在这块板上跑稳所有功能，后面再往体积小一些的 RK3566 板子（比如立创·泰山派）上迁，把代码怎么拆、配置怎么改、踩了什么坑完整记录下来，方便有同样需求的朋友对照参考。
3. 瑞芯微平台上的 `media-ctl` 链路、3A 服务和 MPP 零拷贝资料比较分散，把每次排障的现象、根因和实测数据留成文档，以后回头查省事得多。

## 目前进展（Stage 2 已完成）

目前已经跑通到 **Stage 2**：

- **Stage 1（已完成，tag: `v0.1-stage1`）**：纯 C 调用 V4L2 多平面接口，从 IMX415 拿到亮度和色彩正常的 1920×1080 `NV12` 画面，验证出图链路和 `rkaiq_3A` 启动状态。详见 [docs/stage1_notes.md](docs/stage1_notes.md)。
- **Stage 2（已完成，tag: `v0.2-stage2`）**：把采图逻辑抽成独立的 `hal/camera_hal`，接入 Rockchip MPP 完成 1080P H.264 / H.265 硬件编码，并通过 `VIDIOC_EXPBUF` + `MPP_BUFFER_TYPE_EXT_DMA` 跑通 DMA-BUF 零拷贝；另外把冗余的 3 MB CPU 拷贝缓冲改成了按需分配。实测 150 帧 1080P 下单核总 CPU 占用从 ~18.1% 降到了 ~9.9%（H.264 8 Mbps）/ ~9.5%（H.265 6 Mbps）。详见 [docs/stage2_notes.md](docs/stage2_notes.md)。

接下来的计划（按顺序往后做）：

- [ ] **Stage 3**：MP4（ISOBMFF）容器封装 + ALSA 麦克风录音与 AAC 编码，把音视频按真实时间戳同步写成标准 `.mp4`
- [ ] **Stage 4**：拆出后台媒体服务与前台控制，通过 Unix Domain Socket 通信，加上 Wi-Fi 图传和遥控
- [ ] **Stage 5**：接入显示屏做 DRM/KMS 低延迟预览与 UI，顺便用 RGA 处理缩放、旋转和水印
- [ ] **Stage 6**：接入六轴陀螺仪写入防抖轨（GPMF），并将整套工程迁移到 RK3566 小板子，完整记录跨板移植过程

## 目录说明（Stage 2）

```text
rk-action-cam/
├── .gitignore
├── Makefile
├── README.md
├── docs/
│   ├── stage1_notes.md        # Stage 1：采图链路、3A 排障和跨板移植边界
│   ├── stage2_notes.md        # Stage 2：camera_hal 拆分、MPP 硬编与零拷贝实测
│   └── images/                # 预留给后续展示样张（空目录不随 Git 同步）
├── hal/
│   ├── camera_hal.h           # 摄像头硬件抽象层接口声明
│   └── camera_hal.c           # V4L2 MPLANE 采图 + VIDIOC_EXPBUF 导出 dmabuf_fd
├── scripts/
│   └── init_cam.sh            # 板子重启后恢复直通链路、检查 3A 状态
├── src/
│   ├── stage1_v4l2/           # Stage 1 验证代码（保留作对照记录）
│   │   ├── camera.h
│   │   ├── camera.c
│   │   └── main.c
│   └── stage2_mpp/            # Stage 2 硬件编码程序
│       ├── mpp_encoder.h
│       ├── mpp_encoder.c
│       └── main.c
└── third_party/
    └── stb_image_write.h      # Stage 1 存 JPG/PNG 用的单头文件库
```

## 当前画面数据流（Stage 2）

```text
IMX415 (/dev/v4l-subdev2, 3864x2192 RAW10)
    │  MIPI CSI (/dev/media0)
    ▼
rkcif-mipi-lvds ──[直通 Inp:0x100]──▶ rkisp-isp-subdev (/dev/v4l-subdev3, /dev/media3)
                                       ├──▶ rkisp_mainpath (/dev/video33)
                                       ├──▶ rkisp_selfpath (/dev/video34, 1920x1080 NV12)
                                       └──▶ rkisp-statistics (/dev/video40) ──▶ rkaiq_3A_server
                                                                                    │
                                                                 (/dev/video41 / v4l-subdev2)
                                                                                    ▼
                                                                             曝光 / 白平衡反馈

/dev/video34 (hal/camera_hal.c)
    │  默认：VIDIOC_EXPBUF 导出 dmabuf_fd（零拷贝，ver_stride=1080）
    │  对照：MPP_COPY=1 走 mmap 指针 + CPU memcpy（按需分配 frm_buf）
    ▼
Rockchip MPP (src/stage2_mpp/mpp_encoder.c, MPP_BUFFER_TYPE_EXT_DMA)
    │  硬件编码为 H.264 / H.265 裸流
    ▼
test_dmabuf.h264 / test_dmabuf.h265（可用 VLC / PotPlayer 直接播放）
```

## 我现在的板端环境

- 开发板：正点原子 QuarkPi-CA2（RK3588S）
- 系统与内核：Debian 11 ARM64，Linux 5.10.209
- 预装多媒体包（已锁 `hi` 版本，平时不跑全系统 `apt upgrade`）：
  - `librockchip-mpp-dev` / `librockchip-mpp1` `1.5.0-1`（头文件在 `/usr/include/rockchip/rk_mpi.h`）
  - `librga-dev` / `librga2` `2.2.0-1`
  - `gstreamer1.0-rockchip1` `1.14-4`（带 `mpph264enc`、`mpph265enc`、`mppjpegenc`）
  - `camera-engine-rkaiq` `6.6.3`（包描述里写的是 `rkisp v39(rk3576)`）

## 怎么编译和运行

```bash
# 板子重启后先跑一次，把链路切回直通并确认 3A 服务开着
chmod +x scripts/init_cam.sh
./scripts/init_cam.sh

# 编译 Stage 2 程序
make

# 录 150 帧 1080P H.264（默认 DMA-BUF 零拷贝，码率 8 Mbps）
./mpp_rec test_dmabuf.h264 150 h264 8

# 录 150 帧 1080P H.265（6 Mbps）
./mpp_rec test_dmabuf.h265 150 h265 6

# 加环境变量退回 CPU memcpy 模式（做性能对比用）
MPP_COPY=1 ./mpp_rec /tmp/test_copy.h264 150 h264 8
```

Stage 1 留下的采图程序和说明仍保留在 `src/stage1_v4l2/` 里；Stage 2 里已经用不到 `nv12_to_rgb888()` 和 `stb_image_write.h`，直接把 `NV12` 送给 MPP 编码器。

室内亮度调试时备份并调整了 `/etc/iqfiles/imx415_CMK-OT2022-PX1_IR0147-50IRC-8M-F20.json` 的 `InitTimeValue`（从 `0.003` 调到 `0.02`～`0.028`），经过写在 [docs/stage1_notes.md](docs/stage1_notes.md) 里。

## 阶段记录文档

- [docs/stage1_notes.md](docs/stage1_notes.md) — IMX415 链路打通、3A 排障与跨板移植边界
- [docs/stage2_notes.md](docs/stage2_notes.md) — `camera_hal` 解耦、MPP 硬件编码与 DMA-BUF 零拷贝记录
