# Build libiperf first with ./configure --disable-shared --enable-static --without-openssl
IPERF_ROOT ?= ..
CC ?= cc
CFLAGS += -std=gnu11 -O2 -Wall -Wextra
sources = main.c load.c probe.c plan.c profile.c plot.c events.c
archive = $(IPERF_ROOT)/src/.libs/libiperf.a
qos: $(sources) qos.h $(IPERF_ROOT)/src/iperf_search.h $(archive)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I"$(IPERF_ROOT)/src" $(sources) "$(archive)" $(LDFLAGS) -lm -pthread $(LDLIBS) -o $@

.PHONY: check
check: qos qos-term
	python3 test_plan.py
	python3 test_viewer.py

qos-term: terminal.c qos.h $(IPERF_ROOT)/src/iperf_search.h $(archive)
	$(CC) $(CPPFLAGS) $(CFLAGS) -I"$(IPERF_ROOT)/src" terminal.c "$(archive)" -lm -o $@
