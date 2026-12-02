#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# gen_compile_commands.sh - 生成 clangd 用的 compile_commands.json
#
# 为什么需要它：clangd 只认编译数据库，不认 .clangd 里的 -I。
# 内核模块的编译参数只有 kbuild 自己知道（一堆 -D__KERNEL__、-include
# 配置头、-I 架构目录），所以这里"真编一次"，从 V=1 日志里把 gcc 命令行
# 抓出来，改写掉临时目录、输出文件，再写成 json。
#
# 生成两条记录：
#   1. drivers/vblk/vblk.c      用内核 gcc 的完整参数
#   2. apps/vblk_cli/vblk_cli.c 用交叉 gcc 的普通用户态参数
#
# 注意：compile_commands.json 被 .gitignore 忽略，换机器后要重新 make compdb。
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
SDK=${SDK:-/build/sdk}
KERNEL_DIR=${KERNEL_DIR:-$SDK/kernel}
ARCH=${ARCH:-arm64}
CROSS_COMPILE=${CROSS_COMPILE:-$SDK/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-}
CC=${CROSS_COMPILE}gcc

OUT="$HERE/compile_commands.json"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

echo "== 编译一次驱动，抓取 kbuild 的真实命令行 =="
STAGE="$TMP/stage"
mkdir -p "$STAGE"
cp "$HERE/drivers/vblk/vblk.c" "$HERE/drivers/vblk/Kbuild" "$HERE/include/vblk_uapi.h" "$STAGE"/

make -C "$KERNEL_DIR" M="$STAGE" ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" \
	V=1 modules > "$TMP/build.log" 2>&1 || {
	echo "编译失败，日志尾部：" >&2
	tail -30 "$TMP/build.log" >&2
	exit 1
}

# 找出真正编译 vblk.c 的那一行（V=1 会把完整 gcc 命令行打出来）
RAW=$(grep -E '(^| )-c .*vblk\.c' "$TMP/build.log" | head -n1)
[ -n "$RAW" ] || { echo "日志里没找到编译 vblk.c 的命令" >&2; exit 1; }

# 把临时 staging 路径换回真实的工程路径，输出目标换成 /dev/null，
# 再补一个真实的 include 目录（驱动里 #include "vblk_uapi.h"）
CMD=$(printf '%s' "$RAW" \
	| sed "s#$STAGE#$HERE/drivers/vblk#g" \
	| sed 's#-o [^ ]*vblk\.o#-o /dev/null#g')
# 防止重复追加
case "$CMD" in
	*"-I$HERE/include"*) ;;
	*) CMD="$CMD -I$HERE/include" ;;
esac

echo "== 生成 compile_commands.json =="
python3 - "$OUT" "$HERE" "$CMD" "$CC" <<'PY'
import json, sys

out, root, driver_cmd, cc = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]

cli_cmd = (f"{cc} -O2 -Wall -Wextra -static -s -I{root}/include "
           f"-c -o /dev/null {root}/apps/vblk_cli/vblk_cli.c")

db = [
    {
        "directory": "/build/sdk/kernel",
        "file": f"{root}/drivers/vblk/vblk.c",
        "command": driver_cmd,
    },
    {
        "directory": f"{root}/apps/vblk_cli",
        "file": f"{root}/apps/vblk_cli/vblk_cli.c",
        "command": cli_cmd,
    },
]

with open(out, "w", encoding="utf-8") as f:
    json.dump(db, f, indent=2, ensure_ascii=False)
    f.write("\n")

print(f"写出 {out}（{len(db)} 条记录）")
PY
