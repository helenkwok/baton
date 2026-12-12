"""Fits EnergyPlus HeatPump:AirToWater multi-speed heating curves to a manufacturer's capacity table and prints them as
Python for sim/heatpump.py and as EnergyPlus Curve objects.

Data: sim/data/cahv-z450ya-hpb.csv, transcribed from Mitsubishi Electric data book MEES26K028 (CAHV-Z450YA-HPB, R290,
40 kW air-to-water monobloc), section 7-1 "Correction by temperature", printed pages 10-13: capacity and power input
at 100 %, 75 %, 50 % and lower-limit operating capacity, by outdoor air (OAT) and outlet water (LWT) temperature;
EN 14511 based, RH 85 %, water dT 5 K. https://library.mitsubishielectric.co.uk/pdf/download_full/5694

Curve form (EnergyPlus 26.2, src/EnergyPlus/PlantLoopHeatPumpEIR.cc, HeatPump:AirToWater with several speeds):
x = leaving water temperature, y = outdoor air temperature; for each speed s
  capacity_s = rated capacity_s * CapFT_s(x, y)
  power_s    = capacity_s / rated COP_s * EIRFT_s(x, y)
and a load between two speeds takes power interpolated linearly in the load; below the lowest speed the compressor
cycles. Each of the data book's four load levels is one speed, rated at its A7/W45 value. Its tables are steady
operation at that level, so every speed's EIR-of-part-load curve is 1.

Fit range: OAT -15..35 C, LWT 35..65 C (the simulator's range); outside it the inputs are clamped, as EnergyPlus does
with a curve's minimum and maximum x and y. The -25 and -20 C columns (a protection mode in the table), LWT 25 (only
from +2 C) and 70..75 C are left out. Where a level's capacity sits flat at its setting (the "100 %" level holds
40.0 kW from +5 C up: the inverter is limited to its rating), the curve is capped at that value (EnergyPlus's Maximum
Curve Output).

Run: python3 -I sim/fit_awhp.py  (no packages needed)
"""
import csv
import os

HERE = os.path.dirname(os.path.abspath(__file__))
LEVELS = ('lower limit', '50%', '75%', '100%')       # speeds 1..4
RATED_LWT, RATED_OAT = 45.0, 7.0                     # EN 14511 A7/W45, the data book's nominal rating point
OAT_MIN, OAT_MAX, LWT_MIN, LWT_MAX = -15.0, 35.0, 35.0, 65.0


def load(path=os.path.join(HERE, 'data', 'cahv-z450ya-hpb.csv')):
    t = {}
    with open(path, newline='') as f:
        for r in csv.DictReader(f):
            t[(r['operating_capacity'], float(r['oat_c']), float(r['lwt_c']))] = (float(r['capacity_kw']),
                                                                                   float(r['power_kw']))
    return t


def solve(a, b):
    """Gaussian elimination with partial pivoting."""
    n = len(b)
    m = [row[:] + [b[i]] for i, row in enumerate(a)]
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(m[r][c]))
        m[c], m[p] = m[p], m[c]
        for r in range(c + 1, n):
            f = m[r][c] / m[c][c]
            for k in range(c, n + 1):
                m[r][k] -= f * m[c][k]
    x = [0.0] * n
    for r in range(n - 1, -1, -1):
        x[r] = (m[r][n] - sum(m[r][k] * x[k] for k in range(r + 1, n))) / m[r][r]
    return x


def bq_terms(x, y):
    return [1.0, x, x * x, y, y * y, x * y]


def biquadratic(c, x, y):
    return sum(k * t for k, t in zip(c, bq_terms(x, y)))


def lstsq(pts, anchor=None, weight=200.0):
    """Least-squares biquadratic through (x, y, z) points; with anchor (x, y, z) weighted so the curve passes through
    it (then normalised exactly), which keeps the shape of the fit where plain scaling would stretch it."""
    pts = list(pts)
    ws = [1.0] * len(pts)
    if anchor:
        pts.append(anchor)
        ws.append(weight)
    rows = [bq_terms(x, y) for x, y, _ in pts]
    ata = [[sum(w * r[i] * r[j] for r, w in zip(rows, ws)) for j in range(6)] for i in range(6)]
    aty = [sum(w * r[i] * p[2] for r, p, w in zip(rows, pts, ws)) for i in range(6)]
    c = solve(ata, aty)
    if anchor:
        k = biquadratic(c, anchor[0], anchor[1]) / anchor[2]
        c = [v / k for v in c]
    return c


def in_range(oat, lwt):
    return OAT_MIN <= oat <= OAT_MAX and LWT_MIN <= lwt <= LWT_MAX


