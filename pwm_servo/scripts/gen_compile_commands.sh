#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# gen_compile_commands.sh - 生成 clangd 用的 compile_commands.json
#
# 为什么需要它：
#   clangd 不是"猜"代码怎么编译的，它需要一个编译数据库，里面记录每个源文件
#   真实的编译命令（-I 头文件路径、-D 宏定义、-include 强制包含、-std=...）。
#   内核模块的编译参数有几百个，手写不现实，所以这里玩了个小技巧：
#     1. 把源码拷进临时目录
#     2. 用 V=1 真正编译一次，把完整命令行打印到日志
#     3. 从日志里把 pwm_servo.c 那条 gcc 命令抠出来
#     4. 把临时路径替换成真实路径，写进 JSON
#   CLI 那个 C 文件参数很简单，直接手写。
#
# 生成的 compile_commands.json 是绝对路径，换机器/换 SDK 路径后要重跑
# （make compdb）。它已被 .gitignore 忽略，不提交。
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

SDK=${SDK:-/build/sdk}
KERNEL_DIR=${KERNEL_DIR:-$SDK/kernel}
ARCH=${ARCH:-arm64}
CROSS_COMPILE=${CROSS_COMPILE:-$SDK/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-}

[ -f "$KERNEL_DIR/Makefile" ] || { echo "找不到内核源码: $KERNEL_DIR" >&2; exit 1; }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# 从一份编译日志里抠出编译某个源文件的命令行，
# 并把临时的 staging 路径换成真实源码目录
grab_cmd() {
	local log=$1 src=$2 stage=$3 real_dir=$4

	local line
	line=$(grep -E '[[:space:]]-c[[:space:]]' "$log" | grep -- "$src" | tail -n 1) || true
	[ -n "$line" ] || { echo "没能从编译日志里找到 $src 的编译命令" >&2; exit 1; }

	# 去掉可能存在的 "make[1]: " 前缀
	line=${line#*: }

	printf '%s' "$line" \
		| sed "s#$stage#$real_dir#g" \
		| sed -E 's#-o [^ ]+\.o#-o /dev/null#'
}

# --- 1. 驱动模块 ---------------------------------------------------------------
STAGE=$WORK/stage
mkdir -p "$STAGE"
cp "$ROOT/drivers/pwm_servo/pwm_servo.c" \
   "$ROOT/drivers/pwm_servo/Kbuild" \
   "$ROOT/include/pwm_servo_uapi.h" "$STAGE/"

echo "==> 编译驱动并抓取命令行（V=1）"
LOG=$WORK/driver.log
if ! make -C "$KERNEL_DIR" M="$STAGE" ARCH="$ARCH" \
	CROSS_COMPILE="$CROSS_COMPILE" V=1 modules >"$LOG" 2>&1; then
	echo "编译失败，日志尾部：" >&2
	tail -n 40 "$LOG" >&2
	exit 1
fi
DRIVER_CMD=$(grab_cmd "$LOG" 'pwm_servo\.c' "$STAGE" "$ROOT/drivers/pwm_servo")
DRIVER_CMD="$DRIVER_CMD -I$ROOT/include"

# --- 2. 命令行工具（参数简单，手写） ------------------------------------------
CLI_CMD="gcc -O2 -Wall -Wextra -I$ROOT/include -c -o /dev/null"
APP_CMD="$CLI_CMD $ROOT/apps/pwm_servo_cli/pwm_servo_cli.c"

# 用 python3 写 JSON：命令里可能有引号、反斜杠，手工拼容易出错
python3 - "$ROOT" "$DRIVER_CMD" "$APP_CMD" <<'PY'
import json
import sys

root, driver_cmd, app_cmd = sys.argv[1:4]

entries = [
    {
        "directory": "/build/sdk/kernel",
        "file": f"{root}/drivers/pwm_servo/pwm_servo.c",
        "command": driver_cmd,
    },
    {
        "directory": f"{root}/apps/pwm_servo_cli",
        "file": f"{root}/apps/pwm_servo_cli/pwm_servo_cli.c",
        "command": app_cmd,
    },
]

with open(f"{root}/compile_commands.json", "w", encoding="utf-8") as f:
    json.dump(entries, f, indent=2, ensure_ascii=False)
    f.write("\n")
PY

echo "==> 已生成 $ROOT/compile_commands.json"
