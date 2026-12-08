#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# vpair_test.sh - 板端一键验证虚拟网卡
#
# 假设板子上已经有：
#   /root/vpair/vpair.ko    （install_to_board.sh scp 过来的）
# 或 systemd/busybox 已 insmod。
#
# 流程：
#   1) insmod，出现 vpair0a/vpair0b
#   2) 两张卡 up，各配一个同网段 IP
#   3) ping 打通（A 发给 B，走 ndo_start_xmit -> 对端 NAPI -> 协议栈）
#   4) 看统计与 ethtool
#   5) 测 MTU 修改
#   6) tcpdump（如果板子上有）抓 4 个包，确认能看到流量
#   7) rmmod 清理

set -e

DEST="${DEST:-/root/vpair}"
IF_A="${IF_A:-vpair0a}"
IF_B="${IF_B:-vpair0b}"
IP_A="${IP_A:-10.10.0.1}"
IP_B="${IP_B:-10.10.0.2}"
PREFIX="${PREFIX:-24}"

say() { printf '\n\033[1;32m== %s ==\033[0m\n' "$*"; }
run() { echo "+ $*"; "$@"; }

say "1. 加载驱动"
if ! lsmod 2>/dev/null | grep -q '^vpair '; then
	run insmod "$DEST/vpair.ko" pairs=1
	sleep 1
fi
ip -br link show "$IF_A"
ip -br link show "$IF_B"

say "2. 拉起网卡 + 配 IP"
run ip link set "$IF_A" up
run ip link set "$IF_B" up
ip addr add "$IP_A/$PREFIX" dev "$IF_A" 2>/dev/null || true
ip addr add "$IP_B/$PREFIX" dev "$IF_B" 2>/dev/null || true
ip -br addr show "$IF_A"
ip -br addr show "$IF_B"

say "3. ping 对端（A -> B）"
run ping -c 3 -W 1 -I "$IF_A" "$IP_B"

say "4. 统计 + ethtool"
ls -l /sys/class/net/"$IF_A"/statistics/ | head -20
cat /sys/class/net/"$IF_A"/statistics/rx_packets
cat /sys/class/net/"$IF_A"/statistics/tx_packets
if command -v ethtool >/dev/null; then
	run ethtool "$IF_A"
	run ethtool -S "$IF_A"
else
	echo "（板上没有 ethtool，跳过；可用 vpair_cli link $IF_A 代替）"
	vpair_cli link "$IF_A" 2>/dev/null || true
fi

say "5. MTU 测试"
run ip link set "$IF_A" mtu 9000
ip link show "$IF_A" | grep mtu
run ping -c 2 -W 1 -s 8000 -M do -I "$IF_A" "$IP_B"
run ip link set "$IF_A" mtu 1500

say "6. tcpdump 抓包（可选）"
if command -v tcpdump >/dev/null; then
	tcpdump -i "$IF_A" -c 4 -n 2>/dev/null &
	TCPDUMP_PID=$!
	sleep 1
	ping -c 4 -W 1 -I "$IF_A" "$IP_B" >/dev/null || true
	wait "$TCPDUMP_PID" || true
else
	echo "（板上没有 tcpdump，跳过）"
fi

say "7. 卸载驱动"
run ip addr del "$IP_A/$PREFIX" dev "$IF_A" 2>/dev/null || true
run ip addr del "$IP_B/$PREFIX" dev "$IF_B" 2>/dev/null || true
run rmmod vpair
sleep 1
if ip link show "$IF_A" 2>/dev/null; then
	echo "!! $IF_A 仍然存在"
	exit 1
fi

say "全部测试完成"
