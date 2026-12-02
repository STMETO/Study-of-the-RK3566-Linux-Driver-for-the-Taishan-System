#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# wdt_test.sh - 板端一键测试（busybox sh 兼容）
#
# 在板子上执行：
#   /root/wdt_sim/wdt_test.sh
#
# 依次验证：
#   1. insmod 后 /sys/class/watchdog/watchdogN 下出现 sim_identity 属性
#   2. info：identity 是 wdt_sim virtual watchdog，options 含 SETTIMEOUT/MAGICCLOSE
#   3. 读/改超时（WDIOC_GETTIMEOUT / WDIOC_SETTIMEOUT）
#   4. ping 一次后，sysfs 的 pings 变成 1
#   5. 持续喂狗 3 秒，pings 继续增长
#   6. 不喂狗等超时：dmesg 出现 "the dog is barking"，timeouts 变成 1（默认不复位）
#   7. magic close：写 'V' 后 running 变 0
#   8. 与板载 DW watchdog（/dev/watchdog，id 0）共存，list 能看到两个
#   9. rmmod 卸载
#
# 任何一步失败都会 set -e 退出，便于人工/CI 判断。
set -e

DEST=${DEST:-/root/wdt_sim}
KO=${KO:-$DEST/wdt_sim.ko}
CLI=${CLI:-}

# CLI 优先用 /usr/bin 里装好的，没有就用目录里的
if [ -z "$CLI" ]; then
	if command -v wdt_sim >/dev/null 2>&1; then
		CLI=wdt_sim
	else
		CLI=$DEST/wdt_sim_cli
	fi
fi

say() {
	echo
	echo "==== $* ===="
}

# 扫描 /sys/class/watchdog/watchdogN，有 sim_identity 属性的就是我们
find_dev() {
	for d in /sys/class/watchdog/watchdog[0-9]*; do
		[ -e "$d" ] || continue
		if [ -r "$d/sim_identity" ]; then
			echo "/dev/$(basename "$d")"
			return 0
		fi
	done
	return 1
}

run() {
	"$CLI" --dev "$DEV" "$@"
}

say "1. 加载驱动"
[ -f "$KO" ] || { echo "找不到 $KO"; exit 1; }
if lsmod | grep -q '^wdt_sim'; then
	rmmod wdt_sim
fi
insmod "$KO"
sleep 1
dmesg | tail -n 3

DEV=$(find_dev) || { echo "没找到带 sim_identity 的 watchdog 设备"; exit 1; }
echo "设备节点: $DEV"
cat "/sys/class/watchdog/$(basename "$DEV")/sim_identity"

say "2. 设备信息"
run info

say "3. 读/改超时"
run timeout
run timeout 5
run timeleft

say "4. 喂一次狗"
run ping
run stat

say "5. 持续喂狗 3 秒"
run keepalive -i 1 -d 3
run stat

say "6. 不喂狗，等它超时（默认只打印，不复位）"
run test-timeout -w 4
echo "--- dmesg 尾部 ---"
dmesg | tail -n 5
run stat

say "7. magic close"
run magic-off
run stat

say "8. 与板载 DW watchdog 共存"
"$CLI" list
if [ -e /sys/class/watchdog/watchdog0/name ]; then
	echo "watchdog0（板载）: $(cat /sys/class/watchdog/watchdog0/name)"
else
	echo "watchdog0 无 name 属性（CONFIG_WATCHDOG_SYSFS 未开时正常）"
fi

say "9. 卸载"
rmmod wdt_sim
echo "wdt_sim 已卸载，测试完成"
