#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把驱动、overlay、CLI 传到板子上
#
# 用法：
#   BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
#
# 做的事：
#   1. scp wdt_sim.ko / wdt_sim.dtbo / wdt_sim_cli 到板子的 /root/wdt_sim
#   2. 把 dtbo 放进 /boot/overlays/
#   3. 把 CLI 装到 /usr/bin/wdt_sim（方便直接敲）
#   4. 提示你改 /boot/ubootEnv.txt 并重启
set -euo pipefail

BOARD=${BOARD:-root@192.168.1.100}
DEST=${DEST:-/root/wdt_sim}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/out

KO=$OUT/wdt_sim.ko
DTBO=$OUT/wdt_sim.dtbo
CLI=$OUT/wdt_sim_cli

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
scp -q "$ROOT/scripts/set_overlay.sh" "$ROOT/scripts/wdt_test.sh" "$BOARD:$DEST/"

echo "==> 板端安装"
ssh "$BOARD" "
	set -e
	mkdir -p /boot/overlays
	cp '$DEST/wdt_sim.dtbo' /boot/overlays/
	cp '$DEST/wdt_sim_cli' /usr/bin/wdt_sim
	chmod +x /usr/bin/wdt_sim '$DEST/set_overlay.sh' '$DEST/wdt_test.sh'
	echo '  /boot/overlays/wdt_sim.dtbo 已就位'
	echo '  /usr/bin/wdt_sim 已就位'
"

cat <<EOF

==> 说明：
    本驱动是纯虚拟设备，不需要接线、不需要外部模块。
    板载真实的看门狗是 RK3566 的 DW watchdog（/dev/watchdog，id 0），
    本驱动会额外注册 /dev/watchdog1。

    注意：本模拟设备默认**超时不会复位板子**（reset_on_timeout=0），
    只在 dmesg 里打印 "the dog is barking" 并累加统计。
    想体验真复位，insmod 时加参数：
        insmod wdt_sim.ko reset_on_timeout=1

==> 完成。接下来在板子上做：

  1) 让 U-Boot 启动时叠加 overlay：
       $DEST/set_overlay.sh            # 自动改 /boot/ubootEnv.txt
     改完 sync && reboot。

  2) 重启后确认设备树里有节点：
       ls /proc/device-tree/ | grep wdt-sim
       cat /proc/device-tree/wdt-sim/compatible

  3) 加载驱动并测试（一键脚本）：
       $DEST/wdt_test.sh

     或者手动：
       insmod $DEST/wdt_sim.ko
       dmesg | tail                       # 应看到 registered as watchdog1
       wdt_sim list                       # 同时列出 watchdog0（dw_wdt）和 watchdog1
       wdt_sim info                       # identity = wdt_sim virtual watchdog
       wdt_sim timeout 5                  # 改超时
       wdt_sim timeleft
       wdt_sim ping                       # 喂狗
       wdt_sim keepalive -i 1 -d 10       # 连喂 10 秒
       wdt_sim test-timeout -w 5          # 不喂狗等超时（默认只打印不重启）
       wdt_sim stat                       # pings / timeouts / expired
       wdt_sim magic-off                  # 演示 magic close

  卸载：
       rmmod wdt_sim
EOF
