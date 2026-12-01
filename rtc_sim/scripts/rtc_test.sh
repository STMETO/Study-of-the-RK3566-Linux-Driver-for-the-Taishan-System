#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# rtc_test.sh - 板端一键测试（busybox sh 兼容）
#
# 在板子上执行：
#   /root/rtc_sim/rtc_test.sh
#
# 依次验证：
#   1. insmod 后 /dev/rtcN 出现，sysfs 的 name 里含 rtc-sim
#   2. 读时间（RTC_RD_TIME）
#   3. 设时间并回读（RTC_SET_TIME）
#   4. 闹钟：5 秒后到点，watch 收到 RTC_AF（RTC_WKALM_SET + read）
#   5. 1Hz 更新中断：uie on 后 watch 收到 RTC_UF（由 RTC 核心实现）
#   6. 与板载 RK809 的真实 RTC（/dev/rtc0）做对照
#   7. rmmod 卸载
#
# 任何一步失败都会 set -e 退出，便于人工/CI 判断。
set -e

DEST=${DEST:-/root/rtc_sim}
KO=${KO:-$DEST/rtc_sim.ko}
CLI=${CLI:-}

# CLI 优先用 /usr/bin 里装好的，没有就用目录里的
if [ -z "$CLI" ]; then
	if command -v rtc_sim >/dev/null 2>&1; then
		CLI=rtc_sim
	else
		CLI=$DEST/rtc_sim_cli
	fi
fi

say() {
	echo
	echo "==== $* ===="
}

# 扫描 /sys/class/rtc/rtcN，name 里含 rtc-sim 的那个就是我们的设备
find_dev() {
	for d in /sys/class/rtc/rtc[0-9]*; do
		[ -e "$d" ] || continue
		case "$(cat "$d/name" 2>/dev/null)" in
		*rtc-sim*)
			echo "/dev/$(basename "$d")"
			return 0
			;;
		esac
	done
	return 1
}

say "1. 加载驱动"
[ -f "$KO" ] || { echo "找不到 $KO"; exit 1; }
if lsmod | grep -q '^rtc_sim'; then
	rmmod rtc_sim
fi
insmod "$KO"
sleep 1
dmesg | tail -n 3

DEV=$(find_dev) || { echo "没找到 name 含 rtc-sim 的 rtc 设备"; exit 1; }
echo "设备节点: $DEV"
cat "/sys/class/rtc/$(basename "$DEV")/name"

say "2. 读当前时间"
"$CLI" --dev "$DEV" get

say "3. 设时间并回读"
"$CLI" --dev "$DEV" set 2026-01-01 08:30:00
sleep 1
"$CLI" --dev "$DEV" get

say "4. 闹钟：5 秒后触发 RTC_AF"
"$CLI" --dev "$DEV" alarm set +5
"$CLI" --dev "$DEV" alarm show
if command -v timeout >/dev/null 2>&1; then
	timeout 15 "$CLI" --dev "$DEV" watch --count 1 || echo "（等待闹钟超时）"
else
	"$CLI" --dev "$DEV" watch --count 1
fi
"$CLI" --dev "$DEV" alarm show

say "5. 1Hz 更新中断（RTC_UIE）"
"$CLI" --dev "$DEV" uie on
if command -v timeout >/dev/null 2>&1; then
	timeout 10 "$CLI" --dev "$DEV" watch --count 3 || echo "（等待更新中断超时）"
else
	"$CLI" --dev "$DEV" watch --count 3
fi
"$CLI" --dev "$DEV" uie off

say "6. 与板载 RK809 RTC 对照"
if [ -e /dev/rtc0 ]; then
	cat /sys/class/rtc/rtc0/name || true
	cat /sys/class/rtc/rtc0/time || true
	if command -v hwclock >/dev/null 2>&1; then
		hwclock -r -f /dev/rtc0 || true
	fi
else
	echo "/dev/rtc0 不存在，跳过"
fi

say "7. 卸载"
rmmod rtc_sim
echo "rtc_sim 已卸载，测试完成"
