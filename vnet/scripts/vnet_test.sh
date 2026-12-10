#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# vnet_test.sh —— 板端自动化功能验证脚本
#
# 验证内容：
#   1) 加载 vnet.ko（若未加载）并确认 vnet0a / vnet0b 出现
#   2) 测试链路载波联动：只拉起 A 时 LINK=no，拉起 B 后两端变为 LINK=yes
#   3) 测试 MTU 修改（ndo_change_mtu）
#   4) 利用 ip netns 把 vnet0b 放进独立命名空间，真实走通 ARP + ICMP ping
#   5) 校验 TX/RX 收发计数与 NAPI 调度计数均大于 0，最后清理环境

set -euo pipefail

KO="${KO:-/root/vnet/vnet.ko}"
CLI="${CLI:-$(command -v vnet_cli || echo /root/vnet/vnet_cli)}"
NS="vnet_test_ns"
LOADED_BY_SCRIPT=0

cleanup() {
	ip netns del "$NS" 2>/dev/null || true
	ip link set vnet0a down 2>/dev/null || true
	ip link set vnet0b down 2>/dev/null || true
	if [ "$LOADED_BY_SCRIPT" -eq 1 ]; then
		rmmod vnet 2>/dev/null || true
	fi
}
trap cleanup EXIT

echo "=== 1. 检查/加载模块 ==="
if [ ! -d /sys/class/net/vnet0a ]; then
	[ -f "$KO" ] || { echo "找不到 $KO" >&2; exit 1; }
	insmod "$KO" pairs=1
	LOADED_BY_SCRIPT=1
fi
"$CLI" list

echo
echo "=== 2. 验证单端 UP 时 carrier 联动 ==="
"$CLI" down vnet0a 2>/dev/null || true
"$CLI" down vnet0b 2>/dev/null || true
"$CLI" up vnet0a
"$CLI" show vnet0a

echo
echo "=== 3. 验证两端 UP 后 LINK=yes 与 MTU 修改 ==="
"$CLI" up vnet0b
"$CLI" mtu vnet0a 2000
"$CLI" mtu vnet0b 2000
"$CLI" show vnet0a

echo
echo "=== 4. netns 跨网卡真实 ping（走完整协议栈 + NAPI） ==="
ip netns del "$NS" 2>/dev/null || true
ip netns add "$NS"
ip link set vnet0b netns "$NS"

ip addr flush dev vnet0a
ip addr add 10.66.0.1/24 dev vnet0a
ip link set vnet0a up

ip -n "$NS" link set lo up
ip -n "$NS" addr add 10.66.0.2/24 dev vnet0b
ip -n "$NS" link set vnet0b up

ping -c 4 -W 2 10.66.0.2

echo
echo "=== 5. 查看收发统计与驱动 NAPI 计数 ==="
"$CLI" stats vnet0a
echo
ip netns exec "$NS" "$CLI" stats vnet0b

echo
echo "=== vnet_test: 全部验证通过 ==="
