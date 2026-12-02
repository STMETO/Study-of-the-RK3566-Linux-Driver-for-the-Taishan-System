#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不需要板子就能验证 overlay 是否正确
#
# 做法：把 out/wdt_sim.dtbo 用 fdtoverlay 合并进 SDK 编出来的基准 dtb，
# 再用 dtc 反编译成文本，检查：
#   1. 根节点下出现了一个名字就是 wdt-sim（不带 @地址）的节点
#   2. compatible = "work,wdt-sim"
#   3. status = "okay"
#   4. timeout-sec = <0xa>（10 秒，驱动的默认超时）
#   5. 节点**没有** reg —— 它不在任何总线上，是平台设备
#   6. 节点**没有** pinctrl-0 —— 纯软件设备，不占引脚
#   7. 节点**没有** interrupts —— 超时是 hrtimer 模拟的，不接中断线
#
# 第 5/6/7 条是"反向断言"：这个工程的正确性恰恰体现在"什么都不绑定"上，
# 如果哪天误加了 reg 或 pinctrl，脚本会立刻报出来。
set -euo pipefail

BASE_DTB=${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}
DTBO=${DTBO:-$(cd "$(dirname "$0")/.." && pwd)/out/wdt_sim.dtbo}

die() {
	echo "verify: $*" >&2
	exit 1
}

[ -f "$BASE_DTB" ] || die "基准 dtb 不存在: $BASE_DTB（先整体编译一次 SDK）"
[ -f "$DTBO" ] || die "overlay 不存在: $DTBO（先 make）"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

echo "==> base dtb : $BASE_DTB"
echo "==> overlay  : $DTBO"

cp "$BASE_DTB" "$TMP/base.dtb"
fdtoverlay -i "$TMP/base.dtb" -o "$TMP/merged.dtb" "$DTBO"

dtc -I dtb -O dts -o "$TMP/merged.dts" "$TMP/merged.dtb" 2>/dev/null

# 抽出根节点下的 wdt-sim 节点（一行一个 tab 缩进，遇到第一个 "\t};" 结束）
awk '
	/^\twdt-sim \{/ { in_node = 1 }
	in_node { print }
	in_node && /^\t\};/ { exit }
' "$TMP/merged.dts" > "$TMP/node.txt"

[ -s "$TMP/node.txt" ] || die "合并后的 dts 里找不到根节点下的 wdt-sim 节点"

# --- 检查 1：节点名不带 @地址，说明挂成了根节点下的平台设备 --------------------
if grep -q 'wdt-sim@' "$TMP/node.txt"; then
	die "wdt-sim 节点带了 @地址（本工程没写 reg，不该有单元地址）"
fi
echo "  [ok] 根节点下存在平台设备节点 wdt-sim（无 @地址）"

# --- 检查 2：compatible -------------------------------------------------------
grep -q 'compatible = "work,wdt-sim";' "$TMP/node.txt" ||
	die "wdt-sim 节点里找不到 compatible = \"work,wdt-sim\""
echo "  [ok] compatible = work,wdt-sim"

# --- 检查 3：status -----------------------------------------------------------
grep -q 'status = "okay";' "$TMP/node.txt" ||
	die "wdt-sim 节点的 status 不是 okay"
echo "  [ok] status = okay"

# --- 检查 4：timeout-sec ------------------------------------------------------
grep -q 'timeout-sec = <0x0a>;' "$TMP/node.txt" ||
	die "timeout-sec 不是 10 秒：$(grep 'timeout-sec' "$TMP/node.txt" || echo 缺失)"
echo "  [ok] timeout-sec = 10"

# --- 检查 5/6/7：反向断言（虚拟设备不该有任何硬件绑定） -----------------------
if grep -qE '^\s*reg = ' "$TMP/node.txt"; then
	die "wdt-sim 节点里出现了 reg，虚拟设备不应该挂在总线上：$(grep -E '^\s*reg = ' "$TMP/node.txt")"
fi
echo "  [ok] 没有 reg（不是总线设备）"

if grep -q 'pinctrl-0' "$TMP/node.txt"; then
	die "wdt-sim 节点里出现了 pinctrl-0，虚拟设备不占引脚：$(grep 'pinctrl-0' "$TMP/node.txt")"
fi
echo "  [ok] 没有 pinctrl-0（不占引脚）"

if grep -qE '^\s*interrupts = ' "$TMP/node.txt"; then
	die "wdt-sim 节点里出现了 interrupts，超时应由 hrtimer 模拟：$(grep -E '^\s*interrupts = ' "$TMP/node.txt")"
fi
echo "  [ok] 没有 interrupts（不接中断线）"

# --- 打印节点内容，方便肉眼确认 ------------------------------------------------
echo "==> merged node:"
sed 's/^/    /' "$TMP/node.txt"

echo "verify: all checks passed"
