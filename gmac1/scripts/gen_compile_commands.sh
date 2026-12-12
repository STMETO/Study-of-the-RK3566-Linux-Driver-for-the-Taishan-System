#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# gen_compile_commands.sh —— 生成 clangd 代码跳转所需的 compile_commands.json
#
# 说明：
#   除了驱动源码 drivers/gmac1/gmac1.c 与用户态 apps/gmac1_cli/gmac1_cli.c，
#   还会自动把 -I<ROOT>/include 写进驱动编译命令，保证在 gmac1.c 里点寄存器宏
#   可直接跳转到 include/gmac1_regs.h，点内核 API 可直接跳转到 /build/sdk/kernel。

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${SDK:-/build/sdk}"
KERNEL_DIR="$SDK/kernel"
CROSS_COMPILE="$SDK/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-"
CC="${CROSS_COMPILE}gcc"
ARCH=arm64

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

grab_cmd() {
	local log="$1" src="$2" stage="$3" real_dir="$4" inc_dir="$5"
	local line

	line="$(grep -F " -c " "$log" | grep -F "$src" | tail -n 1)"
	[ -n "$line" ] || { echo "未能从编译日志中提取 $src 的命令行" >&2; exit 1; }

	echo "$line" |
		sed "s#-I${stage}#-I${inc_dir}#g" |
		sed "s#${stage}#${real_dir}#g" |
		sed -E 's#-o [^ ]*\.o#-o /dev/null#g'
}

# 1) 抓取内核驱动编译命令
STAGE="$TMP/ko"
mkdir -p "$STAGE"
cp "$ROOT/drivers/gmac1/gmac1.c" "$ROOT/drivers/gmac1/Kbuild" "$ROOT/include/gmac1_regs.h" "$STAGE"/

LOG="$TMP/ko.log"
make -C "$KERNEL_DIR" M="$STAGE" ARCH=$ARCH CROSS_COMPILE="$CROSS_COMPILE" V=1 modules >"$LOG" 2>&1 \
	|| { echo "驱动编译失败，日志尾部：" >&2; tail -40 "$LOG" >&2; exit 1; }

DRV_CMD="$(grab_cmd "$LOG" "$STAGE/gmac1.c" "$STAGE" "$ROOT/drivers/gmac1" "$ROOT/include")"

# 2) 用户态 CLI 编译命令
CLI_CMD="$CC -O2 -Wall -Wextra -std=gnu11 -c -o /dev/null $ROOT/apps/gmac1_cli/gmac1_cli.c"

ROOT="$ROOT" KERNEL_DIR="$KERNEL_DIR" DRV_CMD="$DRV_CMD" CLI_CMD="$CLI_CMD" \
python3 - <<'PY'
import json, os

root = os.environ["ROOT"]
kernel = os.environ["KERNEL_DIR"]

entries = [
    {
        "directory": kernel,
        "file": os.path.join(root, "drivers/gmac1/gmac1.c"),
        "command": os.environ["DRV_CMD"],
    },
    {
        "directory": root,
        "file": os.path.join(root, "apps/gmac1_cli/gmac1_cli.c"),
        "command": os.environ["CLI_CMD"],
    },
]

out = os.path.join(root, "compile_commands.json")
with open(out, "w", encoding="utf-8") as f:
    json.dump(entries, f, indent=2)
    f.write("\n")

print(f"已生成 {out}（{len(entries)} 条记录）")
PY
