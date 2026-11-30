#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# vadc_test.sh - 板端一键测试（在泰山派板子上跑，不是宿主机）
#
# 前提：vadc.dtbo 已经通过 set_overlay.sh 加进 /boot/ubootEnv.txt 并重启过，
#       所以 /proc/device-tree/vadc 应该已经存在。
#
# 用法：
#   ./vadc_test.sh            # 走一遍完整流程
#   KO=./vadc.ko ./vadc_test.sh
set -eu

ROOT=$(cd "$(dirname "$0")" && pwd)
KO=${KO:-$ROOT/vadc.ko}
CLI=${CLI:-vadc}

step() {
	echo
	echo "==> $*"
}

[ "$(id -u)" -eq 0 ] || {
	echo "请用 root 运行" >&2
	exit 1
}

step "1. 检查设备树节点"
if [ -d /proc/device-tree/vadc ]; then
	echo "  /proc/device-tree/vadc 存在"
	cat /proc/device-tree/vadc/compatible | tr -d '\0'
	echo
else
	echo "  !! 找不到 /proc/device-tree/vadc"
	echo "     先执行 set_overlay.sh 把 vadc.dtbo 加进 /boot/ubootEnv.txt 并重启"
fi

step "2. 加载驱动"
insmod "$KO"
sleep 0.3
dmesg | tail -n 5

step "3. IIO 设备"
ls -d /sys/bus/iio/devices/iio:device* 2>/dev/null || true
for d in /sys/bus/iio/devices/iio:device*; do
	[ -d "$d" ] || continue
	name=$(cat "$d/name" 2>/dev/null || true)
	if [ "$name" = "vadc" ]; then
		echo "  找到：$d"
		echo "  通道文件："
		ls "$d" | grep -E '^(in|out)_voltage' | sed 's/^/    /'
	fi
done

step "4. CLI：info"
"$CLI" info

step "5. CLI：dump（4 个通道各读一次）"
"$CLI" dump

step "6. 改波形 / 频率，再读一次"
"$CLI" set-waveform triangle
"$CLI" set-freq 2
"$CLI" dump

step "7. DAC 输出"
"$CLI" dac 900
cat /sys/bus/iio/devices/iio:device*/dac_mv 2>/dev/null || true

step "8. 缓冲模式（自带的 hrtimer 触发 + triggered buffer）"
"$CLI" buf 8

step "9. 卸载"
rmmod vadc
dmesg | tail -n 3

echo
echo "==> 测试结束"
