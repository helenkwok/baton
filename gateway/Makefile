# QNX building gateway. Build on a Linux host with QNX SDP 8.0:
#   source ~/qnx800/qnxsdp-env.sh && make -C gateway            (aarch64le, Raspberry Pi 4)
#   make -C gateway ARCH=x86_64                                  (QNX x86_64)
#   make -C gateway test                                         (host tests: router, question service, forecast bookkeeping, trim and respond; gcc)
# SPDX-License-Identifier: Apache-2.0

ARCH ?= aarch64le
CC := qcc -Vgcc_nto$(ARCH)
CFLAGS ?= -O2 -g -Wall -Wextra -Werror -std=gnu11 -D_QNX_SOURCE
OUT := build/$(ARCH)

MODBUS_INC ?= $(QNX_TARGET)/usr/local/include/modbus
MODBUS_LIB ?= $(QNX_TARGET)/$(ARCH)/usr/local/lib
# where the target install keeps libmodbus; absolute, because the loader ignores $ORIGIN when SLM
# starts a process as another user
INSTALL_LIB ?= /data/home/qnxuser/gw/lib

LOCAL_INC ?= $(QNX_TARGET)/usr/local/include

PROGS := $(OUT)/bmsd $(OUT)/bmsctl $(OUT)/bmslat $(OUT)/modbusd $(OUT)/mqttd $(OUT)/weatherd $(OUT)/forecastd $(OUT)/mbgwd $(OUT)/ctrld $(OUT)/lorad $(OUT)/ttsd $(OUT)/obixd $(OUT)/snmpcd $(OUT)/mbusd $(OUT)/knxcd $(OUT)/askd

all: $(PROGS)

$(OUT)/bmsd: bmsd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ bmsd.c -lslog2 -lm

$(OUT)/bmsctl: bmsctl.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ bmsctl.c

$(OUT)/bmslat: bmslat.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ bmslat.c

$(OUT)/ctrld: ctrld.c trimrespond.h plantenable.h bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ ctrld.c -lm

$(OUT)/modbusd: modbusd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -I$(MODBUS_INC) -o $@ modbusd.c -L$(MODBUS_LIB) -lmodbus -lm -Wl,-rpath,'$$ORIGIN/../lib:$(INSTALL_LIB)'

$(OUT)/mbgwd: mbgwd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -I$(MODBUS_INC) -o $@ mbgwd.c -L$(MODBUS_LIB) -lmodbus -lsocket -lm -Wl,-rpath,'$$ORIGIN/../lib:$(INSTALL_LIB)'

$(OUT)/mqttd: mqttd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -I$(LOCAL_INC) -o $@ mqttd.c -L$(MODBUS_LIB) -lmosquitto -lm -Wl,-rpath,'$$ORIGIN/../lib:$(INSTALL_LIB)'

# libcurl and OpenSSL ship with QNX SDP 8.0 and the target image
$(OUT)/weatherd: weatherd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ weatherd.c -lcurl

$(OUT)/forecastd: forecastd.c forecastcore.c forecastcore.h bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ forecastd.c forecastcore.c -lcurl -lm

# OpenSSL 3 (HMAC-SHA256 of the radio frames) ships with QNX SDP 8.0 and the target image
$(OUT)/lorad: lorad.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ lorad.c -lslog2 -lcrypto

# libmosquitto (qnx-ports) with TLS through the SDP's OpenSSL
$(OUT)/ttsd: ttsd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -I$(LOCAL_INC) -o $@ ttsd.c -L$(MODBUS_LIB) -lmosquitto -lslog2 -lm -Wl,-rpath,'$$ORIGIN/../lib:$(INSTALL_LIB)'

# oBIX server: the portable library in ../obix (host tests: make -C obix test) plus TLS; OpenSSL 3 and libxml2
# ship with QNX SDP 8.0 and the target image
$(OUT)/obixd: obixd.c bms.h ../obix/obix.c ../obix/obix.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ obixd.c ../obix/obix.c -lxml2 -lssl -lcrypto -lslog2 -lsocket -lm

# net-snmp 5.9 (ports/net-snmp) for SNMPv3 with the SDP's OpenSSL
$(OUT)/snmpcd: snmpcd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -I$(LOCAL_INC) -o $@ snmpcd.c -L$(MODBUS_LIB) -lnetsnmp -lm -Wl,-rpath,'$$ORIGIN/../lib:$(INSTALL_LIB)'

