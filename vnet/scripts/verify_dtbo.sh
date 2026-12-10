#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh —— 离线校验 vnet.dtbo 合并结果
#
# 原理：
#   1) 用 fdtoverlay 把 out/vnet.dtbo 合并到泰山派基准 dtb（模拟 U-Boot 启动合并）
#   2) 用 dtc 把合并后的二进制 dtb 反编译回文本 dts
#   3) 抽出根节点下的 vnet { ... }，逐项断言：
#        - 节点名、compatible、pairs、status 均符合预期
#        - 不存在 reg / interrupts / pinctrl-0（纯软件虚拟设备不占地址和引脚）

set -euo pipefail

BASE_DTB="${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}"
DTBO="${DTBO:-out/vnet.dtbo}"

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

# 抽取根节点下的 vnet { ... }（单层缩进）
node="$(awk '/^\tvnet \{/{flag=1} flag{print} flag&&/^\t\};/{exit}' "$dts")"

die() {
	echo "[FAIL] $*" >&2
	echo "---- 合并后的节点 ----" >&2
	echo "$node" >&2
	exit 1
}

check() {
	local desc="$1" text="$2"
	echo "$node" | grep -qF -- "$text" && echo "  [ok] $desc" || die "$desc（未找到: $text）"
}

check_absent() {
	local desc="$1" prop="$2"
	if echo "$node" | awk -v p="$prop" 'BEGIN{found=0} $0 ~ "^\t\t"p" " || $0 ~ "^\t\t"p"=" || $0 ~ "^\t\t"p"$" {found=1} END{exit (found ? 0 : 1)}'; then
		die "$desc（不应存在属性 ${prop}）"
	else
		echo "  [ok] $desc"
	fi
}

echo "基准 dtb : $BASE_DTB"
echo "overlay  : $DTBO"
echo "合并输出 : $merged"
echo

[ -n "$node" ] || die "合并后未找到 vnet 节点"

check "节点名是 vnet {" 'vnet {'
check "compatible = \"work,vnet\"" 'compatible = "work,vnet"'
check "pairs = <0x01>" 'pairs = <0x01>'
check "status = \"okay\"" 'status = "okay"'

check_absent "没有 reg（不占寄存器地址）" 'reg'
check_absent "没有 interrupts（不占硬件中断）" 'interrupts'
check_absent "没有 pinctrl-0（不占引脚）" 'pinctrl-0'

echo
echo "合并后的节点："
echo "$node"
echo
echo "verify: all checks passed"
