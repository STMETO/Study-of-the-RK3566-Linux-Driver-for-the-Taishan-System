#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# set_overlay.sh —— 在泰山派板端把 vnet.dtbo 加入 /boot/ubootEnv.txt 的 overlays=
#
# 说明：
#   - 脚本幂等：重复执行不会重复追加；修改前自动备份 .bak 文件。
#   - 若不想重启板子，可直接跳过本脚本，执行 `insmod vnet.ko pairs=1` 即可。

set -euo pipefail

DTBO="${1:-vnet.dtbo}"
ENV_FILE="${ENV_FILE:-/boot/ubootEnv.txt}"

if [ "$(id -u)" != "0" ]; then
	echo "请使用 root 权限运行" >&2
	exit 1
fi

if [ ! -f "$ENV_FILE" ]; then
	echo "找不到 $ENV_FILE" >&2
	exit 1
fi

if [ ! -f "/boot/overlays/$DTBO" ]; then
	echo "警告: /boot/overlays/$DTBO 不存在，请先拷贝 dtbo 到该目录" >&2
fi

cp -a "$ENV_FILE" "$ENV_FILE.bak.$(date +%Y%m%d%H%M%S)"

if grep -q '^overlays=' "$ENV_FILE"; then
	line="$(grep '^overlays=' "$ENV_FILE")"
	if grep -qw "$DTBO" <<<"$line"; then
		echo "overlays 列表中已包含 $DTBO，无需修改"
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
echo "重启后可检查：ls /proc/device-tree/ | grep vnet"
