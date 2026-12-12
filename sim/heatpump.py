"""Air-to-water heat pump, 40 kW, as its own controller runs it: performance from a real unit's data book, inverter
part load, on/off cycling below minimum modulation with minimum run and off times, frost and reverse-cycle defrost, an
operating envelope, trips and lockout, and a buffer tank on the loop.

Performance (model 'curves', the default): EnergyPlus HeatPump:AirToWater multi-speed heating curves fitted by
sim/fit_awhp.py to Mitsubishi Electric's published capacity tables for the CAHV-Z450YA-HPB (R290, 40 kW; data book
MEES26K028, section 7-1, pages 10-13; sim/data/cahv-z450ya-hpb.csv). Its four tabulated load levels (lower limit, 50 %,
75 %, 100 %) are four speeds, each with a biquadratic capacity and EIR curve of leaving water and outdoor air
temperature; a load between two speeds takes power interpolated linearly in the load, as EnergyPlus does (but with
each speed's own rated COP: EnergyPlus 26.2 uses the upper speed's for both). Each curve is 1 at the rated point
(A7/W45). The fit's errors against the table over -15..35 C outdoor and 35..65 C water: capacity rms under 3 % and COP
rms 3 to 5 % for the upper three speeds; 9 % and 8.5 % (worst 18 % and 27 %) for the lowest, whose table is not smooth. The data book does not say whether its figures below +6 C include defrost; they are
treated here as steady state and defrost is modelled on its own, so defrost losses may be counted partly twice.
Model 'table' is the earlier illustrative map (60 kW class, not any manufacturer's data), kept as a fallback.

Modbus register map (unit 3; see points/demo-plant.csml.json, hp-1):
  coil 0                run command (cycling it off and on also resets a lockout)
  discrete inputs 0..2  compressor running, fault (tripped or locked out), defrost active
  holding 0             supply-water setpoint, uint16, 0.1 C
  input 0..8            leaving, entering, outdoor air (int16, 0.1 C), compressor speed (uint16, 0.1 %), heat output
                        (0.1 kW), electric power (0.01 kW), COP (0.01), operating mode, alarm code (uint16)
  input 9..16           electric energy, heat energy (uint32 big-endian, 0.01 kWh), compressor run hours (uint32,
                        0.1 h), compressor starts (uint32)
  input 17, 18          maximum supply temperature now (int16, 0.1 C), compressor starts in the last hour (uint16)
COP is EN 14511 style: heat out over all electricity in (compressor, fan, pump share, controls).
"""
import random
from bisect import bisect_right

# fallback model 'table': illustrative full-load capacity (kW) and COP; rows outdoor air (C), columns leaving water (C)
MAP_OAT = [-15.0, -7.0, 2.0, 7.0, 12.0, 20.0]
MAP_LWT = [35.0, 45.0, 55.0, 65.0]
MAP_CAP = [[37, 35, 32, 29], [44, 42, 39, 36], [51, 49, 46, 43],
           [60, 58, 55, 51], [66, 63, 60, 56], [72, 69, 65, 61]]
MAP_COP = [[2.2, 1.8, 1.5, 1.2], [2.8, 2.3, 1.9, 1.6], [3.7, 2.9, 2.4, 2.0],
           [4.4, 3.5, 2.8, 2.3], [5.0, 3.9, 3.1, 2.5], [5.9, 4.6, 3.6, 2.9]]

# operating modes (input register 7)
OFF, STANDBY, HEATING, DEFROST, START_DELAY, TRIPPED, LOCKOUT = range(7)
MODES = {OFF: 'off', STANDBY: 'standby (water satisfied)', HEATING: 'heating', DEFROST: 'defrost',
         START_DELAY: 'start delay (anti-short-cycle)', TRIPPED: 'tripped, restarts by itself',
         LOCKOUT: 'locked out (cycle the run command)'}
# alarm codes (input register 8)
ALARM_NONE, ALARM_HP, ALARM_LOW_AMBIENT, ALARM_FLOW, ALARM_LOCKOUT = 0, 11, 21, 31, 90
ALARMS = {ALARM_NONE: 'none', ALARM_HP: 'high refrigerant pressure', ALARM_LOW_AMBIENT: 'outdoor air below -20 C',
          ALARM_FLOW: 'water flow switch open', ALARM_LOCKOUT: 'three trips in an hour: locked out'}


