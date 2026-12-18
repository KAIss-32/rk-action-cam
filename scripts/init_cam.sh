#!/bin/bash
set -e

# 1. 确保 rkaiq_3A 处于运行状态（绝不 stop 它，否则丢失 3A 闭环色彩）
if ! systemctl is-active --quiet rkaiq_3A; then
    sudo systemctl start rkaiq_3A
    sleep 1
fi

# 2. 关掉与直通流冲突的 DDR 离线回读链路 rkisp_rawrd2_s（/dev/video38）
media-ctl -d /dev/media3 -l '"rkisp_rawrd2_s":0->"rkisp-isp-subdev":0[0]' 2>/dev/null || true

# 3. 确保前端 rkcif 到 rkisp 的直通链路处于启用状态
media-ctl -d /dev/media3 -l '"rkcif-mipi-lvds":0->"rkisp-isp-subdev":0[1]' 2>/dev/null || true

# 4. 不再手动强写 exposure/analogue_gain，完全交给 rkaiq_3A 自动控制
echo "[OK] IMX415 链路已就绪 (rkaiq_3A=$(systemctl is-active rkaiq_3A))"
