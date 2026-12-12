/*
 * test_askcore - host test of the question service's tools on a recorded /dev/bms snapshot.
 *
 *   test_askcore ASK.conf POINTS.conf CONNECTIONS.conf SNAPSHOT              run the checks below
 *   test_askcore ASK.conf POINTS.conf CONNECTIONS.conf SNAPSHOT TOOL TEXT    print one answer
 *
 * SNAPSHOT: lines "<path>: <what /dev/bms/<path> read() prints>" (testdata/bms-snapshot.txt, 14 Nov 2026).
 * The checks are hand-written questions with the point each answer must use first and a phrase it must
 * contain; they test argument matching and the answers, not the router (tools/router has its own census).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "askcore.h"

static const struct {
    const char *tool, *text, *first_point, *phrase;
} CHECKS[] = {
    {"read_point", "what is the pump speed", "pump-1/speed", "20 Hz"},
    {"read_point", "ahu-1/supply-air-temp", "ahu-1/supply-air-temp", "°C"},
    {"read_point", "tank level", "tank-1/level", "46%"},
    {"read_point", "basement leak", "basement-leak-1/leak", "no value yet"},
    {"read_point", "xyzzy", NULL, "Which point?"},
    {"read_point", "is the tank getting low", "tank-1/level", "Tank level"},
    {"read_point", "what is the flow setpoint", "flow-loop-1/setpoint", "120"},
    {"read_point", "ups battery charge", "ups-1/battery-charge", "Battery charge"},
    {"read_point", "chilled water supply temperature", "chw-meter-1/supply-temp", "°C"},
    {"equipment_status", "how is the air handler doing", "ahu-1/supply-air-temp", "Air-handling unit 1"},
    {"equipment_status", "ups", "ups-1/on-battery", "Controls UPS"},
    {"equipment_status", "the chiller meter", "chw-meter-1/energy", "Chilled-water meter"},
    {"command_source", "why is the pump stuck at 40 percent, who set that", "pump-1/speed-command",
     "flow-loop-1 PI controller"},
    {"command_source", "who switched the AHU fan off", "ahu-1/supply-fan-command", "Priority 8 holds false and wins"},
    {"command_source", "who switched the AHU fan off", "ahu-1/supply-fan-command", "or OPC UA writes (uagwd -w 8)"},
    {"command_source", "flow setpoint", "flow-loop-1/setpoint", "Priority 8 holds 120"},
    {"active_alarms", "", "basement-leak-1/leak", "No active alarms"},
    {"active_alarms", "", "basement-leak-1/leak", "No data yet (not an alarm): basement-leak-1/leak"},
    {"forecast", "what will demand be in 3 hours", "grid/sa1-demand", "In 3h: 1330 MW"},
    {"forecast", "return air forecast", "ahu-1/return-air-temp", "not known yet"},
    {"forecast", "", "ahu-1/return-air-temp", "SA1 total demand"},
    {"setpoint_tracking", "is the supply air temperature on target", "ahu-1/supply-air-temp", "above the setpoint"},
    {"setpoint_tracking", "flow loop", "flow-meter-1/flow", "above the setpoint (0 %)"},
    /* the recording predates chiller-1/power, a submeter with no value here, so no remainder is claimed */
    {"energy_breakdown", "", "main-meter/active-power", "Metered: Supply pump 1"},
    {"energy_breakdown", "", "main-meter/active-power", "% of the site)"},
    {"outdoor_conditions", "", "weather/outdoor-air-temp", "PM2.5 5.7 µg/m³"},
    {"grid_conditions", "", "grid/sa1-price", "In 1h: 1395 MW"},
    {"point_metadata", "where does the tank level come from", "tank-1/level", "its own element IfcSensor.LEVELSENSOR"},
    {"point_metadata", "pump speed command", "pump-1/speed-command", "commands it at priority 16"},
};

static int load_snapshot(struct ask_site *s, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return -1;
    }
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        char *colon = strstr(line, ": ");
        if (!colon)
            continue;
        *colon = 0;
        for (int i = 0; i < s->npt; i++)
            if (!strcmp(s->pt[i].path, line) && ask_parse_line(&s->pt[i], colon + 2) == 0)
                n++;
    }
    fclose(f);
    s->now = 1794645240;                        /* 2026-11-14T08:34:00Z, just after the snapshot */
    return n;
}

