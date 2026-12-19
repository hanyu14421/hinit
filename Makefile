# 主构建是 Meson（meson.build）。这个 Makefile 只是转发，保留 `make` 的手感。
#
#   make            # meson setup + ninja
#   make test       # meson test（state 39 项 + assert 25 项）
#   make check      # checks.sh + layers.sh
#   make demo       # 非 PID 1 跑 6 秒，看三种重启策略
#   make clean

BUILD ?= build

.PHONY: all test check demo clean

all:
	@meson setup $(BUILD) --reconfigure >/dev/null 2>&1 || meson setup $(BUILD)
	@ninja -C $(BUILD)

test: all
	@meson test -C $(BUILD) --print-errorlogs

check: all
	@ninja -C $(BUILD) check

demo: all
	@./$(BUILD)/hinit --demo 6; echo "[demo exit=$$?]"

clean:
	@rm -rf $(BUILD)