def fit_speed(t, level):
    """(rated kW, rated COP, CapFT, CapFT max output, CapFT max y, EIRFT, cap points, eir points)."""
    q0, p0 = t[(level, RATED_OAT, RATED_LWT)]
    cells = {(o, w): v for (lvl, o, w), v in t.items() if lvl == level and in_range(o, w)}
    # capacity: where it sits flat at its highest value the inverter is limiting it; fit the rest and cap the curve
    # capacity: from the outdoor temperature where every water temperature is at the level's highest value, the
    # inverter is holding it there; the curve's y (outdoor air) stops at that temperature and its output is capped
    qmax = max(q for q, _ in cells.values())
    oats = sorted({o for o, _ in cells})
    flat_from = next((o for o in oats if all(q >= qmax - 0.05 for (o2, _), (q, _) in cells.items() if o2 >= o)),
                     OAT_MAX)
    cap_pts = [(w, o, q / q0) for (o, w), (q, _) in cells.items() if o <= flat_from]
    if len({o for _, o, _ in cap_pts}) < 3:         # too few outdoor temperatures below the flat part to fit
        flat_from, cap_pts = OAT_MAX, [(w, o, q / q0) for (o, w), (q, _) in cells.items()]
    # both curves are 1 at the rated point, as EnergyPlus expects of them
    capft = lstsq(cap_pts, (RATED_LWT, min(flat_from, RATED_OAT), 1.0))
    eir_pts = [(w, o, (p / q) / (p0 / q0)) for (o, w), (q, p) in cells.items()]
    eirft = lstsq(eir_pts, (RATED_LWT, RATED_OAT, 1.0))
    all_cap = [(w, o, q / q0) for (o, w), (q, _) in cells.items()]
    return q0, q0 / p0, capft, qmax / q0, flat_from, eirft, all_cap, eir_pts


def fit(t):
    return [fit_speed(t, lvl) for lvl in LEVELS]


def check(t, speeds):
    """Fit errors, and how far the COP the curves give is from the table's, by level, over the fit range."""
    lines = []
    for lvl, (q0, cop0, capft, cmax, ymax, eirft, cap_pts, eir_pts) in zip(LEVELS, speeds):
        ec = [min(cmax, biquadratic(capft, x, min(ymax, y))) / z - 1.0 for x, y, z in cap_pts]
        cop_err = []
        for (l2, o, w), (q, p) in t.items():
            if l2 == lvl and in_range(o, w):
                cop_err.append((cop0 / biquadratic(eirft, w, o)) / (q / p) - 1.0)
        rms = lambda v: (sum(e * e for e in v) / len(v)) ** 0.5
        lines.append('# %-11s %4.1f kW COP %.2f | capacity max %.1f %% rms %.1f %% | COP max %.1f %% rms %.1f %% '
                     '(%d cells)' % (lvl, q0, cop0, 100 * max(map(abs, ec)), 100 * rms(ec),
                                     100 * max(map(abs, cop_err)), 100 * rms(cop_err), len(cop_err)))
    return lines


def python(speeds):
    out = ['# fitted by sim/fit_awhp.py: (rated kW, rated COP at A7/W45, CapFT, CapFT max, CapFT max outdoor C, EIRFT)']
    out.append('SPEEDS = [')
    for q0, cop0, capft, cmax, ymax, eirft, *_ in speeds:
        f = lambda c: '(' + ', '.join('%.6g' % v for v in c) + ')'
        out.append('    (%.1f, %.4g, %s, %.4g, %g,\n     %s),' % (q0, cop0, f(capft), cmax, ymax, f(eirft)))
    out.append(']')
    return '\n'.join(out)


def idf(speeds):
    names = ('Coefficient1 Constant', 'Coefficient2 x', 'Coefficient3 x**2', 'Coefficient4 y', 'Coefficient5 y**2',
             'Coefficient6 x*y')
    out = []
    for i, (q0, cop0, capft, cmax, ymax, eirft, *_) in enumerate(speeds, 1):
        out.append('! speed %d (%s): rated heating capacity %.1f kW, rated COP %.3f at A7/W45' % (i, LEVELS[i - 1], q0,
                                                                                               cop0))
        for name, c, lo, hi, ym in (('CAHV_CapFT_%d' % i, capft, 0.0, cmax, ymax),
                                    ('CAHV_EIRFT_%d' % i, eirft, 0.3, 3.0, OAT_MAX)):
            out.append('Curve:Biquadratic,\n    %s,  !- Name' % name)
            out += ['    %.6g,  !- %s' % (v, n) for v, n in zip(c, names)]
            out.append('    %g,  !- Minimum Value of x\n    %g,  !- Maximum Value of x\n    %g,  !- Minimum Value of y\n'
                       '    %g,  !- Maximum Value of y\n    %g,  !- Minimum Curve Output\n    %.4g,  !- Maximum Curve '
                       'Output\n    Temperature,  !- Input Unit Type for X\n    Temperature,  !- Input Unit Type for Y\n'
                       '    Dimensionless;  !- Output Unit Type\n' % (LWT_MIN, LWT_MAX, OAT_MIN, ym, lo, hi))
    return '\n'.join(out)


if __name__ == '__main__':
    table = load()
    sp = fit(table)
    print('\n'.join(check(table, sp)))
    print(python(sp))
    print()
    print(idf(sp))
