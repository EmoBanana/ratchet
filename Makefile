# Ratchet - host build (Linux / macOS). For QNX 8.0 see qnx/Makefile and docs/QNX_BUILD.md.
# SPDX-License-Identifier: MIT

CC      ?= cc
CFLAGS  ?= -O2
RCFLAGS := $(CFLAGS) -std=c99 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Wall -Wextra -Iinclude -Ithird_party/monocypher -Isrc/cmd
# macOS hides mkdtemp() and friends when _POSIX_C_SOURCE is set; this brings them back
ifeq ($(shell uname -s),Darwin)
RCFLAGS += -D_DARWIN_C_SOURCE
endif
BUILD   := build

CORE    := src/vm/verify.c src/vm/vm.c src/vm/ctx.c src/vm/isa_text.c src/vm/elf.c src/rdl/rdl.c
GATE    := src/gate/gate.c src/gate/proto.c src/motor/motor_sim.c
HOST    := src/platform/host/plat_posix.c src/platform/host/server_host.c src/platform/host/motor_sock.c
MONO    := third_party/monocypher/monocypher.c

BINS    := $(BUILD)/ratchetd $(BUILD)/ratchetctl $(BUILD)/ratchet-motor $(BUILD)/ratchet-bench $(BUILD)/ratchet-console
TESTS   := $(BUILD)/test_core $(BUILD)/test_gate

.PHONY: all test clean demo
all: $(BINS) $(TESTS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/ratchetd: $(CORE) $(GATE) $(HOST) $(MONO) src/cmd/ratchetd.c | $(BUILD)
	$(CC) $(RCFLAGS) $^ -o $@

$(BUILD)/ratchetctl: $(CORE) src/platform/host/plat_posix.c src/gate/gate.c src/gate/proto.c $(MONO) src/cmd/client.c src/cmd/ratchetctl.c | $(BUILD)
	$(CC) $(RCFLAGS) $^ -o $@

$(BUILD)/ratchet-motor: src/motor/motor_sim.c src/platform/host/plat_posix.c src/cmd/ratchet_motor.c | $(BUILD)
	$(CC) $(RCFLAGS) $^ -o $@

$(BUILD)/ratchet-bench: $(CORE) $(GATE) src/platform/host/plat_posix.c $(MONO) src/cmd/ratchet_bench.c | $(BUILD)
	$(CC) $(RCFLAGS) $^ -o $@

$(BUILD)/ratchet-console: src/cmd/client.c src/cmd/ratchet_console.c | $(BUILD)
	$(CC) $(RCFLAGS) $^ -o $@

$(BUILD)/test_core: $(CORE) tests/test_core.c | $(BUILD)
	$(CC) $(RCFLAGS) -g -fsanitize=address,undefined $^ -o $@

$(BUILD)/test_gate: $(CORE) $(GATE) src/platform/host/plat_posix.c $(MONO) tests/test_gate.c | $(BUILD)
	$(CC) $(RCFLAGS) -g -fsanitize=address,undefined $^ -o $@

test: $(TESTS) $(BUILD)/ratchetctl
	export RATCHETCTL=$(BUILD)/ratchetctl; \
	$(BUILD)/test_core && $(BUILD)/test_gate && python3 tests/test_ai.py && sh tests/test_rules.sh

clean:
	rm -rf $(BUILD)
