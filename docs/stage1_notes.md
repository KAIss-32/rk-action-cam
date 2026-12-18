# Stage 1 工程笔记：IMX415 + RKISP + V4L2 底层采图

本阶段目标是在 QuarkPi-CA2（RK3588S，Debian 11 ARM64）上摸清 MIPI 摄像头从传感器到应用层的真实数据链路，并使用纯 C 语言通过 V4L2 多平面接口稳定拿到亮度和色彩正常的 1920×1080 `NV12` 图像。

## 1. V4L2 多平面采图流程

```text
open("/dev/video34", O_RDWR | O_NONBLOCK)
  └─▶ VIDIOC_QUERYCAP           # 查询设备能力
  └─▶ VIDIOC_S_FMT              # 配置 MPLANE / NV12 / 1920x1080
  └─▶ VIDIOC_REQBUFS            # 向内核申请 4 块 MMAP 缓冲
  └─▶ VIDIOC_QUERYBUF + mmap()  # 映射至用户空间，避免逐帧拷贝
  └─▶ VIDIOC_QBUF               # 空缓冲全部入队
  └─▶ VIDIOC_STREAMON           # 开启采集流
  └─▶ 循环：select() ─▶ DQBUF（取帧）─▶ 处理 ─▶ QBUF（归还）
  └─▶ VIDIOC_STREAMOFF ─▶ munmap() ─▶ close()
```

实现细节上有两点值得保留到后面的 `camera_hal`：
- 对 `ioctl` 封装一层 `xioctl`，遇到 `EINTR`（信号中断）自动重试。
- 开流初期传感器曝光与 ISP 管线尚未稳定，通过 `SKIP_FRAMES` 丢弃前若干帧再保存验证图。

## 2. 三个关键图像内存概念

- **MPLANE（多平面接口）：** 瑞芯微 ISP 节点采用 `V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE`，与常见 USB 摄像头的单平面接口不同。
- **NV12（YUV420SP）：** 先连续存放全部 Y 分量，再按交错方式存放 4 像素共用的 UV 分量，每像素平均占 1.5 字节，可以直接作为 MPP 硬件编码器与 RGA 2D 引擎的原生输入。
- **`bytesperline` / `stride`（行跨距）：** 硬件为了对齐 DMA 搬运常在每行末尾填充字节。读取像素换行必须按 `bytesperline` 计算偏移，直接按 `width` 计算会导致画面斜向撕裂；后续配置 MPP 的 `hor_stride` 时同样遵循这个原则。

## 3. 板级拓扑与节点映射（QuarkPi-CA2）

### `/dev/media3` 核心实体

| 实体名称 | 设备节点 | 作用 |
| --- | --- | --- |
| `rkisp-isp-subdev` | `/dev/v4l-subdev3` | ISP 核心子设备 |
| `rkisp_mainpath` | `/dev/video33` | 主输出口 |
| `rkisp_selfpath` | `/dev/video34` | 缩放辅助口（Stage 1 采图节点） |
| `rkisp_fbcpath` | `/dev/video35` | 帧缓冲压缩输出 |
| `rkisp_iqtool` | `/dev/video36` | 在线 IQ 调优接口 |
| `rkisp_rawrd0_m / 2_s / 1_l` | `/dev/video37 / 38 / 39` | DDR 离线回读口 |
| `rkisp-statistics` | `/dev/video40` | ISP 统计数据输出给 `rkaiq_3A_server` |
| `rkisp-input-params` | `/dev/video41` | `rkaiq_3A_server` 参数回写入口 |

### 传感器节点（`/dev/media0` -> `m00_b_imx415 2-001a`）

- 子设备节点：`/dev/v4l-subdev2`
- `exposure` 范围：`4 ~ 2242`（实测 `vertical_blanking = 58`，`VTS = 2250`）
- `analogue_gain` 范围：`0 ~ 240`
- 支持翻转控制项：`horizontal_flip`、`vertical_flip`

## 4. 3A 工作方式与代码边界

3A（AE/AWB/AF）运行在用户态，与内核驱动各司其职：

- **用户态守护进程：** `/usr/bin/rkaiq_3A_server`（由 `rkaiq_3A.service` 经 `/etc/init.d/rkaiq_3A.sh` 启动）
- **调优参数文件：** `/etc/iqfiles/imx415_CMK-OT2022-PX1_IR0147-50IRC-8M-F20.json`
- **内核驱动：** `imx415`、`rkcif`、`rkisp`，负责硬件通路与节点暴露

应用层采图代码只负责取流和传递参数，颜色校正与白平衡交给 `rkaiq_3A_server` 与 ISP 完成，业务程序里不自行乘 RGB 系数，也不在运行过程中反复启停 3A 服务。

## 5. 调试记录与根因分析

| 现象 | 根因分析 | 处理方式与当前状态 |
| --- | --- | --- |
| 画面整体偏绿 | 停掉了 `rkaiq_3A`，裸 Bayer 传感器缺少 AWB 与 CCM 参数 | 保持 `rkaiq_3A` 正常运行，色彩恢复自然 |
| 重启后出流超时 | `media-ctl` 链路配置仅存在于内存；重启后 `rkcif-mipi-lvds` 与 `rkisp_rawrd2_s`（`/dev/video38`）同时启用形成 `Inp:0x104`，ISP 中断计数归零 | 编写 `scripts/init_cam.sh` 关闭 `rawrd2_s`、启用直通，切回 `Inp:0x100` 后恢复 30 fps 稳定出流 |
| 开流后 3A 不响应 | `rkaiq_3A_server` 错过 `VIDIOC_STREAMON` 之前的开流监听事件 | 确保 3A 服务先进入 `wait stream start event...` 状态，再启动采图程序 |
| 色彩正常但画面很暗 | 日志显示 `isOnline:0`，动态 AE 未拉升曝光，一直停在 IQ 默认值 `InitTimeValue: 0.003`（`exposure: 203`、`analogue_gain: 0`） | 备份原 JSON 后将 `InitTimeValue` 调至 `0.02`～`0.028`，曝光升至约 `1350`，室内亮度正常 |
| 图像侧躺或倒置 | 传感器模组当前物理摆放角度 | 后续在结构装配阶段摆正，或在管线中使用 RGA 硬件旋转校正 |

### 留待后续排查的线索

- `rkaiq_3A_server` 日志持续输出 `isOnline:0`，同时系统包 `camera-engine-rkaiq 6.6.3` 描述标注为 `rkisp v39(rk3576)`。由于后续目标硬件将迁往 RK3566，当前暂不在此镜像上继续深挖动态 AE，优先推进主干软件开发；如果后期需要多场景实拍再回头核查。

## 6. 跨板移植边界（为迁往 RK3566 做准备）

| 类别 | 具体内容 | 迁往 RK3566 时的工作量 |
| --- | --- | --- |
| 可直接复用 | 线程安全队列、MP4 封装器、Unix Domain Socket 通信协议、业务状态机 | 基本原样复制 |
| 轻量适配 | V4L2 采图框架、MPP 编码、RGA 旋转缩放、ALSA 音频、DRM 预览 | 保持结构不变，按新板卡分辨率上限（1080P）与库版本微调参数 |
| 须按板重配 | `/etc/iqfiles/` 调优文件、`/dev/mediaX` 与 `/dev/videoXX` 节点、`init_cam.sh`、交叉编译链及外设设备树 | 需基于新板卡重新映射；建议优先选用泰山派官方或社区已调好驱动和 IQ 的配套模组，减少重复调 3A 的投入 |