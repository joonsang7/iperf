# 저장소 최상위에서 ./configure를 먼저 실행해야 src/iperf_config.h가 생긴다.
# cJSON은 iperf3에 들어 있는 src/cjson.c를 그대로 함께 컴파일한다.
CC ?= cc
CFLAGS ?= -std=gnu11 -O2 -Wall -Wextra

search-plot: search-plot.c ../../src/cjson.c ../../src/cjson.h
	$(CC) $(CFLAGS) -I../../src search-plot.c ../../src/cjson.c -lm -o $@

clean:
	rm -f search-plot

.PHONY: clean
