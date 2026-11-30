#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不需要板子就能验证 overlay 是否正确
#
# 做法：把 out/vadc.dtbo 用 fdtoverlay 合并进 SDK 编出来的基准 dtb，
# 再用 dtc 反编译成文本，检查下面 6 项：
#   1. 根节点下出现了名字就是 vadc（不带 @地址）的节点
#   2. compatible = "work,vadc"
#   3. vref-mv = <0x708>（1800）
#   4. sample-rate-hz = <0x64>（100）
#   5. wave-freq-mhz = <0x3e8>（1000，即 1 Hz）
#   6. waveform = "sine"
#
# 这样在烧板子之前就能发现"节点挂错父节点""属性打错字""数值写错"这类问题。
set -euo pipefail

BASE_DTB=${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}
DTBO=${DTBO:-$(cd "$(dirname "$0")/.." && pwd)/out/vadc.dtbo}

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

# 抽出根节点下的 vadc 节点（没有子节点，遇到第一个 "};" 就结束）。
# 行首一个 tab 是为了排除别处同名、缩进更深的节点。
awk '
	/^\tvadc \{/ { in_node = 1 }
	in_node { print }
	in_node && /^\t\};/ { exit }
' "$TMP/merged.dts" > "$TMP/node.txt"

[ -s "$TMP/node.txt" ] || die "合并后的 dts 里找不到根节点下的 vadc 节点"

# --- 检查 1：节点名不带 @地址（本工程不写 reg） ------------------------------
if grep -q 'vadc@' "$TMP/node.txt"; then
	die "vadc 节点带了 @地址，说明位置不对（本工程不带 reg，应该是平台设备）"
fi
echo "  [ok] 根节点下存在平台设备节点 vadc（无 @地址）"

# --- 检查 2：compatible -------------------------------------------------------
grep -q 'compatible = "work,vadc";' "$TMP/node.txt" ||
	die "找不到 compatible = \"work,vadc\""
echo "  [ok] compatible = work,vadc"

# --- 检查 3~6：设备树属性 -----------------------------------------------------
grep -q 'vref-mv = <0x708>;' "$TMP/node.txt" ||
	die "vref-mv 不是 <0x708>（1800）"
echo "  [ok] vref-mv = 1800"

grep -q 'sample-rate-hz = <0x64>;' "$TMP/node.txt" ||
	die "sample-rate-hz 不是 <0x64>（100）"
echo "  [ok] sample-rate-hz = 100"

grep -q 'wave-freq-mhz = <0x3e8>;' "$TMP/node.txt" ||
	die "wave-freq-mhz 不是 <0x3e8>（1000 mHz = 1 Hz）"
echo "  [ok] wave-freq-mhz = 1000（1 Hz）"

grep -q 'waveform = "sine";' "$TMP/node.txt" ||
	die "waveform 不是 \"sine\""
echo "  [ok] waveform = sine"

# --- 打印节点内容，方便肉眼确认 ------------------------------------------------
echo "==> merged node:"
sed 's/^/    /' "$TMP/node.txt"

echo "verify: all checks passed"
