#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不开板子也能校验 overlay 的编译结果
#
# 思路：
#   1) 用 fdtoverlay 把我们的 vloop.dtbo 合并到板子的基准 dtb 上（模拟 U-Boot）
#   2) 用 dtc 反编译合并后的 dtb
#   3) 在文本里断言：节点存在、compatible/status 对、容量属性对、
#      并且确实没有 reg / pinctrl-0 / interrupts（vloop 是纯虚拟设备）
#
# 用法：
#   BASE_DTB=/build/sdk/kernel/.../tspi-rk3566-user-v10-linux.dtb \
#   DTBO=out/vloop.dtbo scripts/verify_dtbo.sh
#
# 注意：这里用 awk 做匹配，不用 grep —— dtc 输出的缩进是真正的 tab，
#       grep 的 BRE 里 "\t" 并不表示 tab（会被当成字母 t），容易假失败。

set -euo pipefail

BASE_DTB="${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}"
DTBO="${DTBO:-out/vloop.dtbo}"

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

# 抽根节点下的 vloop 节点（缩进一个 tab 开头）
node="$(awk '/^\tvloop \{/{flag=1} flag{print} flag&&/^\t\};/{exit}' "$dts")"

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

# 节点里必须不出现某个属性名（按行首缩进 + 属性名判断，避免误伤属性值）
check_absent() {
	local desc="$1" prop="$2"

	if echo "$node" | awk -v p="$prop" '$0 ~ "^\t\t"p" " || $0 ~ "^\t\t"p"=" {found=1} END{exit !found}'; then
		die "$desc（不该出现属性: $prop）"
	else
		echo "  [ok] $desc"
	fi
}

echo "基准 dtb : $BASE_DTB"
echo "overlay  : $DTBO"
echo "合并输出 : $merged"
echo

[ -n "$node" ] || die "合并后找不到 vloop 节点"

# 0) 节点名必须是 vloop（不带 @地址，因为虚拟设备没有 reg）
echo "$node" | awk '/^\tvloop \{/{ok=1} END{exit !ok}' \
	&& echo "  [ok] 节点名是 vloop {" \
	|| die "节点名不是 vloop {"

check "compatible = \"work,vloop\""   'compatible = "work,vloop"'
check "status = \"okay\""             'status = "okay"'
check "size-mb = <0x08>"              'size-mb = <0x08>'
check "backing-file = \"/root/vloop.img\"" 'backing-file = "/root/vloop.img"'

check_absent "没有 reg 属性"        'reg'
check_absent "没有 pinctrl-0 属性"  'pinctrl-0'
check_absent "没有 interrupts 属性" 'interrupts'

echo
echo "合并后的节点："
echo "$node"
echo
echo "verify: all checks passed"
