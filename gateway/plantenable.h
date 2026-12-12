/*
 * Heating hot-water plant enable (ASHRAE Guideline 36-2018 Addendum y, section 5.21.2): the plant runs only when the
 * loads ask for it and it is cool enough outside to need heat.
 *   enable  when it has been off for at least min_off_s, requests > I, and OAT < HW-LOT (and the schedule is on)
 *   disable when it has been on for at least min_on_s, and requests <= I for no_request_s, or OAT > HW-LOT + deadband
 *           (or the schedule is off)
 * Defaults per the guideline: I = 0, 15 min minimum on and off, 3 min without requests, HW-LOT + 1 F (0.56 K).
 * ctrld uses it to command the heat pump's run command; the heat pump's own envelope and protections still apply.
 * With a pump (ps_update below), the heat pump is enabled only once its pump is on and flow is proven.
 * If the outdoor temperature is unknown, the lockout cannot be judged and only the requests decide (heat stays
 * available); the guideline does not say, so this is our choice.
 *
 * Header only, no QNX calls: host-tested by test_plantenable.c.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PLANTENABLE_H
#define PLANTENABLE_H

#include <math.h>

struct plant_enable {
    double lockout, deadband;               /* HW-LOT and the margin above it that disables, in the OAT's units */
    double ignore;                          /* I: requests ignored */
    double min_on_s, min_off_s, no_request_s;
    int on;
    double t_change;                        /* seconds: when it last turned on or off */
    double t_quiet;                         /* seconds: since when requests have been <= I; NAN while there are more */
};

/* why the plant is in its state, for the operator */
enum pe_reason { PE_ON, PE_NO_REQUESTS, PE_LOCKED_OUT, PE_MIN_OFF, PE_MIN_ON, PE_SCHEDULE };

/* start in the state the plant is in now, with its minimum times already served (no history after a restart) */
static inline void pe_init(struct plant_enable *p, int on, double now)
{
    p->on = on;
    p->t_change = now - fmax(p->min_on_s, p->min_off_s);
    p->t_quiet = NAN;
}

/* one call per control cycle; returns the state and sets *why */
static inline int pe_update(struct plant_enable *p, double requests, double oat, int schedule, double now,
                            enum pe_reason *why)
{
    double r = isfinite(requests) ? floor(requests + 0.5) : 0.0;
    int asking = r > p->ignore;
    int locked = isfinite(oat) && (p->on ? oat > p->lockout + p->deadband : oat >= p->lockout);
    if (asking)
        p->t_quiet = NAN;
    else if (isnan(p->t_quiet))
        p->t_quiet = now;
    double since = now - p->t_change;
    enum pe_reason w;
    if (!p->on) {
        if (!schedule)
            w = PE_SCHEDULE;
        else if (locked)
            w = PE_LOCKED_OUT;
        else if (!asking)
            w = PE_NO_REQUESTS;
        else if (since < p->min_off_s)
            w = PE_MIN_OFF;
        else {
            p->on = 1;
            p->t_change = now;
            w = PE_ON;
        }
    } else {
        int quiet = !asking && now - p->t_quiet >= p->no_request_s;
        if (schedule && !locked && !quiet)
            w = PE_ON;
        else if (since < p->min_on_s)
            w = PE_MIN_ON;
        else {
            p->on = 0;
            p->t_change = now;
            w = !schedule ? PE_SCHEDULE : locked ? PE_LOCKED_OUT : PE_NO_REQUESTS;
        }
    }
    if (why)
        *why = w;
    return p->on;
}

/*
 * The plant's dedicated hot-water pump and proof of flow, after the event sequencing of LBNL's Modelica Buildings
 * Library for a heat pump with a dedicated primary pump (Templates.Plants.Controls.HeatPumps.Subsequences.
 * EventSequencingSingle, from Guideline 36-2024, adapted; no isolation valves here):
 *   plant enabled:  the pump is commanded on; the heat pump is enabled only while flow is proven
 *                   (proof lost: the heat pump is disabled at once, the pump stays commanded on)
 *   plant disabled: the heat pump is disabled; the pump runs on for overrun_s (the heat pump's internal shutdown
 *                   cycle, 3 min by default there, to be set from the unit) after the heat pump last ran, then stops
 * hp_on is the heat pump's run command as it stands (whoever holds it): while an operator holds the heat pump on,
 * the pump runs too, and the run-on counts from when the heat pump actually stops.
 */
struct plant_seq {
    double overrun_s;
    int hp_was_on;
    double t_hp_off;                        /* seconds: when the heat pump's command last went off; NAN if never */
};

static inline void ps_init(struct plant_seq *s, int hp_on)
{
    s->hp_was_on = hp_on;
    s->t_hp_off = NAN;
}

/* one call per control cycle: sets the pump and heat pump commands the sequence wants */
static inline void ps_update(struct plant_seq *s, int plant_on, int proven, int hp_on, double now, int *pump,
                             int *hp)
{
    if (s->hp_was_on && !hp_on)
        s->t_hp_off = now;
    s->hp_was_on = hp_on;
    int run_on = !isnan(s->t_hp_off) && now - s->t_hp_off < s->overrun_s;
    *hp = plant_on && proven;
    *pump = plant_on || hp_on || run_on;
}

#endif
