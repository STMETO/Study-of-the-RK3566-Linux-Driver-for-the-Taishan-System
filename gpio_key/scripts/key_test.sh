#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# key_test.sh - 板端一键测试：加载驱动 + 找设备 + 看中断 + 等按键
#
# 用法（在板子上，和 gpio_key.ko 放同一目录）：
#   ./key_test.sh                # 正常模式：等你按杜邦线（或接 pwm14 方波）
#   SIM=500 ./key_test.sh        # 无接线自测：每 500ms 自动按一次
#   DEBOUNCE=50 ./key_test.sh    # 加载后把消抖改成 50ms 再测
#
# 依赖：CLI 已经装到 /usr/bin/gpio_key（install_to_board.sh 会做），
#       或者用 CLI=/path/to/gpio_key_cli 指定。
set -eu

DIR=$(cd "$(dirname "$0")" && pwd)
KO=$DIR/gpio_key.ko
CLI=${CLI:-gpio_key}
SIM=${SIM:-0}
DEBOUNCE=${DEBOUNCE:-}

[ -f "$KO" ] || { echo "缺少 $KO" >&2; exit 1; }
command -v "$CLI" >/dev/null 2>&1 || { echo "找不到 $CLI（先装到 /usr/bin）" >&2; exit 1; }

# --- 1. 加载驱动 --------------------------------------------------------------
if lsmod | grep -q '^gpio_key'; then
	echo "==> gpio_key 已加载，先卸载再重新加载"
	rmmod gpio_key
fi

echo "==> insmod gpio_key.ko${SIM:+ simulate_ms=$SIM}"
if [ "$SIM" != "0" ]; then
	insmod "$KO" simulate_ms="$SIM"
else
	insmod "$KO"
fi

# 等 platform 设备出现（probe 是同步的，一般立刻就有，等 2 秒兜底）
i=0
while [ ! -d /sys/devices/platform/gpio-key ] && [ $i -lt 20 ]; do
	sleep 0.1
	i=$((i + 1))
done
[ -d /sys/devices/platform/gpio-key ] || {
	echo "警告：/sys/devices/platform/gpio-key 没出现，检查 dmesg 与设备树" >&2
	dmesg | tail -n 10
	exit 1
}

if [ -n "$DEBOUNCE" ]; then
	echo "==> 设置消抖为 ${DEBOUNCE}ms"
	echo "$DEBOUNCE" > /sys/devices/platform/gpio-key/debounce_ms
fi

echo "==> dmesg:"
dmesg | tail -n 5 | sed 's/^/    /'

echo "==> 中断（gpio-key 那一行）:"
grep -i 'gpio-key' /proc/interrupts | sed 's/^/    /' || echo "    （还没有中断记录）"

echo "==> input 设备:"
"$CLI" list | sed 's/^/    /' || true

echo "==> sysfs 统计:"
"$CLI" stat | sed 's/^/    /' || true

# --- 2. 等按键 ----------------------------------------------------------------
if [ "$SIM" != "0" ]; then
	echo "==> 自测模式：等 10 个事件（约 5 秒）"
	"$CLI" watch --count 10
else
	echo "==> 现在按杜邦线（碰 GND）或让 pwm14 输出方波；Ctrl-C 退出"
	if command -v timeout >/dev/null 2>&1; then
		timeout 120 "$CLI" watch || true
	else
		"$CLI" watch
	fi
fi

echo
echo "==> 最终统计:"
"$CLI" stat
echo "==> 卸载：rmmod gpio_key"
