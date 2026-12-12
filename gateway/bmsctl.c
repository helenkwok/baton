/*
 * bmsctl - talk to bmsd over devctl (the protocol clients' interface), for tests and scripts.
 *
 *   bmsctl update <path> <value> [comm]   push a field value (or a communication failure)
 *   bmsctl command <path>                 show the effective command (priority array result)
 *   bmsctl info <path>                    show the point description
 *
 * <path> is relative to /dev/bms, e.g. ahu-1/supply-air-temp.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bms.h"

static int open_point(const char *rel)
{
    char path[160];
    snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, rel);
    int fd = open(path, O_RDONLY);
    if (fd == -1)
        fprintf(stderr, "bmsctl: %s: %s\n", path, strerror(errno));
    return fd;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: bmsctl update <path> <value> [comm] | command <path> | info <path>\n");
        return 2;
    }
    int fd = open_point(argv[2]);
    if (fd == -1)
        return 1;
    int rc;
    if (!strcmp(argv[1], "update") && argc >= 4) {
        struct bms_update u = {.value = strtod(argv[3], NULL),
                               .quality = (argc > 4 && !strcmp(argv[4], "comm")) ? BMS_Q_COMM : BMS_Q_OK};
        rc = devctl(fd, DCMD_BMS_UPDATE, &u, sizeof u, NULL);
    } else if (!strcmp(argv[1], "command")) {
        struct bms_command c;
        rc = devctl(fd, DCMD_BMS_COMMAND, &c, sizeof c, NULL);
        if (rc == EOK)
            printf("active=%d value=%g priority=%d seq=%u\n", c.active, c.value, c.priority, c.seq);
    } else if (!strcmp(argv[1], "info")) {
        struct bms_info i;
        rc = devctl(fd, DCMD_BMS_INFO, &i, sizeof i, NULL);
        if (rc == EOK)
            printf("path=%s protocol=%s connection=%s device=%d locator=%s encoding=%s scale=%g units=%s "
                   "min=%g max=%g poll_ms=%d writable=%d bool=%d\n", i.path, i.protocol, i.connection, i.device,
                   i.locator, i.encoding, i.scale, i.units, i.min, i.max, i.poll_ms, i.writable, i.is_bool);
    } else {
        fprintf(stderr, "bmsctl: unknown command %s\n", argv[1]);
        return 2;
    }
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "bmsctl: %s: %s\n", argv[1], strerror(rc));
        return 1;
    }
    return 0;
}