int main(int argc, char **argv)
{
    if (argc != 5 && argc != 7) {
        fprintf(stderr, "usage: test_askcore ASK.conf POINTS.conf CONNECTIONS.conf SNAPSHOT [TOOL TEXT]\n");
        return 2;
    }
    struct ask_site s;
    char err[256];
    if (ask_load(&s, argv[1], argv[2], err, sizeof err)) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    if (ask_load_priorities(&s, argv[3], err, sizeof err)) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    /* the recording is of 14 Nov 2026; points added to the point file since then read as never updated */
    int n = load_snapshot(&s, argv[4]);
    if (n <= 0) {
        fprintf(stderr, "snapshot: no points\n");
        return 1;
    }
    if (n < s.npt)
        fprintf(stderr, "snapshot: %d of %d points (the others read as never updated)\n", n, s.npt);
    if (argc == 7) {
        struct sbuf o = {0};
        if (ask_answer(&s, argv[5], argv[6], &o)) {
            fprintf(stderr, "unknown tool %s\n", argv[5]);
            return 1;
        }
        printf("{%s}\n", o.b);
        sb_free(&o);
        ask_free(&s);
        return 0;
    }
    int bad = 0, total = (int)(sizeof CHECKS / sizeof CHECKS[0]);
    for (int k = 0; k < total; k++) {
        struct sbuf o = {0};
        int rc = ask_answer(&s, CHECKS[k].tool, CHECKS[k].text, &o);
        const char *pts = rc ? NULL : strstr(o.b, "\"points\":[");
        char want[128] = "";
        if (CHECKS[k].first_point)
            snprintf(want, sizeof want, "\"points\":[{\"path\":\"%s\"", CHECKS[k].first_point);
        int ok = rc == 0 && pts && (!*want || !strncmp(pts, want, strlen(want))) &&
                 strstr(o.b, CHECKS[k].phrase) != NULL;
        if (!ok) {
            bad++;
            printf("FAIL %s \"%s\": want %s / \"%s\"\n  got {%s}\n", CHECKS[k].tool, CHECKS[k].text,
                   CHECKS[k].first_point ? CHECKS[k].first_point : "-", CHECKS[k].phrase, o.b ? o.b : "");
        }
        sb_free(&o);
    }
    /* A control loop's priority names the loop only on the loop's own command point: the fan command at 16
     * (as on 15 Nov 2026) is not flow-loop-1's, whose priority is also 16. */
    for (int i = 0; i < s.npt; i++)
        if (!strcmp(s.pt[i].path, "ahu-1/supply-fan-command")) {
            s.pt[i].pa_set = 1u << 15;
            s.pt[i].pa[15] = s.pt[i].cmd_value = 1;
            s.pt[i].cmd_priority = 16;
        }
    struct sbuf o = {0};
    total++;
    if (ask_answer(&s, "command_source", "ahu-1/supply-fan-command", &o) || !strstr(o.b, "Priority 16 holds true and wins") ||
        !strstr(o.b, "a plain text write (value@16)") || strstr(o.b, "flow-loop-1")) {
        bad++;
        printf("FAIL command_source on a priority-16 fan command\n  got {%s}\n", o.b ? o.b : "");
    }
    sb_free(&o);
    /* A slot whose writer named itself to bmsd: the BACnet operator's override and the loop under it, as in the
     * rehearsal of 21 Nov 2026; the override is three days old. */
    for (int i = 0; i < s.npt; i++)
        if (!strcmp(s.pt[i].path, "pump-1/speed-command")) {
            s.pt[i].pa_set = 1u << 7 | 1u << 15;
            s.pt[i].pa[7] = s.pt[i].pa[15] = s.pt[i].cmd_value = 80;
            s.pt[i].cmd_priority = 8;
            snprintf(s.pt[i].pa_origin[7], sizeof s.pt[i].pa_origin[7], "bacnet 192.168.1.20:47809");
            s.pt[i].pa_ts[7] = s.now - 3 * 86400;
            snprintf(s.pt[i].pa_origin[15], sizeof s.pt[i].pa_origin[15], "ctrld");
            s.pt[i].pa_ts[15] = s.now - 30;
        }
    o = (struct sbuf){0};
    total++;
    if (ask_answer(&s, "command_source", "pump-1/speed-command", &o) || !strstr(o.b, "Priority 8 holds 80% and wins") ||
        !strstr(o.b, "a BACnet client at 192.168.1.20:47809") || !strstr(o.b, "3 days ago") ||
        !strstr(o.b, "flow-loop-1") || strstr(o.b, "OPC UA writes")) {
        bad++;
        printf("FAIL command_source with recorded origins\n  got {%s}\n", o.b ? o.b : "");
    }
    sb_free(&o);
    printf("%d checks, %d failed\n", total, bad);
    ask_free(&s);
    return bad != 0;
}
