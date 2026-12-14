# tools/：Linux 专用采集器（不参与 build.sh，不影响 macOS/C++ 主构建）。
#   make          编译 build/perf_collector（需 <linux/perf_event.h>）
#   make clean    删除 build/perf_collector
# 运行需要 root 或 CAP_PERFMON，且 perf_event_paranoid 足够低；无权限时会如实报 EPERM。
CC     ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
OUT    ?= ../build

.PHONY: all clean

all: $(OUT)/perf_collector

$(OUT)/perf_collector: perf_collector.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT):
	mkdir -p $@

clean:
	rm -f $(OUT)/perf_collector