def interp2(table, oat, lwt):
    """Bilinear interpolation in the map, clamped at its edges."""
    def at(axis, x):
        x = max(axis[0], min(axis[-1], x))
        i = max(0, min(len(axis) - 2, bisect_right(axis, x) - 1))
        return i, (x - axis[i]) / (axis[i + 1] - axis[i])
    i, fi = at(MAP_OAT, oat)
    j, fj = at(MAP_LWT, lwt)
    a = table[i][j] * (1 - fj) + table[i][j + 1] * fj
    b = table[i + 1][j] * (1 - fj) + table[i + 1][j + 1] * fj
    return a * (1 - fi) + b * fi


# model 'curves': fitted by sim/fit_awhp.py; per speed (rated kW, rated COP at A7/W45, CapFT, CapFT max output,
# CapFT max outdoor C, EIRFT); curves take x = leaving water C (35..65), y = outdoor air C (-15..35), clamped
SPEEDS = [
    (9.9, 3.808, (1.65292, -0.0345969, 0.000368939, 0.0203618, 0.00093703, -0.000100341), 2.475, 35,
     (1.70311, -0.0364846, 0.000656347, -0.0368307, 0.000915873, -0.000563401)),
    (20.0, 4.255, (0.90707, 0.00372674, -3.9878e-05, 0.0007892, 0.000149342, -2.17848e-05), 1.225, 35,
     (1.14321, -0.0175647, 0.000420753, -0.0132842, 0.000230526, -0.000390881)),
    (30.0, 3.529, (1.01088, -0.000413163, 3.30358e-06, -6.80501e-05, -6.82171e-06, 5.82051e-06), 1, 35,
     (1.47549, -0.02476, 0.000446783, -0.0334578, 0.000431467, -0.000168131)),
    (40.0, 3.175, (0.98863, 0.000171399, -9.82213e-06, 0.00586237, -0.000526189, 3.28448e-05), 1, 5,
     (1.23251, -0.0166127, 0.000351195, -0.0206485, 0.000353587, -0.000218735)),
]
CURVE_LWT, CURVE_OAT = (35.0, 65.0), (-15.0, 35.0)


def biquadratic(c, x, y):
    return c[0] + c[1] * x + c[2] * x * x + c[3] * y + c[4] * y * y + c[5] * x * y


def speed_points(lwt, oat):
    """[(capacity kW, electric kW)] at each speed, from the curves; capacities made non-decreasing."""
    x = max(CURVE_LWT[0], min(CURVE_LWT[1], lwt))
    y = max(CURVE_OAT[0], min(CURVE_OAT[1], oat))
    out, prev = [], 0.0
    for q0, cop0, capft, cmax, ymax, eirft in SPEEDS:
        q = max(prev, q0 * max(0.0, min(cmax, biquadratic(capft, x, min(ymax, y)))))
        out.append((q, q / cop0 * biquadratic(eirft, x, y)))
        prev = q
    return out


def curve_power(q, lwt, oat):
    """Electric kW for q kW of heat (at or above the lowest speed), interpolated between the speeds around it."""
    pts = speed_points(lwt, oat)
    lo = pts[0]
    for hi in pts:
        if q <= hi[0] or hi is pts[-1]:
            if hi[0] - lo[0] < 1e-6:
                return hi[1] * q / max(hi[0], 1e-6)
            f = min(1.0, (q - lo[0]) / (hi[0] - lo[0]))
            return lo[1] + f * (hi[1] - lo[1])
        lo = hi


def max_supply(oat, model='curves'):
    """Operating envelope. 'curves': the data book's, 75 C leaving water down to -15 C outside, 70 C at -20 C (the
    site's low-ambient cutoff stops it below -20 C, though the unit runs to -25 C). 'table': 65 C down to 0 C, 55 C at
    -15 C."""
    if model == 'curves':
        return 75.0 if oat >= -15.0 else 70.0
    return 65.0 if oat >= 0.0 else max(52.0, 65.0 + (65.0 - 55.0) / 15.0 * oat)


def part_load_factor(plr):
    """COP at part load over COP at full speed, for an inverter compressor: best near half speed."""
    return 1.0 + 0.6 * plr * (1.0 - plr)


def frost_rate(oat, rh):
    """Frost index gained per hour of running (1.0 starts a defrost): most around 0 to 3 C in humid air."""
    if oat >= 6.0 or oat < -20.0:
        return 0.0
    peak = max(0.0, 1.0 - abs(oat - 1.5) / 8.0)
    return (0.5 + 1.5 * peak) * max(0.0, (rh - 50.0) / 40.0)


