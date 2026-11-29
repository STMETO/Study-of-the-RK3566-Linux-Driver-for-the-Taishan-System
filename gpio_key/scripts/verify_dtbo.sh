#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不需要板子就能验证 overlay 是否正确
#
# 做法：把 out/gpio_key.dtbo 用 fdtoverlay 合并进 SDK 编出来的基准 dtb，
# 再用 dtc 反编译成文本，检查：
#   1. 根节点下出现了一个名字就是 gpio-key（不带 @地址）的节点
#   2. compatible = "work,gpio-key"
#   3. key-gpios 的第一个 cell 等于 gpio3 控制器的 phandle（说明 &gpio3 标签解析对了），
#      第三个 cell 是 1（GPIO_ACTIVE_LOW）
#   4. linux,code = <0x1c>（KEY_ENTER = 28）
#   5. debounce-ms = <0x14>（20ms）
#
# 这样在烧板子之前就能发现"标签没解析""节点挂错父节点""属性打错字"这类问题。
set -euo pipefail

BASE_DTB=${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}
DTBO=${DTBO:-$(cd "$(dirname "$0")/.." && pwd)/out/gpio_key.dtbo}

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

# 把 gpio-key 节点内容抽出来（该节点没有子节点，遇到第一个 "};" 就结束）
awk '
	/^[[:space:]]*gpio-key[[:space:]]*\{/ { in_node = 1 }
	in_node { print }
	in_node && /^[[:space:]]*\};/ { exit }
' "$TMP/merged.dts" > "$TMP/node.txt"

[ -s "$TMP/node.txt" ] || die "合并后的 dts 里找不到 gpio-key 节点"

# --- 检查 1：节点名不带 @地址，说明它确实挂成了根节点下的平台设备 ---------------
if grep -q 'gpio-key@' "$TMP/node.txt"; then
	die "gpio-key 节点带了 @地址，说明挂错位置了（本工程不带 reg，应该是平台设备）"
fi
echo "  [ok] 根节点下存在平台设备节点 gpio-key（无 @地址）"

# --- 检查 2：compatible -------------------------------------------------------
grep -q 'compatible = "work,gpio-key";' "$TMP/node.txt" ||
	die "gpio-key 节点里找不到 compatible = \"work,gpio-key\""
echo "  [ok] compatible = work,gpio-key"

# --- 检查 3：key-gpios 绑定的是 gpio3，且是低电平有效 -------------------------
GPIO3_PHANDLE=$(awk '
	/gpio@fe760000[[:space:]]*\{/ { in_gpio = 1 }
	in_gpio && /phandle = </ { gsub(/.*phandle = <|>;.*/, ""); print; exit }
' "$TMP/merged.dts")

[ -n "$GPIO3_PHANDLE" ] || die "合并后的 dts 里找不到 gpio@fe760000 的 phandle"

if ! grep -qE "key-gpios = <0x0*${GPIO3_PHANDLE#0x} [^>]*0x0*1>;" "$TMP/node.txt"; then
	die "key-gpios 不是 <gpio3 phandle> <引脚> <1>，实际内容：$(grep 'key-gpios' "$TMP/node.txt" || echo 无)"
fi
echo "  [ok] key-gpios 引用 gpio@fe760000 (phandle ${GPIO3_PHANDLE})，低电平有效"

# --- 检查 4：键码 -------------------------------------------------------------
grep -q 'linux,code = <0x1c>;' "$TMP/node.txt" ||
	die "linux,code 不是 <0x1c>（KEY_ENTER = 28）"
echo "  [ok] linux,code = 28 (KEY_ENTER)"

# --- 检查 5：消抖时间 ---------------------------------------------------------
grep -q 'debounce-ms = <0x14>;' "$TMP/node.txt" ||
	die "debounce-ms 不是 <0x14>（20ms）"
echo "  [ok] debounce-ms = 20"

# --- 打印节点内容，方便肉眼确认 ------------------------------------------------
echo "==> merged node:"
sed 's/^/    /' "$TMP/node.txt"

echo "verify: all checks passed"
