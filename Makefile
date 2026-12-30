CROSS_COMPILE ?=
CC := $(CROSS_COMPILE)gcc

TARGET := gtmt
BUILD_DIR := build

# 头文件统一放在 include/ 下，源码内使用 "board_conf.h"、"driver/drv_temp.h" 形式引用
# _GNU_SOURCE：暴露 pthread_timedjoin_np() 限时 join，避免退出时无限等待卡住
CPPFLAGS += -Iinclude -D_GNU_SOURCE
CFLAGS ?= -Wall -Wextra -O2 -g
CFLAGS += -pthread
LDFLAGS += -pthread
LDLIBS += -lm

# 老版本交叉工具链的 clock_gettime 位于 librt，需要显式链接
ifneq ($(OS),Windows_NT)
LDLIBS += -lrt
endif

# Windows 主机上的 GNU Make 没有 POSIX shell，这里用 PowerShell 实现 mkdir/rm
ifeq ($(OS),Windows_NT)
MKDIR_P = powershell -NoProfile -Command "New-Item -ItemType Directory -Force -Path '$(@D)' | Out-Null"
RM_RF = powershell -NoProfile -Command "foreach ($$item in @('$(BUILD_DIR)','$(TARGET)')) { if (Test-Path -LiteralPath $$item) { Remove-Item -Recurse -Force -LiteralPath $$item } }"
else
MKDIR_P = mkdir -p $(@D)
RM_RF = rm -rf $(BUILD_DIR) $(TARGET)
endif

# 源文件自动收集：新增业务模块只需放进 src/，新增驱动只需放进 driver/
SRCS := main.c \
	$(wildcard src/*.c) \
	$(wildcard driver/*.c)
OBJS := $(patsubst %.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) $(OBJS) $(LDLIBS) -o $@

$(BUILD_DIR)/%.o: %.c
	@$(MKDIR_P)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

# 语法检查：只编译不链接，便于在无硬件的主机上快速发现问题
.PHONY: syntax
syntax:
	@for f in $(SRCS); do \
		echo "syntax: $$f"; \
		$(CC) $(CPPFLAGS) $(CFLAGS) -fsyntax-only $$f || exit 1; \
	done

clean:
	$(RM_RF)

-include $(DEPS)
