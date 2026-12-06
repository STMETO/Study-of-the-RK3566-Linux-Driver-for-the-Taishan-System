#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# gen_compile_commands.sh - 生成 clangd 用的 compile_commands.json
#
# 为什么需要它：
#   clangd 默认只能"猜"内核模块的编译参数，宏和 include 路径都猜不全，
#   于是 #include "vloop_uapi.h"、VLOOP_IOC_* 都跳不过去。
#   这个脚本让 kbuild 用 V=1 真编一次，把命令行抓下来，
#   改写成本地路径后写成 compile_commands.json，clangd 直接读它。
#
# 用法：make compdb（或直接 scripts/gen_compile_commands.sh）

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${SDK:-/build/sdk}"
KERNEL_DIR="$SDK/kernel"
CROSS_COMPILE="$SDK/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-"
CC="${CROSS_COMPILE}gcc"
ARCH=arm64

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

# 从 V=1 的编译日志里抓某源文件的编译命令，并把 staging 路径换回真实源码目录
# 用法: grab_cmd <logfile> <staging 里的源文件名> <staging 目录> <真实目录>
grab_cmd() {
	local log="$1" src="$2" stage="$3" real_dir="$4"
	local line

	line="$(grep -F " -c " "$log" | grep -F "$src" | tail -n 1)"
	[ -n "$line" ] || { echo "抓不到 $src 的编译命令" >&2; exit 1; }

	echo "$line" |
		sed "s#${stage}#${real_dir}#g" |
		sed -E 's#-o [^ ]*\.o#-o /dev/null#g'
}

# ---- 1) 驱动：真编一次，把 V=1 的输出存到日志文件 ----
STAGE="$TMP/ko"
mkdir -p "$STAGE"
cp "$ROOT/drivers/vloop/vloop.c" "$ROOT/drivers/vloop/Kbuild" "$ROOT/include/vloop_uapi.h" "$STAGE"/

LOG="$TMP/ko.log"
make -C "$KERNEL_DIR" M="$STAGE" ARCH=$ARCH CROSS_COMPILE="$CROSS_COMPILE" V=1 modules >"$LOG" 2>&1 \
	|| { echo "驱动编译失败，日志如下：" >&2; tail -40 "$LOG" >&2; exit 1; }

DRV_CMD="$(grab_cmd "$LOG" "$STAGE/vloop.c" "$STAGE" "$ROOT/drivers/vloop")"

# 关键一步：驱动源码里是 #include "vloop_uapi.h"，而头文件在工程的 include/ 下，
# 真实编译时是把头文件和 .c 一起拷进 staging 才找到的；clangd 在源码目录里编译，
# 必须显式补 -I<工程>/include，否则整份头文件解析失败（宏全红、跳转全断）。
DRV_CMD="$DRV_CMD -I$ROOT/include"

# ---- 2) 用户态 CLI：命令行我们自己拼（clangd 只需要 include 路径与语言标准） ----
CLI_CMD="$CC -O2 -Wall -Wextra -std=gnu11 -I$ROOT/include -c -o /dev/null $ROOT/apps/vloop_cli/vloop_cli.c"

ROOT="$ROOT" KERNEL_DIR="$KERNEL_DIR" DRV_CMD="$DRV_CMD" CLI_CMD="$CLI_CMD" \
python3 - <<'PY'
import json, os

root = os.environ["ROOT"]
kernel = os.environ["KERNEL_DIR"]

entries = [
    {
        "directory": kernel,
        "file": os.path.join(root, "drivers/vloop/vloop.c"),
        "command": os.environ["DRV_CMD"],
    },
    {
        "directory": root,
        "file": os.path.join(root, "apps/vloop_cli/vloop_cli.c"),
        "command": os.environ["CLI_CMD"],
    },
]

out = os.path.join(root, "compile_commands.json")
with open(out, "w") as f:
    json.dump(entries, f, indent=2)
    f.write("\n")

print(f"已写入 {out}（{len(entries)} 条记录）")
PY
