#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把 vpair 工程的产物 scp 到板子并放好位置
#
# 用法：
#   ./scripts/install_to_board.sh                 # 默认 root@192.168.1.100
#   BOARD=root@192.168.1.200 ./scripts/install_to_board.sh
#
# 板端布局：
#   /root/vpair/            ko、dtbo、cli、脚本
#   /boot/overlays/         放 vpair.dtbo（挂 overlay 用）
#   /usr/bin/vpair_cli      命令行工具（可选）

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BOARD="${BOARD:-root@192.168.1.100}"
DEST="${DEST:-/root/vpair}"

for f in "$ROOT/out/vpair.ko" "$ROOT/out/vpair.dtbo" "$ROOT/out/vpair_cli"; do
	[ -f "$f" ] || { echo "缺少 $f，先在本机 make" >&2; exit 1; }
done

echo "==> scp 到 $BOARD:$DEST"
ssh "$BOARD" "mkdir -p $DEST /boot/overlays"

scp "$ROOT/out/vpair.ko" "$ROOT/out/vpair.dtbo" "$ROOT/out/vpair_cli" "$BOARD:$DEST/"
scp "$ROOT/scripts/vpair_test.sh" "$ROOT/scripts/set_overlay.sh" "$BOARD:$DEST/"

echo "==> 板上就位"
ssh "$BOARD" "cp $DEST/vpair.dtbo /boot/overlays/ && \
	install -m 755 $DEST/vpair_cli /usr/bin/vpair_cli && \
	chmod +x $DEST/*.sh && \
	echo 已安装: && ls -l $DEST && ls -l /boot/overlays/vpair.dtbo"

cat <<'EOF'

下一步（在板子上）：
  1) 不挂 overlay 直接用：
       cd /root/vpair && insmod vpair.ko pairs=1
  2) 或者挂 overlay 开机自动 probe：
       /root/vpair/set_overlay.sh && reboot
  3) 跑测试：
       /root/vpair/vpair_test.sh
EOF
