#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh —— 将 gmac1 产物部署到开发板（默认只部署，不自动改 overlay）
#
# 用法：
#   ./scripts/install_to_board.sh
#   BOARD=root@192.168.1.200 ./scripts/install_to_board.sh

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BOARD="${BOARD:-root@192.168.1.100}"
DEST="${DEST:-/root/gmac1}"

for f in "$ROOT/out/gmac1.ko" "$ROOT/out/gmac1.dtbo" "$ROOT/out/gmac1_cli"; do
	[ -f "$f" ] || { echo "缺少 $f，请先执行 make" >&2; exit 1; }
done

echo "==> 正在部署到 $BOARD:$DEST"
ssh "$BOARD" "mkdir -p $DEST"

scp "$ROOT/out/gmac1.ko" "$ROOT/out/gmac1.dtbo" "$ROOT/out/gmac1_cli" "$BOARD:$DEST/"
scp "$ROOT/scripts/gmac1_test.sh" "$ROOT/scripts/set_overlay.sh" "$BOARD:$DEST/"

ssh "$BOARD" "install -m 755 $DEST/gmac1_cli /usr/bin/gmac1_cli && \
	chmod +x $DEST/*.sh && \
	ls -l $DEST"

cat <<'EOF'

板端安全诊断（不替换 eth0，不影响 SSH）：
  /root/gmac1/gmac1_test.sh
  # 或手动运行：
  gmac1_cli info eth0
  gmac1_cli phy-dump eth0
EOF
