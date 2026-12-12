/*
 * bms.h - interface between the /dev/bms resource manager (bmsd) and the protocol clients.
 *
 * Every point is a path /dev/bms/<equipment>/<point>.
 *   read()   one text line: "<value> <units> <quality> <timestamp>[ cmd=<value>@<priority>]\n"
 *   write()  "<value>" (priority 8), "<value>@<priority>", or "null@<priority>" to relinquish;
 *            Boolean points accept 0/1, true/false, on/off, active/inactive.
 *   devctl() the binary interface below, used by the protocol clients over QNX message passing.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BMS_H
#define BMS_H

#include <devctl.h>
#include <stdint.h>

#define BMS_PREFIX "/dev/bms"
#define BMS_PRIORITIES 16           /* BACnet priority array: 1 (highest) .. 16 (lowest) */
#define BMS_DEFAULT_PRIORITY 8      /* priority for plain text writes ("manual operator") */

enum bms_quality {
    BMS_Q_UNINIT = 0,   /* no value received yet */
    BMS_Q_OK = 1,
    BMS_Q_STALE = 2,    /* no update for 3 x poll interval */
    BMS_Q_COMM = 3,     /* client could not reach the device (BACnet Reliability: communication-failure) */
    BMS_Q_RANGE = 4,    /* value outside the point's minimum/maximum */
    BMS_Q_INVALID = 5,  /* calculated point could not be computed (e.g. divide by zero) */
};

/* client -> bmsd: new value read from the field device */
struct bms_update {
    double value;
    int32_t quality;        /* enum bms_quality: BMS_Q_OK or BMS_Q_COMM */
    int32_t reserved;
};

/* client -> bmsd: new value with the source's own time stamp (UTC), for feeds that report when a value was
   measured. bmsd keeps that time, takes staleness from it, and ignores a value older than the one it has
   (a replayed retained MQTT message) or more than BMS_MAX_FUTURE_S ahead of its clock. */
struct bms_update_at {
    double value;
    int32_t quality;        /* BMS_Q_OK or BMS_Q_COMM */
    int32_t ts_nsec;
    int64_t ts_sec;         /* seconds since 1970-01-01T00:00:00Z */
};
#define BMS_MAX_FUTURE_S 120

/* bmsd -> client: the command the field device should have (Annex H.2 write cache) */
struct bms_command {
    double value;           /* effective command after the priority array */
    int32_t active;         /* 0: every slot relinquished, use relinquish default / leave device alone */
    int32_t priority;       /* winning priority 1..16, 0 if none */
    uint32_t seq;           /* increments on every change, so clients write only when it changes */
    int32_t reserved;
};

/* bmsd -> client: point description */
struct bms_info {
    char path[96];
    char protocol[16];
    char connection[32];
    char locator[96];
    char encoding[16];
    char units[40];
    double scale, min, max;
    int32_t device, poll_ms, writable, is_bool;
};

/* bmsd -> reader: current state of a point (what read() prints, in binary) */
struct bms_value {
    double value;
    int32_t quality;        /* effective quality (stale is applied) */
    int32_t is_bool;
    int64_t ts_sec;         /* CLOCK_REALTIME of the last update, 0 if never */
    int32_t ts_nsec;
    int32_t cmd_priority;   /* winning priority 1..16, 0 if no command */
    double cmd_value;
    uint32_t update_seq;    /* increments on every update, so readers can publish only changes */
    int32_t reserved;
};

/* bmsd -> reader: the whole priority array of a writable point */
struct bms_priority_array {
    uint32_t set;                   /* bit i set: priority i+1 holds a value */
    uint32_t cmd_seq;
    double value[BMS_PRIORITIES];
};

/* bmsd -> reader: who holds each slot of a writable point's priority array. A writer names itself after '#' in
   its write ("80@8#bacnet 192.168.1.20:47809"; printable ASCII, cut to BMS_ORIGIN_LEN - 1); bmsd adds the
   writer's process id and the time. The origin is what the writer says: only permitted writers can write at
   all, and bmsd logs each write with its pid, which is the record to trust. */
#define BMS_ORIGIN_LEN 48
struct bms_pa_origin {
    uint32_t set;                               /* as in struct bms_priority_array */
    uint32_t cmd_seq;
    int32_t pid[BMS_PRIORITIES];                /* writer's process id; -1 if not known (loaded at start) */
    int64_t ts_sec[BMS_PRIORITIES];             /* when the slot was written (UTC), 0 if not known */
    char origin[BMS_PRIORITIES][BMS_ORIGIN_LEN]; /* "" if the writer gave none */
};

/* bmsd -> reader: override review. bmsd -L <s> gives an override at one of the reviewed priorities (-M, default 8,
   the manual operator) a review-by time: when no writer renews it (any write to that slot) for <s> seconds it is
   OVERDUE. bmsd keeps it and logs a warning naming who holds it, repeated every <s> seconds until someone renews or
   releases it; only on points listed with -A (safe to hand back) does bmsd release it itself. An expiry in the
   past therefore means overdue. (The struct keeps its name and layout from the earlier timed leases.) */
struct bms_lease {
    int32_t lease_s;                            /* 0: no leases */
    uint32_t mask;                              /* bit i set: priority i+1 is leased */
    int64_t expires[BMS_PRIORITIES];            /* UTC second the override is due for review, 0 if never */
};

#define DCMD_BMS_LEASE   __DIOF(_DCMD_MISC, 0x49, struct bms_lease)
#define DCMD_BMS_UPDATE  __DIOT(_DCMD_MISC, 0x42, struct bms_update)
#define DCMD_BMS_PA_ORIGIN __DIOF(_DCMD_MISC, 0x48, struct bms_pa_origin)
#define DCMD_BMS_UPDATE_AT __DIOT(_DCMD_MISC, 0x47, struct bms_update_at)
#define DCMD_BMS_PA      __DIOF(_DCMD_MISC, 0x46, struct bms_priority_array)
#define DCMD_BMS_READ    __DIOF(_DCMD_MISC, 0x45, struct bms_value)
#define DCMD_BMS_COMMAND __DIOF(_DCMD_MISC, 0x43, struct bms_command)
#define DCMD_BMS_INFO    __DIOF(_DCMD_MISC, 0x44, struct bms_info)

#endif
