# obix library: host tests (any Linux with gcc, libxml2 and OpenSSL development files)
#   make -C obix test
# The QNX gateway builds obix.c into obixd (gateway/Makefile).
# SPDX-License-Identifier: Apache-2.0

CC ?= cc
XML_CFLAGS ?= $(shell pkg-config --cflags libxml-2.0)
XML_LIBS ?= $(shell pkg-config --libs libxml-2.0)
CFLAGS ?= -O1 -g -Wall -Wextra -Werror -std=c11 -fsanitize=address,undefined -fno-omit-frame-pointer
OUT := build/host

test: $(OUT)/test_obix
	$(OUT)/test_obix

$(OUT)/test_obix: test_obix.c obix.c obix.h | $(OUT)
	$(CC) $(CFLAGS) $(XML_CFLAGS) -o $@ test_obix.c obix.c $(XML_LIBS) -lcrypto -lpthread -lm

$(OUT):
	mkdir -p $@

clean:
	rm -rf build

.PHONY: test clean
