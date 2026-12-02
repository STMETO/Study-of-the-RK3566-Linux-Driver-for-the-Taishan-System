#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# verify_dtbo.sh - 静态校验 vblk 的设备树 overlay
#
# 步骤：
#   1. fdtoverlay 把 out/vblk.dtbo 合并到基准 dtb（板的原始 dtb）
#   2. dtc 反编译成文本
#   3. 用 python3 按大括号配对抽出根节点下的 vblk 节点
#   4. 断言 7 项（其中 3 项是"反向断言"：不能有 reg/pinctrl/interrupts）
#
# 这是"没有板子也能验证设备树"的关键手段：overlay 能不能合、合进去
# 属性对不对，在 x86 宿主机上就能全部确认。
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
BASE_DTB=${BASE_DTB:-/build/sdk/kernel/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb}
DTBO=${DTBO:-$HERE/out/vblk.dtbo}

[ -f "$BASE_DTB" ] || { echo "找不到基准 dtb: $BASE_DTB" >&2; exit 1; }
[ -f "$DTBO" ] || { echo "找不到 overlay: $DTBO（先 make）" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

echo "== 合并 overlay =="
fdtoverlay -i "$BASE_DTB" -o "$TMP/merged.dtb" "$DTBO"

echo "== 反编译 =="
# 合并后的 dtb 里可能有大量无关节点，dtc 的告警直接丢掉
dtc -I dtb -O dts -o "$TMP/merged.dts" "$TMP/merged.dtb" 2>/dev/null

echo "== 断言 =="
python3 - "$TMP/merged.dts" <<'PY'
import sys, re

path = sys.argv[1]
text = open(path, encoding='utf-8', errors='replace').read()

# 在根节点下找 "vblk {"（前面恰好一个 tab，代表根节点的直接子节点）
pat = re.compile(r'^\tvblk \{', re.M)
m = pat.search(text)
if not m:
    print("[FAIL] 合并后的设备树里找不到根节点下的 vblk 节点")
    sys.exit(1)

# 从 '{' 开始按大括号配对，取出整个节点文本
start = text.index('{', m.start())
depth = 0
end = None
for i in range(start, len(text)):
    if text[i] == '{':
        depth += 1
    elif text[i] == '}':
        depth -= 1
        if depth == 0:
            end = i + 1
            break
if end is None:
    print("[FAIL] vblk 节点大括号不配对")
    sys.exit(1)

node = text[m.start():end]

fail = 0
def check(cond, msg):
    global fail
    if cond:
        print("[ok]   " + msg)
    else:
        print("[FAIL] " + msg)
        fail += 1

check(m.group(0).strip() == 'vblk {', "节点名没有 @<地址>（平台设备不需要 reg）")
check('compatible = "work,vblk"' in node, 'compatible = "work,vblk"')
check('status = "okay"' in node, 'status = "okay"')
check(re.search(r'size-mb = <0x10>', node) is not None, "size-mb = <0x10>（16 MiB）")
check('reg =' not in node, "没有 reg 属性（不是总线设备）")
check('pinctrl-0' not in node, "没有 pinctrl-0（不占用引脚）")
check('interrupts' not in node, "没有 interrupts（没有中断）")

print()
print("合并后的节点：")
print(node)
print()
if fail:
    print(f"verify: {fail} 项失败")
    sys.exit(1)
print("verify: all checks passed")
PY