# libmbus 0.10.4 (ports/libmbus) for M-Bus meters
$(OUT)/mbusd: mbusd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -I$(LOCAL_INC) -o $@ mbusd.c -L$(MODBUS_LIB) -lmbus -lm -Wl,-rpath,'$$ORIGIN/../lib:$(INSTALL_LIB)'

# KNXnet/IP routing: own code, sockets only
$(OUT)/knxcd: knxcd.c bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ knxcd.c -lsocket -lm

# question service: router (tools/router) + tools over /dev/bms; /dev/ask and a read-only TCP port
ASK_SRC := askd.c askcore.c router.c
$(OUT)/askd: $(ASK_SRC) askcore.h router.h bms.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(ASK_SRC) -lsocket -lm

# The plant as a live OpenUSD stage (C++17). Needs OpenUSD core built for QNX (docs/usd.md): make usdd
# USD_ROOT=<its install prefix>. Not in "all". At run time the USD libraries, their plugInfo files and libtbb
# (not libtbbmalloc) are in USD_LIB_INSTALL; absolute rpath, as above.
USD_ROOT ?=
USD_LIB_INSTALL ?= /data/usdd/lib
USD_LIBS := -lusd_usdGeom -lusd_usd -lusd_pcp -lusd_sdf -lusd_ar -lusd_kind -lusd_plug -lusd_js -lusd_trace \
            -lusd_work -lusd_vt -lusd_gf -lusd_tf -lusd_arch -ltbb
usdd: $(OUT)/usdd
$(OUT)/usdd: usdd.cpp | $(OUT)
	@test -n "$(USD_ROOT)" || { echo "usdd: set USD_ROOT to an OpenUSD install for QNX"; exit 1; }
	q++ -Vgcc_nto$(ARCH) -std=c++17 -O2 -g -Wall -Wextra -Werror -D_QNX_SOURCE -isystem $(USD_ROOT)/include -isystem $(LOCAL_INC) \
	    -o $@ usdd.cpp -L$(USD_ROOT)/lib -L$(QNX_TARGET)/$(ARCH)/usr/local/lib $(USD_LIBS) -lsocket \
	    -Wl,-rpath,$(USD_LIB_INSTALL)

# ---- host tests (no QNX): the router against route.py, the tools on a recorded /dev/bms snapshot ----
HOSTCC ?= gcc
PYTHON ?= python3
HOST := build/host
HOSTFLAGS := -O2 -g -Wall -Wextra -Werror -std=gnu11

$(HOST)/test_router: test_router.c router.c router.h | $(HOST)
	$(HOSTCC) $(HOSTFLAGS) -o $@ test_router.c router.c -lm

$(HOST)/test_askcore: test_askcore.c askcore.c askcore.h | $(HOST)
	$(HOSTCC) $(HOSTFLAGS) -o $@ test_askcore.c askcore.c -lm

$(HOST)/test_trimrespond: test_trimrespond.c trimrespond.h | $(HOST)
	$(HOSTCC) $(HOSTFLAGS) -o $@ test_trimrespond.c -lm

$(HOST)/test_plantenable: test_plantenable.c plantenable.h | $(HOST)
	$(HOSTCC) $(HOSTFLAGS) -o $@ test_plantenable.c -lm

$(HOST)/test_forecastcore: test_forecastcore.c forecastcore.c forecastcore.h | $(HOST)
	$(HOSTCC) $(HOSTFLAGS) -o $@ test_forecastcore.c forecastcore.c -lm

test-router: $(HOST)/test_router
	$(HOST)/test_router ../tools/router/router-v1.qgr ../tools/router/parity.tsv

test-askcore: $(HOST)/test_askcore
	$(PYTHON) -I ../tools/pointgen/pointgen.py ../points/demo-plant.csml.json --site ../points/site.example.json --out $(HOST)/gen >/dev/null 2>&1
	$(HOST)/test_askcore $(HOST)/gen/ask.conf $(HOST)/gen/points.conf $(HOST)/gen/connections.conf testdata/bms-snapshot.txt

test-forecastcore: $(HOST)/test_forecastcore
	$(HOST)/test_forecastcore

test-trimrespond: $(HOST)/test_trimrespond
	$(HOST)/test_trimrespond

test-plantenable: $(HOST)/test_plantenable
	$(HOST)/test_plantenable

test: test-router test-askcore test-forecastcore test-trimrespond test-plantenable

$(OUT) $(HOST):
	mkdir -p $@

clean:
	rm -rf build

.PHONY: all clean usdd
