#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# set_overlay.sh - 让板子的 U-Boot 在启动时加载 vblk.dtbo
#
# 泰山派的 buildroot 固件不支持内核内建的 overlay（CONFIG_OF_OVERLAY 没开），
# 官方做法是在 /boot/ubootEnv.txt 里加一行：
#
#   overlays=vblk
#
# U-Boot 启动时会去 /boot/overlays/vblk.dtbo 找这个 overlay 并合并。
# 本脚本幂等：重复执行不会写出两行；改之前会备份 .bak。
set -euo pipefail

UBOOT_ENV=${UBOOT_ENV:-/boot/ubootEnv.txt}
OVERLAY=${OVERLAY:-vblk}
STAMP="# managed by vblk set_overlay.sh"

if [ ! -f "$UBOOT_ENV" ]; then
	echo "找不到 $UBOOT_ENV" >&2
	exit 1
fi

echo "== 当前 $UBOOT_ENV =="
cat "$UBOOT_ENV"
echo

cp -a "$UBOOT_ENV" "$UBOOT_ENV.bak"

if grep -qE '^overlays=' "$UBOOT_ENV"; then
	# 已经有 overlays= 行：追加（如果没写过的话）
	if grep -qE "^overlays=.*\b$OVERLAY\b" "$UBOOT_ENV"; then
		echo "overlays= 里已经有 $OVERLAY，无需修改"
	else
		sed -i -E "s#^overlays=(.*)#overlays=\1 $OVERLAY#" "$UBOOT_ENV"
		echo "已把 $OVERLAY 追加到 overlays="
	fi
else
	{
		echo "$STAMP"
		echo "overlays=$OVERLAY"
	} >> "$UBOOT_ENV"
	echo "已新增 overlays=$OVERLAY"
fi

echo
echo "== 修改后 =="
cat "$UBOOT_ENV"
echo
echo "备份: $UBOOT_ENV.bak"
echo "下一步: 确认 /boot/overlays/$OVERLAY.dtbo 存在，然后重启板子"
