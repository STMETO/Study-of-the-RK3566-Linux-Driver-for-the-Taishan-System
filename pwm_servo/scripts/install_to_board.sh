#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# install_to_board.sh - 把驱动、overlay、CLI 传到板子上
#
# 用法：
#   BOARD=root@192.168.1.100 ./scripts/install_to_board.sh
#
# 做的事：
#   1. scp pwm_servo.ko / pwm_servo.dtbo / pwm_servo_cli 到板子的 /root/pwm_servo
#   2. 把 dtbo 放进 /boot/overlays/
#   3. 把 CLI 装到 /usr/bin/pwm_servo（方便直接敲）
#   4. 提示你改 /boot/ubootEnv.txt 并重启
set -euo pipefail

BOARD=${BOARD:-root@192.168.1.100}
DEST=${DEST:-/root/pwm_servo}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/out

KO=$OUT/pwm_servo.ko
DTBO=$OUT/pwm_servo.dtbo
CLI=$OUT/pwm_servo_cli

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
scp -q "$ROOT/scripts/set_overlay.sh" "$ROOT/scripts/servo_demo.sh" "$BOARD:$DEST/"

echo "==> 板端安装"
ssh "$BOARD" "
	set -e
	mkdir -p /boot/overlays
	cp '$DEST/pwm_servo.dtbo' /boot/overlays/
	cp '$DEST/pwm_servo_cli' /usr/bin/pwm_servo
	chmod +x /usr/bin/pwm_servo '$DEST/set_overlay.sh' '$DEST/servo_demo.sh'
	echo '  /boot/overlays/pwm_servo.dtbo 已就位'
	echo '  /usr/bin/pwm_servo 已就位'
"

cat <<EOF

==> 接线（SG90 舵机）：
    棕线 / 黑线  ->  GND（板子上的 GND，和舵机电源共地）
    红线        ->  外部 5V 电源正极（不要用板子的 3.3V，也不建议从板子取 5V）
    橙线 / 黄线  ->  GPIO3_B1（pwm8 默认 m0 复用脚），这是 PWM 信号
    舵机电源和板子必须共地，否则信号电平没有参考点。

==> 完成。接下来在板子上做：

  1) 让 U-Boot 启动时叠加 overlay（二选一）：
       $DEST/set_overlay.sh            # 自动改 /boot/ubootEnv.txt
     或者把 pwm_servo.dtbo 烘进整颗 dtb（make dtb 后替换 boot.img 里的 dtb）。
     改完重启。

  2) 重启后确认设备树里有节点：
       ls /proc/device-tree/ | grep pwm-servo
       cat /proc/device-tree/pwm-servo/compatible

  3) 加载驱动并测试：
       insmod $DEST/pwm_servo.ko
       dmesg | tail
       ls -l /dev/pwm_servo
       pwm_servo info
       pwm_servo set 50 7.5%      # 舵机中位
       pwm_servo sweep 0 180 5 20 # 扫动

  4) 示波器观察频率（探头接 GPIO3_B1，地夹 GND）：
       pwm_servo set 1000 30%     # 1kHz、30% 占空比
       pwm_servo set 200 50%      # 200Hz、50%

  卸载：
       rmmod pwm_servo
EOF
