#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# set_overlay.sh —— 参考脚本：挂载 gmac1.dtbo 到 /boot/ubootEnv.txt
#
# 【安全提醒】：
#   挂载 gmac1.dtbo 会把板上 &gmac1 的 compatible 改为教学驱动 "work,rk3566-gmac1"，
#   从而替换掉原厂 stmmac 驱动对 eth0 的接管，重启后有线 SSH 会断开！
#   仅在你连接了串口/ADB 兜底且确认要实验时，传入 --force 参数才会真正写入。

set -euo pipefail

FORCE=0
DTBO="gmac1.dtbo"
ENV_FILE="${ENV_FILE:-/boot/ubootEnv.txt}"

for arg in "$@"; do
	case "$arg" in
		--force) FORCE=1 ;;
		*.dtbo)  DTBO="$arg" ;;
	esac
done

if [ "$FORCE" -ne 1 ]; then
	cat >&2 <<'EOF'
[安全保护] 已拦截：
  gmac1 是教学精简驱动，挂载 gmac1.dtbo 会顶掉原厂 eth0（stmmac），可能导致有线 SSH 断开。
  若你已接好串口或 ADB 兜底并确认要写入 /boot/ubootEnv.txt，请显式执行：
    ./set_overlay.sh --force
EOF
	exit 1
fi

[ "$(id -u)" = "0" ] || { echo "请使用 root 权限运行" >&2; exit 1; }
[ -f "$ENV_FILE" ] || { echo "找不到 $ENV_FILE" >&2; exit 1; }

cp -a "$ENV_FILE" "$ENV_FILE.bak.$(date +%Y%m%d%H%M%S)"

if grep -q '^overlays=' "$ENV_FILE"; then
	line="$(grep '^overlays=' "$ENV_FILE")"
	if grep -qw "$DTBO" <<<"$line"; then
		echo "overlays 列表中已包含 $DTBO，无需修改"
		exit 0
	fi
	sed -i "s#^overlays=.*#${line} ${DTBO}#" "$ENV_FILE"
else
	echo "overlays=$DTBO" >> "$ENV_FILE"
fi

echo "已更新 $ENV_FILE："
grep '^overlays=' "$ENV_FILE"
