# Ratchet - QNX 8.0 build with qcc. Run from the repository root after
#   source ~/qnx800/qnxsdp-env.sh
#   make -f qnx/Makefile            (x86_64, for the QEMU target)
#   make -f qnx/Makefile ARCH=aarch64le   (Raspberry Pi 4 and other ARM boards)
# SPDX-License-Identifier: MIT

ARCH    ?= x86_64
CC      := qcc -Vgcc_nto$(ARCH)
OUT     := build-qnx/$(ARCH)
CFLAGS  ?= -O2
CFLAGS  += -std=gnu99 -Wall -Wextra -Iinclude -Ithird_party/monocypher -Isrc/cmd
# libham is linked statically, so the target needs only the ham daemon itself
LIBHAM  := -Wl,-Bstatic -lham -Wl,-Bdynamic
# ratchetd sends HAM a heartbeat when HAM is installed (HAM=0 turns it off)
ifneq ($(wildcard $(QNX_TARGET)/usr/include/ha/ham.h),)
HAM     ?= 1
endif
ifeq ($(HAM),1)
CFLAGS  += -DRATCHET_HAM
HAMLIB  := $(LIBHAM)
endif

CORE    := src/vm/verify.c src/vm/vm.c src/vm/ctx.c src/vm/isa_text.c src/vm/elf.c src/rdl/rdl.c
GATE    := src/gate/gate.c src/gate/proto.c src/motor/motor_sim.c
PLAT    := src/platform/host/plat_posix.c
MONO    := third_party/monocypher/monocypher.c

# ratchet-ham needs QNX's HAM, which is a separate SDP package; skip it if absent
ifneq ($(wildcard $(QNX_TARGET)/usr/include/ha/ham.h),)
HAMBIN  := $(OUT)/ratchet-ham
else
$(info note: QNX HAM is not installed (package com.qnx.qnx800.target.os_services.ham), so ratchet-ham is skipped)
endif

all: $(OUT)/ratchetd $(OUT)/ratchetctl $(OUT)/ratchet-motor $(OUT)/i2c-ratchet-motor $(OUT)/ratchet-console $(OUT)/ratchet-bench $(HAMBIN) $(OUT)/test_core $(OUT)/test_gate

$(OUT):
	mkdir -p $(OUT)

$(OUT)/ratchetd: $(CORE) $(GATE) $(PLAT) $(MONO) src/platform/qnx/server_qnx.c src/platform/qnx/motor_qnx.c src/cmd/ratchetd.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@ $(HAMLIB) -lsocket

$(OUT)/ratchetctl: $(CORE) $(PLAT) src/gate/gate.c src/gate/proto.c $(MONO) src/cmd/client.c src/cmd/ratchetctl.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@ -lsocket

$(OUT)/ratchet-motor: src/motor/motor_sim.c $(PLAT) src/platform/qnx/motor_resmgr.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@

# an I2C bus driver built with QNX's I2C driver framework, with the motor's
# controller chip simulated on its bus; libi2c-master supplies main()
$(OUT)/i2c-ratchet-motor: src/motor/motor_sim.c $(PLAT) src/platform/qnx/i2c_motor_chip.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@ -li2c-master -lsecpol

$(OUT)/ratchet-console: src/cmd/client.c src/cmd/ratchet_console.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@ -lsocket

$(OUT)/ratchet-bench: $(CORE) $(GATE) $(PLAT) $(MONO) src/cmd/ratchet_bench.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@

$(OUT)/ratchet-ham: src/platform/qnx/ratchet_ham.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@ $(LIBHAM)

$(OUT)/test_core: $(CORE) tests/test_core.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@

$(OUT)/test_gate: $(CORE) $(GATE) $(PLAT) $(MONO) tests/test_gate.c | $(OUT)
	$(CC) $(CFLAGS) $^ -o $@

clean:
	rm -rf build-qnx

.PHONY: all clean
