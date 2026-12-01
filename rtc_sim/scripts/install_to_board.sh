#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把驱动、overlay、CLI 传到板子上
#
# 用法：
#   BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
#
# 做的事：
#   1. scp rtc_sim.ko / rtc_sim.dtbo / rtc_sim_cli 到板子的 /root/rtc_sim
#   2. 把 dtbo 放进 /boot/overlays/
#   3. 把 CLI 装到 /usr/bin/rtc_sim（方便直接敲）
#   4. 提示你改 /boot/ubootEnv.txt 并重启
set -euo pipefail

BOARD=${BOARD:-root@192.168.1.100}
DEST=${DEST:-/root/rtc_sim}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/out

KO=$OUT/rtc_sim.ko
DTBO=$OUT/rtc_sim.dtbo
CLI=$OUT/rtc_sim_cli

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
scp -q "$ROOT/scripts/set_overlay.sh" "$ROOT/scripts/rtc_test.sh" "$BOARD:$DEST/"

echo "==> 板端安装"
ssh "$BOARD" "
	set -e
	mkdir -p /boot/overlays
	cp '$DEST/rtc_sim.dtbo' /boot/overlays/
	cp '$DEST/rtc_sim_cli' /usr/bin/rtc_sim
	chmod +x /usr/bin/rtc_sim '$DEST/set_overlay.sh' '$DEST/rtc_test.sh'
	echo '  /boot/overlays/rtc_sim.dtbo 已就位'
	echo '  /usr/bin/rtc_sim 已就位'
"

cat <<EOF

==> 说明：
    本驱动是纯虚拟设备，不需要接线、不需要外部模块。
    板载真实的 RTC 在 RK809 PMIC 里（/dev/rtc0），本驱动会额外注册 /dev/rtc1。

==> 完成。接下来在板子上做：

  1) 让 U-Boot 启动时叠加 overlay：
       $DEST/set_overlay.sh            # 自动改 /boot/ubootEnv.txt
     改完 sync && reboot。

  2) 重启后确认设备树里有节点：
       ls /proc/device-tree/ | grep rtc-sim
       cat /proc/device-tree/rtc-sim/compatible

  3) 加载驱动并测试（一键脚本）：
       $DEST/rtc_test.sh

     或者手动：
       insmod $DEST/rtc_sim.ko
       dmesg | tail                       # 应看到 registered as rtc1
       rtc_sim list                       # 列出所有 rtc，找 name 含 rtc-sim 的
       rtc_sim info                       # 看 date/time/since_epoch/wakealarm
       rtc_sim get
       rtc_sim set 2026-01-01 00:00:00
       rtc_sim get

       # 闹钟（5 秒后）：
       rtc_sim alarm set +5
       rtc_sim watch                      # 阻塞等 RTC_AF 事件
       rtc_sim alarm show

       # 1Hz 更新中断（RTC_UIE 由核心实现）：
       rtc_sim uie on
       rtc_sim watch --count 3            # 每秒一条 UF
       rtc_sim uie off

       # 与板载真实 RTC 对照：
       hwclock -r -f /dev/rtc0 || cat /sys/class/rtc/rtc0/time

  卸载：
       rmmod rtc_sim
EOF
