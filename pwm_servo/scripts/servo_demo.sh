#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# servo_demo.sh - 板端一键演示：加载驱动 + 回中位 + 扫动 + 示波器观察用例
#
# 用法（在板子上，和 pwm_servo.ko 放同一目录）：
#   ./servo_demo.sh            # 完整演示（需要接着舵机）
#   ./servo_demo.sh --no-sweep # 只回中位，不动舵机
#   ./servo_demo.sh --scope    # 只做示波器用例（1kHz/30%），不接舵机
set -eu

DIR=$(cd "$(dirname "$0")" && pwd)
KO=$DIR/pwm_servo.ko
CLI=${CLI:-pwm_servo}

MODE=sweep
case "${1:-}" in
--no-sweep) MODE=center ;;
--scope) MODE=scope ;;
"") ;;
*) echo "用法: $0 [--no-sweep|--scope]" >&2; exit 1 ;;
esac

[ -f "$KO" ] || { echo "缺少 $KO" >&2; exit 1; }
command -v "$CLI" >/dev/null 2>&1 || { echo "找不到 $CLI（先装到 /usr/bin）" >&2; exit 1; }

# --- 1. 加载驱动 --------------------------------------------------------------
if lsmod | grep -q '^pwm_servo'; then
	echo "==> pwm_servo 已加载，跳过 insmod"
else
	echo "==> insmod pwm_servo.ko"
	insmod "$KO"
fi

# 等 /dev/pwm_servo 出现（devtmpfs 一般立刻就有，等 2 秒兜底）
i=0
while [ ! -e /dev/pwm_servo ] && [ $i -lt 20 ]; do
	sleep 0.1
	i=$((i + 1))
done
[ -e /dev/pwm_servo ] || {
	echo "警告：/dev/pwm_servo 没出现，检查 dmesg 与设备树" >&2
	dmesg | tail -n 10
	exit 1
}

echo "==> 设备节点:"
ls -l /dev/pwm_servo

echo "==> 当前状态:"
"$CLI" info

# --- 2. 按模式演示 ------------------------------------------------------------
case "$MODE" in
center)
	echo "==> 回中位（50Hz, 90 度）"
	"$CLI" set 50 90deg
	;;
sweep)
	echo "==> 回中位（50Hz, 90 度）"
	"$CLI" set 50 90deg
	sleep 1
	echo "==> 扫动：0 -> 180 度，步进 5 度，每步 20ms"
	"$CLI" sweep 0 180 5 20
	echo "==> 回中位"
	"$CLI" set 50 90deg
	;;
scope)
	echo "==> 示波器用例：1kHz / 30%"
	"$CLI" set 1000 30%
	echo "    现在把探头接到 GPIO3_B1，地夹 GND，应看到 1kHz、高电平 300us"
	sleep 5
	echo "==> 200Hz / 50%"
	"$CLI" set 200 50%
	sleep 5
	echo "==> 恢复到 50Hz 中位"
	"$CLI" set 50 90deg
	;;
esac

echo "==> 完成。卸载：rmmod pwm_servo"
