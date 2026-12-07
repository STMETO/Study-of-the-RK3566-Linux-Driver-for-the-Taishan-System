#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把编译产物部署到板子上
#
# 默认 BOARD=root@192.168.1.100，可用环境变量覆盖：
#   BOARD=root@192.168.1.50 ./scripts/install_to_board.sh
#
# 部署内容：
#   can0.ko   -> $DEST/can0.ko
#   can0.dtbo -> $DEST/ + /boot/overlays/can0.dtbo（配合 set_overlay.sh）
#   can0_cli  -> $DEST/ + /usr/bin/can0_cli
#   脚本      -> $DEST/scripts/
#
# 板上用法（登录后）：
#   cd /root/can0 && ./scripts/set_overlay.sh && reboot
#   cd /root/can0 && ./scripts/can0_test.sh

set -euo pipefail

BOARD="${BOARD:-root@192.168.1.100}"
DEST="${DEST:-/root/can0}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

for f in "$ROOT/out/can0.ko" "$ROOT/out/can0.dtbo" "$ROOT/out/can0_cli"; do
	[ -f "$f" ] || { echo "缺少 $f，先 make" >&2; exit 1; }
done

echo "==> 部署到 $BOARD:$DEST"
ssh "$BOARD" "mkdir -p $DEST/scripts /boot/overlays /usr/bin"

scp "$ROOT/out/can0.ko" "$ROOT/out/can0.dtbo" "$ROOT/out/can0_cli" "$BOARD:$DEST/"
scp "$ROOT/scripts/"*.sh "$BOARD:$DEST/scripts/"

ssh "$BOARD" "set -e
	cp $DEST/can0.dtbo /boot/overlays/can0.dtbo
	install -m 755 $DEST/can0_cli /usr/bin/can0_cli
	chmod +x $DEST/scripts/*.sh
	echo '--- 板上文件 ---'
	ls -l $DEST $DEST/scripts
"

cat <<EOF

部署完成。接下来在板子上：

  # 1) 让 overlay 生效（必须，CAN0 依赖 DT 里的 reg/clocks/interrupts）
  cd $DEST && ./scripts/set_overlay.sh && reboot

  # 2) 重启后加载驱动并配置 500k + 硬件回环
  ./scripts/can0_test.sh

  # 手动流程：
  insmod $DEST/can0.ko
  ip link set can0 type can bitrate 500000 loopback on
  ip link set can0 up
  can0_cli send 123#1122334455667788
  can0_cli recv --count 1 --timeout 2000
  ip -s -d link show can0
EOF
