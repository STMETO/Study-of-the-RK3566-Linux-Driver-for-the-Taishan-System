#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不开板子也能校验 overlay 的编译结果
#
# 思路（和前面几个工程一样）：
#   1) fdtoverlay 把 vpair.dtbo 合并到板子的基准 dtb 上（模拟 U-Boot 加载 overlay）
#   2) dtc 把合并后的 dtb 反编译成文本
#   3) 抽取根节点下的 vpair 节点，逐条断言：
#        - compatible / pairs / status 正确
#        - 这个虚拟设备不该有 reg / interrupts / pinctrl-0
#      （有这些属性说明 dts 抄错了——虚拟网卡不占地址空间、不接引脚）
#
# 用法：
#   BASE_DTB=/build/sdk/kernel/.../tspi-rk3566-user-v10-linux.dtb \
#   DTBO=out/vpair.dtbo scripts/verify_dtbo.sh

set -euo pipefail

BASE_DTB="${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}"
DTBO="${DTBO:-out/vpair.dtbo}"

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

# 抽根节点下的 vpair { ... }（缩进一个 tab 开头）
node="$(awk '/^\tvpair \{/{flag=1} flag{print} flag&&/^\t\};/{exit}' "$dts")"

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

# 节点里必须【不】出现某个属性（按行首缩进 + 属性名判断）
check_absent() {
	local desc="$1" prop="$2"

	if echo "$node" | awk -v p="$prop" 'BEGIN{found=0} $0 ~ "^\t\t"p" " || $0 ~ "^\t\t"p"=" || $0 ~ "^\t\t"p"$" {found=1} END{exit (found ? 0 : 1)}'; then
		die "$desc（不应该出现属性 ${prop}）"
	else
		echo "  [ok] $desc"
	fi
}

echo "基准 dtb : $BASE_DTB"
echo "overlay  : $DTBO"
echo "合并输出 : $merged"
echo

[ -n "$node" ] || die "合并后找不到 vpair 节点"

check "节点名是 vpair {" 'vpair {'
check "compatible = \"work,vpair\"" 'compatible = "work,vpair"'
check "pairs = <0x01>" 'pairs = <0x01>'
check "status = \"okay\"" 'status = "okay"'

# 虚拟设备不该有的东西：一旦出现说明 dts 写错（占地址/接引脚/用中断）
check_absent "没有 reg（不占地址空间）" 'reg'
check_absent "没有 interrupts" 'interrupts'
check_absent "没有 pinctrl-0（不接引脚）" 'pinctrl-0'

echo
echo "合并后的节点："
echo "$node"
echo
echo "verify: all checks passed"
