#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把编译产物部署到板子上
#
# 默认 BOARD=root@192.168.1.100，可用环境变量覆盖：
#   BOARD=root@192.168.1.50 ./scripts/install_to_board.sh
#
# 部署内容：
#   vloop.ko -> $DEST/vloop.ko
#   vloop.dtbo -> $DEST/ + /boot/overlays/vloop.dtbo（配合 set_overlay.sh）
#   vloop_cli -> $DEST/ + /usr/bin/vloop
#   脚本 -> $DEST/scripts/
#
# 板上用法（登录后）：
#   cd /root/vloop && ./scripts/vloop_test.sh

set -euo pipefail

BOARD="${BOARD:-root@192.168.1.100}"
DEST="${DEST:-/root/vloop}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

for f in "$ROOT/out/vloop.ko" "$ROOT/out/vloop.dtbo" "$ROOT/out/vloop_cli"; do
	[ -f "$f" ] || { echo "缺少 $f，先 make" >&2; exit 1; }
done

echo "==> 部署到 $BOARD:$DEST"
ssh "$BOARD" "mkdir -p $DEST/scripts /boot/overlays /usr/bin"

scp "$ROOT/out/vloop.ko" "$ROOT/out/vloop.dtbo" "$ROOT/out/vloop_cli" "$BOARD:$DEST/"
scp "$ROOT/scripts/"*.sh "$BOARD:$DEST/scripts/"

ssh "$BOARD" "set -e
	cp $DEST/vloop.dtbo /boot/overlays/vloop.dtbo
	install -m 755 $DEST/vloop_cli /usr/bin/vloop
	chmod +x $DEST/scripts/*.sh
	echo '--- 板上文件 ---'
	ls -l $DEST $DEST/scripts
"

cat <<EOF

部署完成。接下来在板子上：

  # 1) 直接加载（不依赖设备树，用模块参数指定后端文件）
  insmod $DEST/vloop.ko backing_file=/root/vloop.img size_mb=8
  lsblk
  vloop info

  # 2) 或者用 overlay 让它开机自动加载（需要 reboot）
  $DEST/scripts/set_overlay.sh
  reboot

  # 3) 自动测试（写读校验 / mkfs.ext4 + mount / stat）
  $DEST/scripts/vloop_test.sh
EOF
