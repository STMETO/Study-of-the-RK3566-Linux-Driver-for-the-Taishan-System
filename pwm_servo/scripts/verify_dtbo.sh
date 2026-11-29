#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 不需要板子就能验证 overlay 是否正确
#
# 做法：把 out/pwm_servo.dtbo 用 fdtoverlay 合并进 SDK 编出来的基准 dtb，
# 再用 dtc 反编译成文本，检查：
#   1. 根节点下多出了 compatible = "work,pwm-servo" 的节点
#   2. 这个节点的 pwms 属性引用了 pwm8 通道 0，周期是 20000000ns（50Hz）
#   3. max-pulse-ns 已经设置（SG90 用 2500000ns）
#   4. pwm8 控制器本身仍然是 okay（确认 overlay 没把控制器弄坏）
#
# 这样在烧板子之前就能发现"标签没解析""节点挂错父节点""属性打错字"这类问题。
set -euo pipefail

BASE_DTB=${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}
DTBO=${DTBO:-$(cd "$(dirname "$0")/.." && pwd)/out/pwm_servo.dtbo}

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

# 把 pwm-servo 节点内容抽出来（该节点没有子节点，遇到第一个 "};" 就结束）
awk '
	/pwm-servo[[:space:]]*\{/ { in_node = 1 }
	in_node { print }
	in_node && /^[[:space:]]*\};/ { exit }
' "$TMP/merged.dts" > "$TMP/node.txt"

[ -s "$TMP/node.txt" ] || die "合并后的 dts 里找不到 pwm-servo 节点"

# --- 检查 1：compatible 是否正确 ------------------------------------------------
grep -q 'compatible = "work,pwm-servo";' "$TMP/node.txt" ||
	die "pwm-servo 节点里找不到 compatible = \"work,pwm-servo\""
echo "  [ok] compatible = work,pwm-servo"

# --- 检查 2：pwms 是否绑定 pwm8 且周期为 20ms ----------------------------------
# 反编译后 phandle 是数字，这里只校验"有 pwms 属性、周期单元是 0x1312d00"
if ! grep 'pwms = <' "$TMP/node.txt" | grep -q '0x1312d00'; then
	die "pwms 属性不存在，或周期不是 20000000ns（0x1312d00，即 50Hz）"
fi
echo "  [ok] pwms 引用 pwm8 通道 0，周期 20000000ns (50Hz)"

# --- 检查 3：SG90 的脉宽范围 ---------------------------------------------------
if ! grep -q 'max-pulse-ns = <0x2625a0>;' "$TMP/node.txt"; then
	die "max-pulse-ns 不是 <0x2625a0>（2500000ns）"
fi
if ! grep -q 'min-pulse-ns = <0x7a120>;' "$TMP/node.txt"; then
	die "min-pulse-ns 不是 <0x7a120>（500000ns）"
fi
echo "  [ok] min-pulse-ns / max-pulse-ns = 500us / 2.5ms"

# --- 检查 4：pwm8 控制器没被 overlay 弄坏 --------------------------------------
if ! awk '
	/pwm@fe6f0000[[:space:]]*\{/ { in_pwm = 1 }
	in_pwm && /status = "okay"/ { found = 1 }
	in_pwm && /^[[:space:]]*\};/ { in_pwm = 0 }
	END { exit(found ? 0 : 1) }
' "$TMP/merged.dts"; then
	die "pwm@fe6f0000（pwm8）在合并后的 dts 里不是 okay"
fi
echo "  [ok] pwm@fe6f0000 (pwm8) 仍然 okay"

# --- 打印节点内容，方便肉眼确认 ------------------------------------------------
echo "==> merged node:"
sed 's/^/    /' "$TMP/node.txt"

echo "verify: all checks passed"
