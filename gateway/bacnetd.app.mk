# Makefile for bacnetd as a bacnet-stack app (copied to <bacnet-stack>/apps/bacnetd/Makefile by build-bacnetd.sh).
# Uses the variables apps/Makefile defines (CC, CFLAGS, LFLAGS, BACNET_LIB_TARGET).
# SPDX-License-Identifier: Apache-2.0
TARGET = bacnetd
BACNET_OBJECT_DIR = $(BACNET_SRC_DIR)/bacnet/basic/object
SRC = main.c \
	$(BACNET_OBJECT_DIR)/client/device-client.c \
	$(BACNET_OBJECT_DIR)/netport.c
TARGET_BIN = ${TARGET}$(TARGET_EXT)
OBJS += ${SRC:.c=.o}
# bacnet-stack builds apps as C90 with -pedantic; bacnetd is C11
CFLAGS += -I$(BMS_INCLUDE) -std=gnu11 -Wno-pedantic -Wno-declaration-after-statement -Wno-float-equal

all: ${BACNET_LIB_TARGET} Makefile ${TARGET_BIN}

${TARGET_BIN}: ${OBJS} Makefile ${BACNET_LIB_TARGET}
	${CC} ${PFLAGS} ${OBJS} ${LFLAGS} -o $@

.c.o:
	${CC} -c ${CFLAGS} $*.c -o $@

clean:
	rm -f ${TARGET_BIN} ${OBJS}
