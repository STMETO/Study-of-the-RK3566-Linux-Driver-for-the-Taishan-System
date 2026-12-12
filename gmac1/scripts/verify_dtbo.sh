#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh —— 离线校验 gmac1.dtbo 合并结果
#
# 原理：
#   1) 用 fdtoverlay 把 out/gmac1.dtbo 合并到泰山派基准 dtb；
#   2) 用 dtc 反编译为文本 dts；
#   3) 抽出真实的 /ethernet@fe010000 节点，断言：
#        - compatible 已覆盖为教学驱动 "work,rk3566-gmac1"
#        - work,ring-size = <0x40>（64）
#        - status = "okay"
#        - 保留了真实板卡的 reg (0xfe010000)、interrupt-names ("macirq")、
#          phy-mode ("rgmii")、phy-handle、snps,reset-gpio 与 mdio 子节点。

set -euo pipefail

BASE_DTB="${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}"
DTBO="${DTBO:-out/gmac1.dtbo}"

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

# 抽取根节点下的 ethernet@fe010000 { ... }
node="$(awk '/^\tethernet@fe010000 \{/{flag=1} flag{print} flag&&/^\t\};/{exit}' "$dts")"

die() {
	echo "[FAIL] $*" >&2
	echo "---- 合并后的节点（前 50 行） ----" >&2
	echo "$node" | head -n 50 >&2
	exit 1
}

check() {
	local desc="$1" text="$2"
	echo "$node" | grep -qF -- "$text" && echo "  [ok] $desc" || die "$desc（未找到: $text）"
}

echo "基准 dtb : $BASE_DTB"
echo "overlay  : $DTBO"
echo "合并输出 : $merged"
echo

[ -n "$node" ] || die "合并后未找到 ethernet@fe010000 节点"

check "节点名是 ethernet@fe010000 {" 'ethernet@fe010000 {'
check "compatible = \"work,rk3566-gmac1\"" 'compatible = "work,rk3566-gmac1"'
check "work,ring-size = <0x40>" 'work,ring-size = <0x40>'
check "status = \"okay\"" 'status = "okay"'
check "保留真实寄存器基址 reg = <0x00 0xfe010000 0x00 0x10000>" 'reg = <0x00 0xfe010000 0x00 0x10000>'
check "保留主中断名 macirq" 'interrupt-names = "macirq'
check "保留 phy-mode = \"rgmii\"" 'phy-mode = "rgmii"'
check "保留外挂 PHY 句柄 phy-handle" 'phy-handle ='
check "保留 PHY 复位引脚 snps,reset-gpio" 'snps,reset-gpio ='
check "保留 mdio 子节点与 phy@0" 'phy@0 {'

echo
echo "verify: all 10 checks passed"
