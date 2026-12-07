#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# can0_test.sh - 板子上的一键自测（硬件回环，不需要收发器）
#
# 覆盖：
#   1) 加载驱动、确认 can0 出现
#   2) 配置 500k + loopback，拉起
#   3) can0_cli 发一帧、收回来
#   4) 连续 loop 自测 N 帧
#   5) 看统计和位定时
#   6) 关闭、卸载
#
# 用法：./can0_test.sh [位速率，默认 500000] [回环帧数，默认 5]

set -e

BITRATE="${1:-500000}"
COUNT="${2:-5}"

log() { echo; echo "===== $* ====="; }

log "0. 清理旧状态"
ip link set can0 down 2>/dev/null || true
rmmod can0 2>/dev/null || true

log "1. insmod can0.ko"
insmod can0.ko
sleep 0.3
dmesg | tail -5
ip link show can0 2>/dev/null || { echo "can0 没出现：检查 overlay 是否生效（can@fe570000 status 必须是 okay）"; exit 1; }

log "2. 配置 $BITRATE + 硬件回环"
ip link set can0 type can bitrate "$BITRATE" loopback on
ip link set can0 up
can0_cli info

log "3. 发一帧 + 收一帧"
can0_cli send 123#1122334455667788
if ! can0_cli recv --count 1 --timeout 2000; then
	echo "没收到回环帧：确认 loopback on，且 CAN 收发器缺口不影响内部回环"
fi

log "4. 连续回环自测（$COUNT 帧）"
can0_cli loop --count "$COUNT" --timeout 2000

log "5. 统计与位定时"
can0_cli stats
ip -s -d link show can0

log "6. 关闭并卸载"
ip link set can0 down
rmmod can0
dmesg | tail -3

echo
echo "===== can0_test: 完成 ====="
