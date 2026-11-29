# SPDX-License-Identifier: GPL-2.0
#
# gpio_key 工程统一构建入口（泰山派 RK3566）
#
# 产物（默认写入 ./out）：
#   out/gpio_key.ko                    内核模块（GPIO 中断 + input 子系统）
#   out/gpio_key.dtbo                  设备树 overlay（根节点下加 gpio-key 节点）
#   out/gpio_key_cli                   用户态命令行工具（C，静态链接）
#   out/tspi-rk3566-gpio-key.dtb       整颗板级 DTB（只在 make dtb 时生成）
#
# 和前面几个工程一样的做法：Kbuild / cpp / dtc / gcc 的中间文件全部落在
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

DRIVER_DIR := $(CURDIR)/drivers/gpio_key
INCLUDE_DIR := $(CURDIR)/include
DTS_DIR := $(CURDIR)/dts
APP_DIR := $(CURDIR)/apps/gpio_key_cli

KO := $(OUT)/gpio_key.ko
DTBO := $(OUT)/gpio_key.dtbo
CLI := $(OUT)/gpio_key_cli
DTB := $(OUT)/tspi-rk3566-gpio-key.dtb

APP_SRCS := $(APP_DIR)/gpio_key_cli.c
APP_HDRS := $(INCLUDE_DIR)/gpio_key_uapi.h

# 设备树预处理：
#   - overlay 里引用了 &gpio3 标签、RK_PA1/KEY_ENTER 宏，需要先让 cpp 展开，
#     所以要把内核的 include 目录和 dts 目录都加进搜索路径；
#   - -nostdinc -undef -D__DTS__ 是 dtc 官方推荐的一套，防止把系统头文件
#     和 C 预定义宏带进来。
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
# 为什么不能直接 make -C $(KERNEL_DIR) M=$(DRIVER_DIR)？
#   内核的 out-of-tree 编译要求输出目录里也有 Kbuild，而源码目录里同时存在
#   .c 和 Kbuild 时，Kbuild 会把生成的 .o 写回源码目录，把工作区弄脏。
#   这里的做法是把三个文件拷进临时目录再编译，只把 .ko 搬出来。
#   注意 gpio_key_uapi.h 也要拷进去：驱动里 #include "gpio_key_uapi.h"，
#   而 staging 目录里的相对包含路径是优先于 -I 的。
$(KO): $(DRIVER_DIR)/gpio_key.c $(DRIVER_DIR)/Kbuild $(INCLUDE_DIR)/gpio_key_uapi.h
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/drv.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	cp "$(DRIVER_DIR)/gpio_key.c" "$(DRIVER_DIR)/Kbuild" "$(INCLUDE_DIR)/gpio_key_uapi.h" "$$stage/"; \
	$(MAKE) -C "$(KERNEL_DIR)" M="$$stage" ARCH="$(ARCH)" \
		CROSS_COMPILE="$(CROSS_COMPILE)" modules; \
	cp "$$stage/gpio_key.ko" "$@"
	@echo "  KO    $@"

# --- 设备树 overlay -----------------------------------------------------------
$(DTBO): $(DTS_DIR)/gpio_key-overlay.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtbo.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/gpio_key-overlay.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/gpio_key.dtbo" "$$stage/gpio_key-overlay.dts"; \
	cp "$$stage/gpio_key.dtbo" "$@"
	@echo "  DTBO  $@"

# --- 整颗板级 DTB（备用方案：替换 boot.img 里的 dtb 时用） --------------------
$(DTB): $(DTS_DIR)/tspi-rk3566-gpio-key.dts
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/dtb.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(DTS_CPP) $(DTS_CPPFLAGS) -o "$$stage/tspi-rk3566-gpio-key.dts" "$<"; \
	$(DTC) -@ -I dts -O dtb -o "$$stage/tspi-rk3566-gpio-key.dtb" "$$stage/tspi-rk3566-gpio-key.dts"; \
	cp "$$stage/tspi-rk3566-gpio-key.dtb" "$@"
	@echo "  DTB   $@"

# --- 用户态命令行工具（C） ----------------------------------------------------
# -I$(INCLUDE_DIR)：CLI 和驱动共用 GPIO_KEY_NAME 等常量
# -static：板子上不一定有匹配的 glibc，静态链接最稳
$(CLI): $(APP_SRCS) $(APP_HDRS)
	@mkdir -p "$(OUT)" "$(BUILD_DIR)"
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD_DIR)/app.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT HUP INT TERM; \
	$(CC) -O2 -Wall -Wextra -static -s -I"$(INCLUDE_DIR)" \
		-o "$$stage/gpio_key_cli" $(APP_SRCS); \
	cp "$$stage/gpio_key_cli" "$@"
	@echo "  CLI   $@"

# --- clangd 编译数据库 ---------------------------------------------------------
compdb:
	@$(CURDIR)/scripts/gen_compile_commands.sh
	@echo "  CDB   $(CURDIR)/compile_commands.json"

# --- 离线验证 / 清理 ----------------------------------------------------------
# 不需要板子：把 dtbo 用 fdtoverlay 合并进 SDK 的基准 dtb，反编译后检查
# 节点位置、compatible、key-gpios、linux,code、debounce-ms 是否正确。
verify: $(DTBO)
	@BASE_DTB="$(BASE_DTB)" DTBO="$(DTBO)" $(CURDIR)/scripts/verify_dtbo.sh
	@rmdir "$(BUILD_DIR)" 2>/dev/null || true

clean:
	rm -rf -- "$(OUT)" "$(BUILD_DIR)"

help:
	@echo "Usage: make [target] [VAR=value]"
	@echo
	@echo "Targets:"
	@echo "  all      build out/gpio_key.ko, out/gpio_key.dtbo, out/gpio_key_cli (default)"
	@echo "  dtb      build out/tspi-rk3566-gpio-key.dtb (optional full board DTB)"
	@echo "  verify   apply out/gpio_key.dtbo to the SDK base DTB with fdtoverlay"
	@echo "  compdb   generate compile_commands.json for clangd"
	@echo "  clean    remove out/ and build/"
	@echo
	@echo "Variables: SDK, KERNEL_DIR, ARCH, CROSS_COMPILE, OUT, BUILD_DIR, BASE_DTB"
