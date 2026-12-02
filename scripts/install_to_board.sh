#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把编译产物推到板子上
#
# 约定：板子已经能 ssh 登录（默认 root@192.168.1.100），
# 板端目录 /root/vblk/ 放模块、dtbo、CLI 和测试脚本。
#
# 板端总入口：/root/vblk/vblk_test.sh
set -euo pipefail

BOARD=${BOARD:-root@192.168.1.100}
DEST=${DEST:-/root/vblk}
HERE=$(cd "$(dirname "$0")/.." && pwd)

KO="$HERE/out/vblk.ko"
DTBO="$HERE/out/vblk.dtbo"
CLI="$HERE/out/vblk_cli"

for f in "$KO" "$DTBO" "$CLI"; do
	[ -f "$f" ] || { echo "缺少 $f，先在工程目录 make" >&2; exit 1; }
done

echo "== 创建板端目录 $DEST =="
ssh "$BOARD" "mkdir -p $DEST /boot/overlays"

echo "== 拷贝产物 =="
scp "$KO" "$DTBO" "$CLI" "$BOARD:$DEST/"
scp "$HERE/scripts/vblk_test.sh" "$HERE/scripts/set_overlay.sh" "$BOARD:$DEST/"

echo "== 安装 overlay 与 CLI =="
ssh "$BOARD" "set -e; \
	cp $DEST/vblk.dtbo /boot/overlays/vblk.dtbo; \
	cp $DEST/vblk_cli /usr/bin/vblk; \
	chmod +x /usr/bin/vblk $DEST/vblk_test.sh $DEST/set_overlay.sh"

echo
echo "完成。板端步骤："
echo "  1) 让 U-Boot 加载 overlay（只需一次，然后重启）："
echo "       $DEST/set_overlay.sh && reboot"
echo "  2) 重启后确认设备树里有节点："
echo "       ls /sys/firmware/devicetree/base/ | grep vblk"
echo "  3) 加载驱动："
echo "       insmod $DEST/vblk.ko"
echo "       lsblk -o NAME,SIZE,MAJ:MIN        # 应看到 vblk0 16M"
echo "  4) 一键测试："
echo "       $DEST/vblk_test.sh"
