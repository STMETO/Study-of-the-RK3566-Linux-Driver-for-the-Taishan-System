# SPDX-License-Identifier: GPL-2.0
#
# rtc_sim 工程统一构建入口（泰山派 RK3566）
#
# 产物（默认写入 ./out）：
#   out/rtc_sim.ko                     内核模块（虚拟 RTC + RTC 子系统）
#   out/rtc_sim.dtbo                   设备树 overlay（根节点下加 rtc-sim 节点）
#   out/rtc_sim_cli                    用户态命令行工具（C，静态链接）
#   out/tspi-rk3566-rtc-sim.dtb        整颗板级 DTB（只在 make dtb 时生成）
#
# 中间文件全部落在 $(BUILD_DIR) 下的 mktemp 临时目录，每个目标结束就删，
# 源码目录保持干净（和前面几个工程的做法完全一致）。

SDK ?= /build/sdk
KERNEL_DIR ?= $(SDK)/kernel
ARCH ?= arm64
CROSS_COMPILE ?= $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-

CC := $(CROSS_COMPILE)gcc
DTS_CPP ?= gcc
DTC ?= dtc
FDTOVERLAY ?= fdtoverlay

BASE_DTB ?= $(KERNEL_DIR)/arch/arm64/boot/dts/rockchip/tspi-rk3566-user-v10-linux.dtb

OUT ?= $(CURDIR)/out
BUILD_DIR ?= $(CURDIR)/build

DRIVER_DIR := $(CURDIR)/drivers/rtc_sim
INCLUDE_DIR := $(CURDIR)/include
DTS_DIR := $(CURDIR)/dts
APP_DIR := $(CURDIR)/apps/rtc_sim_cli

KO := $(OUT)/rtc_sim.ko
DTBO := $(OUT)/rtc_sim.dtbo
CLI := $(OUT)/rtc_sim_cli
DTB := $(OUT)/tspi-rk3566-rtc-sim.dtb

APP_SRCS := $(APP_DIR)/rtc_sim_cli.c
APP_HDRS := $(INCLUDE_DIR)/rtc_sim_uapi.h

# 设备树预处理：overlay 里用了 /plugin/、target-path，整颗 dts 里要展开
# #include "tspi-rk3566-user-v10-linux.dts"，所以要把内核 include 与 dts 目录
# 都加进搜索路径；-nostdinc -undef -D__DTS__ 是 dtc 官方推荐的组合。
DTS_CPPFLAGS := -E -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
	-I$(KERNEL_DIR)/include \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts \
	-I$(KERNEL_DIR)/arch/arm64/boot/dts/rockchip

.PHONY: all dtb compdb verify clean help

all: $(KO) $(DTBO) $(CLI)
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

dtb: $(DTB)
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

# --- 内核模块 -----------------------------------------------------------------
# 为什么不直接 make -C $(KERNEL_DIR) M=$(DRIVER_DIR)？
#   源码目录里同时放 .c 和 Kbuild 时，kbuild 会把 .o/.cmd 写回源码目录。
#   这里把源文件和共享头一起拷进临时 staging 目录再编译，只把 .ko 搬出来。
#   注意 rtc_sim_uapi.h 也要拷：驱动里 #include "rtc_sim_uapi.h" 用的是
#   staging 目录内的相对路径。
$(KO): $(DRIVER_DIR)/rtc_sim.c $(DRIVER_DIR)/Kbuild $(INCLUDE_DIR)/rtc_sim_uapi.h
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/drv.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp "$(DRIVER_DIR)/rtc_sim.c" "$(DRIVER_DIR)/Kbuild" "$(INCLUDE_DIR)/rtc_sim_uapi.h" "$$stage/"; \
	$(MAKE) -C "$(KERNEL_DIR)" M="$$stage" ARCH="$(ARCH)" \
		CROSS_COMPILE="$(CROSS_COMPILE)" modules; \
	cp "$$stage/rtc_sim.ko" "$@"
	@echo "  KO    $@"

# --- 设备树 overlay -----------------------------------------------------------
$(DTBO): $(DTS_DIR)/rtc_sim-overlay.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/rtc_sim-overlay.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/rtc_sim.dtbo" "$$stage/rtc_sim-overlay.dts"; \
	cp "$$stage/rtc_sim.dtbo" "$@"
	@echo "  DTBO  $@"

# --- 整颗板级 DTB（备用方案） -------------------------------------------------
$(DTB): $(DTS_DIR)/tspi-rk3566-rtc-sim.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/tspi-rk3566-rtc-sim.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/tspi-rk3566-rtc-sim.dtb" "$$stage/tspi-rk3566-rtc-sim.dts"; \
	cp "$$stage/tspi-rk3566-rtc-sim.dtb" "$@"
	@echo "  DTB   $@"

# --- 用户态命令行工具（C） ----------------------------------------------------
# -I$(INCLUDE_DIR)：CLI 与驱动共用 RTC_SIM_DRIVER_NAME 等常量
# -static：板端不一定有匹配的 glibc，静态链接最稳
$(CLI): $(APP_SRCS) $(APP_HDRS)
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/app.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) -O2 -Wall -Wextra -static -s -I"$(INCLUDE_DIR)" \
		-o "$$stage/rtc_sim_cli" $(APP_SRCS); \
	cp "$$stage/rtc_sim_cli" "$@"
	@echo "  CLI   $@"

# --- clangd 编译数据库 ---------------------------------------------------------
compdb:
	@$(CURDIR)/scripts/gen_compile_commands.sh
	@echo "  CDB   $(CURDIR)/compile_commands.json"

# --- 离线验证 / 清理 ----------------------------------------------------------
# 不需要板子：把 dtbo 用 fdtoverlay 合并进 SDK 的基准 dtb，反编译后检查
# 节点位置、compatible，并确认它确实没有 reg/pinctrl/interrupts（虚拟设备）。
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" $(CURDIR)/scripts/verify_dtbo.sh
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

clean:
	rm -rf -- "$(OUT)" "$(BUILD_DIR)"

help:
	@echo "Usage: make [target] [VAR=value]"
	@echo
	@echo "Targets:"
	@echo "  all      build out/rtc_sim.ko, out/rtc_sim.dtbo, out/rtc_sim_cli (default)"
	@echo "  dtb      build out/tspi-rk3566-rtc-sim.dtb (optional full board DTB)"
	@echo "  verify   apply out/rtc_sim.dtbo to the SDK base DTB with fdtoverlay"
	@echo "  compdb   generate compile_commands.json for clangd"
	@echo "  clean    remove out/ and build/"
	@echo
	@echo "Variables: SDK, KERNEL_DIR, ARCH, CROSS_COMPILE, OUT, BUILD_DIR, BASE_DTB"
