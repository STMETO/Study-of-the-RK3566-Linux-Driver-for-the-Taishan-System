# SPDX-License-Identifier: GPL-2.0
#
# vadc 工程统一构建入口（泰山派 RK3566）
#
# 产物（默认写入 ./out）：
#   out/vadc.ko                    内核模块（虚拟 ADC/DAC 的 IIO 驱动）
#   out/vadc.dtbo                  设备树 overlay（根节点下加 vadc 节点）
#   out/vadc_cli                   用户态命令行工具（C，静态链接）
#   out/tspi-rk3566-vadc.dtb       整颗板级 DTB（只在 make dtb 时生成）
#
# 与前面几个工程完全一样的做法：Kbuild / cpp / dtc / gcc 的中间文件全部落在
# $(BUILD_DIR) 下的 mktemp 临时目录，每个目标结束就删，源码目录保持干净。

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

DRIVER_DIR := $(CURDIR)/drivers/vadc
INCLUDE_DIR := $(CURDIR)/include
DTS_DIR := $(CURDIR)/dts
APP_DIR := $(CURDIR)/apps/vadc_cli

KO := $(OUT)/vadc.ko
DTBO := $(OUT)/vadc.dtbo
CLI := $(OUT)/vadc_cli
DTB := $(OUT)/tspi-rk3566-vadc.dtb

APP_SRCS := $(APP_DIR)/vadc_cli.c
APP_HDRS := $(INCLUDE_DIR)/vadc_uapi.h

# 设备树预处理：
#   - overlay 里用到了 RK 的头文件宏（本工程其实只用到字符串和数字），
#     但仍按惯例把内核 include 与 dts 目录加进搜索路径，方便以后加 pinctrl；
#   - -nostdinc -undef -D__DTS__ 是 dtc 官方推荐的一套。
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
# 把 .c / Kbuild / 共享头文件拷进临时 staging 目录再编译，只把 .ko 搬出来，
# 避免内核的 out-of-tree 编译把 .o 写回源码目录。
$(KO): $(DRIVER_DIR)/vadc.c $(DRIVER_DIR)/Kbuild $(INCLUDE_DIR)/vadc_uapi.h
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/drv.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp "$(DRIVER_DIR)/vadc.c" "$(DRIVER_DIR)/Kbuild" "$(INCLUDE_DIR)/vadc_uapi.h" "$$stage/"; \
	$(MAKE) -C "$(KERNEL_DIR)" M="$$stage" ARCH="$(ARCH)" \
		CROSS_COMPILE="$(CROSS_COMPILE)" modules; \
	cp "$$stage/vadc.ko" "$@"
	@echo "  KO    $@"

# --- 设备树 overlay -----------------------------------------------------------
$(DTBO): $(DTS_DIR)/vadc-overlay.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/vadc-overlay.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/vadc.dtbo" "$$stage/vadc-overlay.dts"; \
	cp "$$stage/vadc.dtbo" "$@"
	@echo "  DTBO  $@"

# --- 整颗板级 DTB（备用方案） --------------------------------------------------
$(DTB): $(DTS_DIR)/tspi-rk3566-vadc.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/tspi-rk3566-vadc.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/tspi-rk3566-vadc.dtb" "$$stage/tspi-rk3566-vadc.dts"; \
	cp "$$stage/tspi-rk3566-vadc.dtb" "$@"
	@echo "  DTB   $@"

# --- 用户态命令行工具（C） ----------------------------------------------------
$(CLI): $(APP_SRCS) $(APP_HDRS)
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/app.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) -O2 -Wall -Wextra -static -s -I"$(INCLUDE_DIR)" \
		-o "$$stage/vadc_cli" $(APP_SRCS); \
	cp "$$stage/vadc_cli" "$@"
	@echo "  CLI   $@"

# --- clangd 编译数据库 ---------------------------------------------------------
compdb:
	@$(CURDIR)/scripts/gen_compile_commands.sh
	@echo "  CDB   $(CURDIR)/compile_commands.json"

# --- 离线验证 / 清理 ----------------------------------------------------------
# 不需要板子：把 dtbo 合并进基准 dtb，反编译后检查节点与属性。
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" $(CURDIR)/scripts/verify_dtbo.sh
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

clean:
	rm -rf -- "$(OUT)" "$(BUILD_DIR)"

help:
	@echo "Usage: make [target] [VAR=value]"
	@echo
	@echo "Targets:"
	@echo "  all      build out/vadc.ko, out/vadc.dtbo, out/vadc_cli (default)"
	@echo "  dtb      build out/tspi-rk3566-vadc.dtb (optional full board DTB)"
	@echo "  verify   apply out/vadc.dtbo to the SDK base DTB with fdtoverlay"
	@echo "  compdb   generate compile_commands.json for clangd"
	@echo "  clean    remove out/ and build/"
	@echo
	@echo "Variables: SDK, KERNEL_DIR, ARCH, CROSS_COMPILE, OUT, BUILD_DIR, BASE_DTB"
