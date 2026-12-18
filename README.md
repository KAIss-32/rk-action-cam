# rk-action-cam

面向瑞芯微平台的 1080P 开源运动相机工程，记录从高性能开发板原型验证到小型化平台移植的完整嵌入式 Linux 开发过程。

## 项目背景与要解决的问题

工程整体架构参考了 [tspi_action_source](https://github.com/Code0bug/tspi_action_source)（基于立创·泰山派 RK3566）。在搭建自己的嵌入式 Linux 多媒体系统时，我遇到了三个比较实际的问题，也是我决定按阶段重新实现、并把完整过程开源出来的原因：

1. **直接编译现成工程，很难理清底层数据流。** 成熟的开源项目通常已经做了多层封装，代码跑起来后，MIPI、CIF、ISP、3A、V4L2、MPP 和 DRM 之间怎么协作依然容易停留在黑盒状态。这里按阶段从零编写最小验证程序，每打通一层就验证并记录一层，方便回头追溯。
2. **原型开发板与装机目标板差异明显，跨板移植本身缺少连贯记录。** 手头现有的正点原子 QuarkPi-CA2（RK3588S）运行完整 Debian 11，适合前期本地编译和调试，但整板体积偏大、功耗和发热也偏高，不适合直接装进紧凑的运动相机外壳。后续我计划将工程迁往体积更小、功耗更低、资料也更便于复刻的 RK3566 平台（如立创·泰山派或核心板方案）。我会在架构上有意识地把通用业务和板级差异分开，后续把移植时的每一步改动和踩坑如实上传，给有类似跨平台迁移需求的开发者留一份可对照的样本。
3. **瑞芯微摄像头链路的排障信息比较零散。** `media-ctl` 拓扑、`rkaiq_3A` 启动时序、多平面采集和行跨距对齐这类问题一旦出错，常常要从多处帖子拼凑线索。这个仓库会把真实日志、节点映射、根因判断和改动依据一并留档，让每一步都尽量可复现。

## 硬件路线

| 阶段 | 平台 | 定位 | 目标规格 |
| --- | --- | --- | --- |
| 原型开发（当前） | 正点原子 QuarkPi-CA2（RK3588S） | 板端原生编译调试，验证多媒体软件栈与底层原理 | 1080P@30/60fps |
| 小型化装机（规划） | 立创·泰山派 RK3566（或核心板 + 精简底板） | 缩小整机尺寸、降低功耗发热与复刻门槛 | 1080P@30/60fps |

## 跨平台移植约定

从 RK3588S 迁向 RK3566 时，工程会按下面这条边界划分模块：

- **尽量保持通用：** V4L2 采图状态机、MPP 硬件编码调用、RGA 旋转缩放、ALSA 音频、MP4 容器封装、Unix Domain Socket 通信以及业务控制逻辑。
- **按板卡单独隔离：** 设备节点编号、Media Controller 拓扑脚本（`init_cam.sh`）、`/etc/iqfiles/` 下的 3A 调优文件、外设设备树及交叉编译配置。

## 当前进展与后续计划

目前已完成 **Stage 1**（标签 `v0.1-stage1`）：在 QuarkPi-CA2 上通过纯 C 调用 V4L2 多平面接口，打通 IMX415 + RKISP 直通链路，稳定获取亮度和色彩正常的 1920×1080 `NV12` 图像。

- [x] **Stage 1：** 打通 IMX415 + RKISP 直通采图链路与 `MPLANE` `NV12` 取帧验证
- [ ] **Stage 2：** 拆分 `hal/` 硬件抽象层，接入 Rockchip MPP 完成 1080P H.264/H.265 硬件编码（后续尝试 DMA-BUF 零拷贝）
- [ ] **Stage 3：** 接入 ALSA 音频采集与 ISOBMFF MP4 封装
- [ ] **Stage 4：** 将后台 `media-service` 与控制端解耦，基于 Unix Domain Socket 通信，并预留 Wi-Fi 图传与遥控接口
- [ ] **Stage 5：** 接入 DRM/KMS 低延迟预览与轻量化界面，使用 RGA 校正画面方向
- [ ] **Stage 6：** 接入六轴 IMU 写入 GPMF 防抖数据轨，正式迁移至 RK3566 平台并整理完整移植文档

## 目录结构

```text
rk-action-cam/
├── .gitignore
├── Makefile
├── README.md
├── docs/
│   ├── stage1_notes.md        # Stage 1 原理笔记、节点表与排障记录
│   └── images/                # 演示样张（不含隐私画面）
├── scripts/
│   └── init_cam.sh            # 重启后恢复 ISP 直通链路并检查 3A 状态
├── src/
│   └── stage1_v4l2/           # Stage 1 最小验证源码
│       ├── camera.h
│       ├── camera.c
│       └── main.c
└── third_party/
    └── stb_image_write.h      # 单头文件图像编码库（仅 Stage 1 验证存图用）
```

## Stage 1 数据通路

```text
IMX415 (/dev/v4l-subdev2, 3864x2192 RAW10)
    │  MIPI CSI (/dev/media0)
    ▼
rkcif-mipi-lvds ──[直通 Inp:0x100]──▶ rkisp-isp-subdev (/dev/v4l-subdev3, /dev/media3)
                                       ├──▶ rkisp_mainpath (/dev/video33)  # 后续录像通路
                                       ├──▶ rkisp_selfpath (/dev/video34)  # Stage 1 1080P NV12 采图
                                       └──▶ rkisp-statistics (/dev/video40)
                                                 │ 画面亮度与色彩统计
                                                 ▼
                                         rkaiq_3A_server（用户态 + /etc/iqfiles/*.json）
                                                 │ AE / AWB / CCM 参数
                                                 ├──▶ rkisp-input-params (/dev/video41)
                                                 └──▶ IMX415 寄存器 (/dev/v4l-subdev2)
```

## 开发环境（QuarkPi-CA2）

- 系统与内核：Debian 11 ARM64，Linux 5.10.209
- 预装媒体组件（均为 `hi` 锁定版本，平时避免执行全系统 `apt upgrade`）：
  - `librockchip-mpp-dev` / `librockchip-mpp1` `1.5.0-1`（头文件位于 `/usr/include/rockchip/rk_mpi.h`）
  - `librga-dev` / `librga2` `2.2.0-1`
  - `gstreamer1.0-rockchip1` `1.14-4`（含 `mpph264enc`、`mpph265enc`、`mppjpegenc`）
  - `camera-engine-rkaiq` `6.6.3`（包描述标注为 `rkisp v39(rk3576)`，后续排查动态 AE 时需重点核对）

## 快速运行

```bash
# 1. 板卡重启后先执行一次，恢复 ISP 直通链路并确认 3A 服务处于运行状态
chmod +x scripts/init_cam.sh
./scripts/init_cam.sh

# 2. 编译并抓拍一帧 1920x1080 JPEG（默认输出 output.jpg）
make
./camera_app output.jpg
```

当前系统侧已备份原文件并修改 `/etc/iqfiles/imx415_CMK-OT2022-PX1_IR0147-50IRC-8M-F20.json` 中的 `InitTimeValue`（`0.003` -> `0.02`～`0.028`），用于在当前 `isOnline:0` 状态下获得正常室内亮度。详细排障过程见 [`docs/stage1_notes.md`](docs/stage1_notes.md)。

Stage 1 中的 `nv12_to_rgb888()` 与 `stb_image_write.h` 仅用于阶段性确认采图画面，Stage 2 起将直接把 `NV12` 数据送入 Rockchip MPP 硬件编码器。

## 参考项目

- [Code0bug/tspi_action_source](https://github.com/Code0bug/tspi_action_source)