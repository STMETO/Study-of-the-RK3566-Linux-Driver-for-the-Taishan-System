#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh —— 将编译产物与板端脚本部署到泰山派开发板
#
# 用法：
#   ./scripts/install_to_board.sh
#   BOARD=root@192.168.1.200 ./scripts/install_to_board.sh

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BOARD="${BOARD:-root@192.168.1.100}"
DEST="${DEST:-/root/vnet}"

for f in "$ROOT/out/vnet.ko" "$ROOT/out/vnet.dtbo" "$ROOT/out/vnet_cli"; do
	[ -f "$f" ] || { echo "缺少 $f，请先在工程根目录执行 make" >&2; exit 1; }
done

echo "==> 正在部署到 $BOARD:$DEST"
ssh "$BOARD" "mkdir -p $DEST /boot/overlays"

scp "$ROOT/out/vnet.ko" "$ROOT/out/vnet.dtbo" "$ROOT/out/vnet_cli" "$BOARD:$DEST/"
scp "$ROOT/scripts/vnet_test.sh" "$ROOT/scripts/set_overlay.sh" "$BOARD:$DEST/"

ssh "$BOARD" "cp $DEST/vnet.dtbo /boot/overlays/ && \
	install -m 755 $DEST/vnet_cli /usr/bin/vnet_cli && \
	chmod +x $DEST/*.sh && \
	ls -l $DEST /boot/overlays/vnet.dtbo"

cat <<'EOF'

板端快速验证步骤：
  1) 免重启直接加载：insmod /root/vnet/vnet.ko pairs=1
  2) 或挂 overlay：  /root/vnet/set_overlay.sh && reboot
  3) 运行自动测试：  /root/vnet/vnet_test.sh
EOF
