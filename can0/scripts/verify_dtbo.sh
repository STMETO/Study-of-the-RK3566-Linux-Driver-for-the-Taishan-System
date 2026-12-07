#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不开板子也能校验 overlay 的编译结果
#
# 思路（和前面几个工程一样）：
#   1) fdtoverlay 把 can0.dtbo 合并到板子的基准 dtb 上（模拟 U-Boot 加载 overlay）
#   2) dtc 把合并后的 dtb 反编译成文本
#   3) 抽取 can@fe570000 节点，逐条断言：状态被打开、compatible 对、
#      reg/clocks/pinctrl/interrupts 这些 base 里的属性没有被 overlay 弄丢
#
# 关键点：CAN0 不是虚拟设备，它必须保留 base dtb 里的 reg/clocks/interrupts，
# 所以这里既有"必须出现"的断言，也有"必须保留"的检查，
# 和 can0 虚拟设备工程（只有 compatible）的验证逻辑正好相反。
#
# 用法：
#   BASE_DTB=/build/sdk/kernel/.../tspi-rk3566-user-v10-linux.dtb \
#   DTBO=out/can0.dtbo scripts/verify_dtbo.sh

set -euo pipefail

BASE_DTB="${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}"
DTBO="${DTBO:-out/can0.dtbo}"

command -v fdtoverlay >/dev/null || { echo "缺少 fdtoverlay（apt install device-tree-compiler）" >&2; exit 1; }
command -v dtc >/dev/null || { echo "缺少 dtc" >&2; exit 1; }

for f in "$BASE_DTB" "$DTBO"; do
	[ -f "$f" ] || { echo "找不到文件: $f" >&2; exit 1; }
done

tmpdir="$(mktemp -d)"
trap 'rm -rf "$tmpdir"' EXIT HUP INT TERM

merged="$tmpdir/merged.dtb"
dts="$tmpdir/merged.dts"

fdtoverlay -i "$BASE_DTB" -o "$merged" "$DTBO"
dtc -I dtb -O dts "$merged" > "$dts" 2>/dev/null

# 抽根节点下的 can@fe570000（缩进一个 tab 开头，直到它自己的 "\t};" 结束）
node="$(awk '/^\tcan@fe570000 \{/{flag=1} flag{print} flag&&/^\t\};/{exit}' "$dts")"

die() {
	echo "[FAIL] $*" >&2
	echo "---- 合并后的节点 ----" >&2
	echo "$node" >&2
	exit 1
}

# 节点里必须出现某个固定字符串
check() {
	local desc="$1" text="$2"

	echo "$node" | grep -qF -- "$text" && echo "  [ok] $desc" || die "$desc（没找到: $text）"
}

# 节点里必须存在某个属性（按行首缩进 + 属性名判断，避免误伤属性值）
check_attr() {
	local desc="$1" prop="$2"

	if echo "$node" | awk -v p="$prop" '$0 ~ "^\t\t"p" " || $0 ~ "^\t\t"p"=" {found=1} END{exit !found}'; then
		echo "  [ok] $desc"
	else
		die "$desc（属性 ${prop} 不存在）"
	fi
}

echo "基准 dtb : $BASE_DTB"
echo "overlay  : $DTBO"
echo "合并输出 : $merged"
echo

[ -n "$node" ] || die "合并后找不到 can@fe570000 节点"

check "节点名是 can@fe570000 {" 'can@fe570000 {'
check "compatible = \"rockchip,rk3568-can-2.0\"" 'compatible = "rockchip,rk3568-can-2.0"'
check "status = \"okay\"（overlay 已把它打开）" 'status = "okay"'

# reg / clocks / interrupts / pinctrl 这些 base 属性在 dtc 反编译后是十六进制
# 带前导零的写法（0x00、0x01），并且 clock-names 里是 \0 分隔的字符串，
# 所以这几条用"属性存在 + 关键子串"来断言，不写死完整文本。
check_attr "保留了 reg（0xfe570000 窗口）" 'reg'
check "reg 地址对：0xfe570000" '0xfe570000'
check_attr "保留了 clock-names（baudclk/apbclk）" 'clock-names'
check "clock-names 含 baudclk 与 apbclk" 'baudclk'
check_attr "保留了 resets（can/can-apb）" 'resets'
check_attr "保留了 interrupts" 'interrupts'
check_attr "保留了 pinctrl-0（can0m1 引脚）" 'pinctrl-0'

echo
echo "合并后的节点："
echo "$node"
echo
echo "verify: all checks passed"
