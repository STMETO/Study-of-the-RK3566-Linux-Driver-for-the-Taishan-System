#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# set_overlay.sh - 在板子上把 vpair.dtbo 挂进 U-Boot 的 overlays 列表
#
# 泰山派用的是 U-Boot 读 /boot/ubootEnv.txt 的 overlays= 机制：
#   overlays=rk3566-lcd.dtbo vpair.dtbo
# 本脚本幂等：已有 vpair.dtbo 就不重复加，写之前备份 .bak。
#
# 用法（在板子上跑）：
#   ./set_overlay.sh [dtbo 名字，默认 vpair.dtbo]
# 之后 reboot 生效。
#
# 注意：vpair 是纯虚拟设备，不挂 overlay 也能用（insmod vpair.ko pairs=N）。
#       挂 overlay 只是演示"DT 节点 -> platform_device -> probe"这条真实网卡
#       驱动的启动链路，两种方式二选一即可，别同时用（会创建两倍网卡）。

set -euo pipefail

DTBO="${1:-vpair.dtbo}"
ENV_FILE="${ENV_FILE:-/boot/ubootEnv.txt}"

if [ "$(id -u)" != "0" ]; then
	echo "请用 root 运行" >&2
	exit 1
fi

if [ ! -f "$ENV_FILE" ]; then
	echo "找不到 $ENV_FILE（板子的 U-Boot 环境文件）" >&2
	exit 1
fi

if [ ! -f "/boot/overlays/$DTBO" ]; then
	echo "警告: /boot/overlays/$DTBO 不存在，请先 install_to_board.sh" >&2
fi

cp -a "$ENV_FILE" "$ENV_FILE.bak.$(date +%Y%m%d%H%M%S)"

if grep -q '^overlays=' "$ENV_FILE"; then
	line="$(grep '^overlays=' "$ENV_FILE")"
	if grep -qw "$DTBO" <<<"$line"; then
		echo "overlays 里已经有 $DTBO，无需修改"
		exit 0
	fi
	newline="$line $DTBO"
	sed -i "s#^overlays=.*#${newline}#" "$ENV_FILE"
else
	echo "overlays=$DTBO" >> "$ENV_FILE"
fi

echo "已更新 $ENV_FILE："
grep '^overlays=' "$ENV_FILE"
echo
echo "重启后生效：reboot"
echo "验证设备树: ls /proc/device-tree/ | grep vpair"
echo "            cat /proc/device-tree/vpair/status"