class HeatPump:
    MIN_MOD = 0.25                      # 'table': minimum compressor modulation (fraction of full-load capacity)
    MIN_RUN_S, MIN_OFF_S = 180.0, 300.0
    MAX_STARTS_PER_H = 6
    START_PENALTY_S = 120.0             # COP lower for the first two minutes of each run
    DEFROST_S = 300.0
    FLOW_LPS = 1.2                      # through the condenser
    LOOP_L = 800.0                      # 500 l buffer tank and the loop's 300 l
    AUX_KW, STANDBY_KW = 0.1, 0.06      # controls; the map's COP already carries the fan and pump

    def __init__(self, model='curves'):
        assert model in ('curves', 'table')
        self.model = model
        self.run_cmd, self.sp_cmd = True, 40.0
        self.loop_t = 38.0                       # buffer tank (well mixed), = entering water
        self.lwt, self.ewt, self.oat, self.rh = 40.0, 38.0, 20.0, 70.0
        self.speed = self.heat_kw = self.kw = self.cop = 0.0
        self.kwh, self.heat_kwh = 21650.0, 86400.0
        self.run_h, self.starts = 4180.0, 9312
        self.mode, self.alarm = HEATING, ALARM_NONE
        self.on, self.t_state = False, 1e9        # compressor on, seconds since it last started or stopped
        self.frost, self.defrost_left = 0.0, 0.0
        self.start_times = []                     # elapsed seconds of recent starts
        self.trip_times, self.trip_left = [], 0.0
        self.el = 0.0                             # model time (s)
        self.prev_run_cmd = True
        self.inject = None                        # alarm code to trip on at the next step (tests, demo schedule)

    # ---- what the unit reports
    def target(self):
        return min(max(25.0, min(65.0, self.sp_cmd)), max_supply(self.oat, self.model))

    def starts_last_hour(self):
        return sum(1 for t in self.start_times if t > self.el - 3600.0)

    def frost_factor(self):
        return 1.0 - 0.1 * min(1.0, self.frost)

    def full_capacity(self):
        if self.model == 'curves':
            return speed_points(self.lwt, self.oat)[-1][0] * self.frost_factor()
        return interp2(MAP_CAP, self.oat, self.lwt) * self.frost_factor()

    def min_capacity(self):
        """Heat at the lowest compressor speed: below it the unit cycles on and off."""
        if self.model == 'curves':
            return speed_points(self.lwt, self.oat)[0][0] * self.frost_factor()
        return self.MIN_MOD * self.full_capacity()

    def full_load_cop(self):
        if self.model == 'curves':
            q, kw = speed_points(self.lwt, self.oat)[-1]
            return q / kw
        return interp2(MAP_COP, self.oat, self.lwt)

    # ---- one step of dt seconds; load_kw is what the heating loop draws from the buffer tank
    def step(self, dt, oat, rh, load_kw):
        self.el += dt
        self.t_state += dt
        self.oat, self.rh = oat, rh
        # run command edge: off then on resets a lockout
        if self.run_cmd and not self.prev_run_cmd and self.mode == LOCKOUT:
            self.mode, self.alarm, self.trip_times = OFF, ALARM_NONE, []
        self.prev_run_cmd = self.run_cmd
        self.trip_left = max(0.0, self.trip_left - dt)
        if self.inject is not None:
            self._trip(self.inject)
            self.inject = None
        if self.oat < -20.0 and self.mode not in (TRIPPED, LOCKOUT):
            self._trip(ALARM_LOW_AMBIENT)
        q, kw = 0.0, self.STANDBY_KW
        if not self.run_cmd:
            self._stop()
            self.mode = LOCKOUT if self.mode == LOCKOUT else OFF
        elif self.mode == LOCKOUT:
            self._stop()
        elif self.mode == TRIPPED:
            self._stop()
            if self.trip_left <= 0.0 and not (self.alarm == ALARM_LOW_AMBIENT and self.oat < -18.0):
                self.mode, self.alarm = STANDBY, ALARM_NONE
        if self.run_cmd and self.mode not in (TRIPPED, LOCKOUT):
            q, kw = self._control(dt, load_kw)
        # buffer tank: what the unit puts in less what the loop takes out
        c = self.LOOP_L * 4.186                                  # kJ/K
        self.loop_t += (q - load_kw) * dt / c
        self.loop_t = max(5.0, self.loop_t)
        self.ewt = self.loop_t
        self.lwt = self.loop_t + q / (self.FLOW_LPS * 4.186)
        self.heat_kw = q
        self.kw = kw
        self.cop = q / kw if q > 0.5 else 0.0
        self.kwh += kw * dt / 3600.0
        self.heat_kwh += max(0.0, q) * dt / 3600.0
        if self.on:
            self.run_h += dt / 3600.0
        self.start_times = [t for t in self.start_times if t > self.el - 3600.0]

    def _control(self, dt, load_kw):
        sp = self.target()
        cap = self.full_capacity()
        qmin = min(cap, self.min_capacity())
        if self.mode == DEFROST:
            self.defrost_left -= dt
            if self.defrost_left <= 0.0:
                self.mode, self.frost = HEATING, 0.0
            else:                                                 # reverse cycle: heat taken from the loop
                full_kw = cap / self.full_load_cop()
                self.speed = 70.0
                return -0.25 * cap, 0.6 * full_kw + self.AUX_KW
        # when to run: on below the setpoint, off once well above it at minimum speed
        if self.on:
            if self.lwt > sp + 2.0 and self.t_state >= self.MIN_RUN_S and load_kw < qmin:
                self._stop()
        else:
            want = self.lwt < sp - 1.5 or (self.loop_t < sp - 1.0 and load_kw >= qmin)
            if want:
                ok = self.t_state >= self.MIN_OFF_S and self.starts_last_hour() < self.MAX_STARTS_PER_H
                if ok:
                    self.on, self.t_state = True, 0.0
                    self.starts += 1
                    self.start_times.append(self.el)
                else:
                    self.mode = START_DELAY
                    self.speed = 0.0
                    return 0.0, self.STANDBY_KW + 0.04
        if not self.on:
            self.mode, self.speed = STANDBY, 0.0
            return 0.0, self.STANDBY_KW + 0.04
        self.mode = HEATING
        # modulation: cover the load and close the gap to the setpoint over about five minutes
        want_q = load_kw + (sp - self.lwt) * self.LOOP_L * 4.186 / 300.0
        q = max(qmin, min(cap, want_q))
        plr = q / cap
        self.speed += max(-1.5 * dt, min(1.5 * dt, 100.0 * plr - self.speed))      # compressor ramps 1.5 %/s
        q = cap * self.speed / 100.0
        if self.model == 'curves':                    # part load is in the data book's tables
            qe = max(q, qmin) / self.frost_factor()   # frost is applied below, as in the table model
            cop = qe / curve_power(qe, self.lwt, self.oat)
        else:
            cop = interp2(MAP_COP, self.oat, self.lwt) * part_load_factor(self.speed / 100.0)
        cop *= 1.0 - 0.12 * min(1.0, self.frost)                                     # frost on the coil
        if self.t_state < self.START_PENALTY_S:
            cop *= 0.75
        q *= 1.0 + random.gauss(0, 0.005)
        # frost grows while running in cold humid air; at 1.0 the unit defrosts
        self.frost += frost_rate(self.oat, self.rh) * dt / 3600.0
        if self.frost >= 1.0:
            self.mode, self.defrost_left = DEFROST, self.DEFROST_S * min(1.5, 0.6 + 0.4 * self.frost)
        return q, q / cop + self.AUX_KW

    def _stop(self):
        if self.on:
            self.on, self.t_state = False, 0.0
        self.speed = 0.0

    def _trip(self, code):
        self._stop()
        self.trip_times = [t for t in self.trip_times if t > self.el - 3600.0] + [self.el]
        if len(self.trip_times) >= 3:
            self.mode, self.alarm = LOCKOUT, code
        else:
            self.mode, self.alarm, self.trip_left = TRIPPED, code, 600.0

    def values(self):
        return {
            'hp-1/running': self.on and self.mode in (HEATING, DEFROST), 'hp-1/fault': self.mode in (TRIPPED, LOCKOUT),
            'hp-1/defrost': self.mode == DEFROST,
            'hp-1/leaving-water-temp': self.lwt, 'hp-1/entering-water-temp': self.ewt,
            'hp-1/outdoor-air-temp': self.oat + random.gauss(0, 0.05), 'hp-1/compressor-speed': self.speed,
            'hp-1/heat-output': max(0.0, self.heat_kw), 'hp-1/power': self.kw, 'hp-1/cop': self.cop,
            'hp-1/operating-mode': self.mode, 'hp-1/alarm-code': self.alarm,
            'hp-1/energy': self.kwh, 'hp-1/heat-energy': self.heat_kwh, 'hp-1/run-hours': self.run_h,
            'hp-1/starts': self.starts, 'hp-1/max-supply-temp': max_supply(self.oat, self.model),
            'hp-1/starts-last-hour': self.starts_last_hour(),
        }
