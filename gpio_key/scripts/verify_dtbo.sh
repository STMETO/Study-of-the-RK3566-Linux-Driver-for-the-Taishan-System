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
#   6. 节点上有 pinctrl-names = "default" 和 pinctrl-0，且 pinctrl-0 指向的组
#      就是 overlay 里定义的那个引脚组（phandle 对得上）
#   7. 引脚组的 rockchip,pins = <3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>：
#      bank=3、pin=1、mux=0(GPIO)、config 的 phandle 等于基准 dtb 里
#      /pinctrl/pcfg-pull-up 的 phandle（说明确实开了内部上拉）
#
# 这样在烧板子之前就能发现"标签没解析""节点挂错父节点""属性打错字""上拉没配上"这类问题。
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

# 把根节点下的 gpio-key 节点内容抽出来（该节点没有子节点，遇到第一个 "};" 就结束）。
# 注意收紧成"行首一个 tab"：pinctrl 里也有一个名叫 gpio-key 的 function 节点，
# 它缩进更深，不能混进来。
awk '
	/^\tgpio-key \{/ { in_node = 1 }
	in_node { print }
	in_node && /^\t\};/ { exit }
' "$TMP/merged.dts" > "$TMP/node.txt"

[ -s "$TMP/node.txt" ] || die "合并后的 dts 里找不到根节点下的 gpio-key 节点"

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

# --- 检查 6/7：pinctrl 绑定 + 引脚复用 + 上拉 ---------------------------------
# 用 python3 按大括号配对解析节点，比 awk 正则可靠（overlay 合并后节点层级很深）。
python3 - "$TMP/merged.dts" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
lines = text.splitlines()

# 用大括号配对收集每个节点的起止行（dtc 输出的节点都是一个 "名字 {" 起、一个 "};" 止）
stack = []
nodes = {}
for idx, line in enumerate(lines):
    s = line.strip()
    if s.endswith("{") and "=" not in s:
        stack.append((s[:-1].strip(), idx))
    elif s == "};" and stack:
        name, start = stack.pop()
        nodes.setdefault(name, []).append((start, idx))

def body(name):
    if name not in nodes:
        return None
    start, end = nodes[name][0]
    return "\n".join(lines[start:end + 1])

def phandle(node_text):
    m = re.search(r"phandle\s*=\s*<(0x[0-9a-fA-F]+)>", node_text)
    return int(m.group(1), 16) if m else None

# 根节点下的 gpio-key（带 compatible 的那个，而不是 pinctrl 里的 function 节点）
dev = None
for start, end in nodes.get("gpio-key", []):
    chunk = "\n".join(lines[start:end + 1])
    if 'compatible = "work,gpio-key"' in chunk:
        dev = chunk
        break
if dev is None:
    sys.exit("verify: 找不到根节点下的 gpio-key 节点")

if 'pinctrl-names = "default";' not in dev:
    sys.exit('verify: gpio-key 节点缺少 pinctrl-names = "default"')

m = re.search(r"pinctrl-0\s*=\s*<(0x[0-9a-fA-F]+)>", dev)
if not m:
    sys.exit("verify: gpio-key 节点缺少 pinctrl-0")
pinctrl0 = int(m.group(1), 16)

grp = body("gpio-key-pins")
if grp is None:
    sys.exit("verify: 合并后的 dts 里找不到引脚组节点 gpio-key-pins（&pinctrl 那段没合并进来）")

grp_ph = phandle(grp)
if grp_ph != pinctrl0:
    sys.exit(
        "verify: pinctrl-0 指向 0x%x，但 gpio-key-pins 的 phandle 是 0x%x"
        % (pinctrl0, grp_ph or 0)
    )

pins = re.search(r"rockchip,pins\s*=\s*<([^>]*)>;", grp)
if not pins:
    sys.exit("verify: 引脚组里找不到 rockchip,pins")

cells = [int(x, 16) for x in pins.group(1).split()]
if len(cells) < 4:
    sys.exit("verify: rockchip,pins 的 cell 数不足 4 个：%s" % cells)

up = body("pcfg-pull-up")
up_ph = phandle(up) if up else None
if up_ph is None:
    sys.exit("verify: 基准 dtb 里找不到 /pinctrl/pcfg-pull-up 的 phandle")

want = [3, 1, 0, up_ph]  # bank3 / RK_PA1 / RK_FUNC_GPIO / pcfg_pull_up
if cells[:4] != want:
    sys.exit(
        "verify: rockchip,pins 不是 <3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>，实际 %s，期望 %s"
        % ([hex(c) for c in cells[:4]], [hex(c) for c in want])
    )

print("  [ok] pinctrl-0 -> gpio-key-pins (phandle 0x%x)，pinctrl-names = default" % grp_ph)
print(
    "  [ok] rockchip,pins = <3 RK_PA1 RK_FUNC_GPIO &pcfg_pull_up>"
    "（bank=3/GPIO3，pin=1/GPIO3_A1，mux=0/GPIO，pull-up phandle=0x%x）" % up_ph
)
PY

# --- 打印节点内容，方便肉眼确认 ------------------------------------------------
echo "==> merged node:"
sed 's/^/    /' "$TMP/node.txt"

echo "verify: all checks passed"
