CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra -Iinclude -Isdk/c
LDFLAGS ?=

BUILD   := build

.PHONY: all clean test

all: $(BUILD)/euthersphere-server $(BUILD)/libeuthersphere.a $(BUILD)/test_lockstep

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/euthersphere-server: server/es_server.c include/euthersphere_proto.h | $(BUILD)
	$(CC) $(CFLAGS) server/es_server.c -o $@ $(LDFLAGS)

$(BUILD)/euthersphere.o: sdk/c/euthersphere.c sdk/c/euthersphere.h include/euthersphere_proto.h | $(BUILD)
	$(CC) $(CFLAGS) -c sdk/c/euthersphere.c -o $@

$(BUILD)/libeuthersphere.a: $(BUILD)/euthersphere.o
	ar rcs $@ $^

$(BUILD)/test_lockstep: tests/test_lockstep.c $(BUILD)/libeuthersphere.a adapters/sc2/es_sc2_adapter.h | $(BUILD)
	$(CC) $(CFLAGS) tests/test_lockstep.c $(BUILD)/libeuthersphere.a -o $@ $(LDFLAGS)

test: all
	@./$(BUILD)/euthersphere-server --tcp-port 24900 --udp-port 24901 --discover-port 24902 --http-port 24980 >/tmp/euthersphere-test.log 2>&1 & \
	SPID=$$!; \
	sleep 0.2; \
	./$(BUILD)/test_lockstep 24900 24902; \
	RC=$$?; \
	curl -sf http://127.0.0.1:24980/api/status && echo ""; \
	kill $$SPID 2>/dev/null || true; \
	wait $$SPID 2>/dev/null || true; \
	exit $$RC

clean:
	rm -rf $(BUILD)
