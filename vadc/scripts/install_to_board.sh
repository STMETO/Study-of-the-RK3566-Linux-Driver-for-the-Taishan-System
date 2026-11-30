#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把驱动、overlay、CLI 传到板子上
#
# 用法：
#   BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
#
# 做的事：
#   1. scp vadc.ko / vadc.dtbo / vadc_cli 到板子的 /root/vadc
#   2. 把 dtbo 放进 /boot/overlays/
#   3. 把 CLI 装到 /usr/bin/vadc（方便直接敲）
#   4. 提示你改 /boot/ubootEnv.txt 并重启
set -euo pipefail

BOARD=${BOARD:-root@192.168.1.100}
DEST=${DEST:-/root/vadc}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/out

KO=$OUT/vadc.ko
DTBO=$OUT/vadc.dtbo
CLI=$OUT/vadc_cli

die() {
	echo "install: $*" >&2
	exit 1
}

[ -f "$KO" ]   || die "找不到 $KO，先在宿主机上 make"
[ -f "$DTBO" ] || die "找不到 $DTBO，先在宿主机上 make"
[ -f "$CLI" ]  || die "找不到 $CLI，先在宿主机上 make"

echo "==> 目标板: $BOARD"
echo "==> 设备端目录: $DEST"

ssh "$BOARD" "mkdir -p '$DEST'"

echo "==> 拷贝文件"
scp -q "$KO" "$DTBO" "$CLI" "$BOARD:$DEST/"
scp -q "$ROOT/scripts/set_overlay.sh" "$ROOT/scripts/vadc_test.sh" "$BOARD:$DEST/"

echo "==> 板端安装"
ssh "$BOARD" "
	set -e
	mkdir -p /boot/overlays
	cp '$DEST/vadc.dtbo' /boot/overlays/
	cp '$DEST/vadc_cli' /usr/bin/vadc
	chmod +x /usr/bin/vadc '$DEST/set_overlay.sh' '$DEST/vadc_test.sh'
	echo '  /boot/overlays/vadc.dtbo 已就位'
	echo '  /usr/bin/vadc 已就位'
"

cat <<EOF

==> 完成。接下来在板子上做：

  1) 让 U-Boot 启动时叠加 overlay：
       $DEST/set_overlay.sh            # 自动改 /boot/ubootEnv.txt
     改完 sync && reboot。

  2) 重启后确认设备树里有节点：
       ls /proc/device-tree/ | grep vadc
       cat /proc/device-tree/vadc/compatible

  3) 加载驱动并测试（一键脚本）：
       $DEST/vadc_test.sh

     或者手动：
       insmod $DEST/vadc.ko
       dmesg | tail
       vadc info                     # 设备路径、参数、4 个通道的读数
       vadc read 0                   # 读一次通道 0
       vadc set-waveform triangle    # 换波形
       vadc set-freq 2               # 波形 2 Hz
       vadc dac 900                  # DAC 输出 900 mV
       vadc buf 10                   # 读 10 条缓冲记录（时间戳 + 4 通道）

  卸载：
       rmmod vadc
EOF
