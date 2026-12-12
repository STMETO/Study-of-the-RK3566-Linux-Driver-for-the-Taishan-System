#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# gmac1_test.sh —— 板端只读诊断脚本（不替换现有 eth0 驱动，零断网风险）
#
# 演示：用本工程配套的 gmac1_cli 直接观察泰山派真实 eth0（GMAC1 + RTL8211F PHY）
# 的驱动信息、DMA 描述符环参数、MDIO 寄存器 0x00~0x05 及收发统计。

set -euo pipefail

IFACE="${1:-eth0}"
CLI="${CLI:-$(command -v gmac1_cli || echo /root/gmac1/gmac1_cli)}"

[ -x "$CLI" ] || { echo "找不到可执行文件 $CLI" >&2; exit 1; }

echo "=== 1. 查看网卡基本信息与 DMA 环长 ($IFACE) ==="
"$CLI" info "$IFACE"

echo
echo "=== 2. 通过 MDIO 读取板载 PHY 标准寄存器 0x00~0x05 ==="
"$CLI" phy-dump "$IFACE"

echo
echo "=== 3. 查看收发统计与驱动 ethtool 扩展计数 ==="
"$CLI" stats "$IFACE"

echo
echo "=== gmac1_test: 只读诊断完成 ==="
