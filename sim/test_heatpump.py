"""Heat pump model (sim/heatpump.py) in fieldsim: the performance map, part load and cycling, defrost, the operating
envelope, trips and lockout, and what an override that holds hot water costs, measured the way a meter would (energy
counters over an hour, not one instant). Run: python3 -m unittest sim/test_heatpump.py"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fieldsim  # noqa: E402
import heatpump as hpm  # noqa: E402


class Weather:
    def __init__(self, t, rh=70.0):
        self.outdoor_t, self.humidity, self.solar, self.ok = t, rh, 0.0, True

    def local_hour(self):
        return 12.0


def plant(sp, oat, rh=70.0):
    p = fieldsim.Plant()
    p.weather = Weather(oat, rh)
    p.hp.sp_cmd = sp
    return p


def run(p, seconds):
    for _ in range(int(seconds)):
        p.step(1.0)


def hour_average(sp, oat, rh=70.0, warm=3600):
    """Electricity and heat over an hour after the loop has settled: (kW, kW, COP)."""
    p = plant(sp, oat, rh)
    run(p, warm)
    e0, h0 = p.hp.kwh, p.hp.heat_kwh
    run(p, 3600)
    kw, heat = p.hp.kwh - e0, p.hp.heat_kwh - h0
    return kw, heat, heat / kw


class CurvesTest(unittest.TestCase):
    """The default model: EnergyPlus multi-speed curves fitted to the CAHV-Z450YA-HPB data book (sim/fit_awhp.py)."""
    TABLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'data', 'cahv-z450ya-hpb.csv')

    def test_rated_point_exact(self):
        # data book: A7/W45 at each load level, capacity kW and COP
        for (q, kw), (q0, cop0) in zip(hpm.speed_points(45, 7), [(9.9, 9.9 / 2.6), (20.0, 20 / 4.7), (30.0, 30 / 8.5),
                                                               (40.0, 40 / 12.6)]):
            self.assertAlmostEqual(q, q0, places=3)  # coefficients printed to 6 significant figures
            self.assertAlmostEqual(q / kw, cop0, places=3)  # coefficients printed to 6 significant figures

    def test_close_to_the_table_in_the_heating_range(self):
        import csv
        with open(self.TABLE, newline='') as f:
            rows = [r for r in csv.DictReader(f) if r['operating_capacity'] == '100%']
        errs = []
        for r in rows:
            oat, lwt = float(r['oat_c']), float(r['lwt_c'])
            if -15 <= oat <= 16 and 35 <= lwt <= 65:
                q, kw = hpm.speed_points(lwt, oat)[-1]
                errs.append(abs((q / kw) / (float(r['capacity_kw']) / float(r['power_kw'])) - 1.0))
        self.assertGreater(len(errs), 40)
        self.assertLess(max(errs), 0.10)                       # full-load COP within 10 % from -15 to 16 C outside
        self.assertLess((sum(e * e for e in errs) / len(errs)) ** 0.5, 0.05)

    def test_cop_falls_with_lift(self):
        cop = lambda oat, lwt: hpm.speed_points(lwt, oat)[-1][0] / hpm.speed_points(lwt, oat)[-1][1]  # noqa: E731
        self.assertGreater(cop(7, 35), cop(7, 45))
        self.assertGreater(cop(7, 45), cop(7, 60))
        self.assertGreater(cop(12, 45), cop(2, 45))

    def test_part_load_between_speeds(self):
        pts = hpm.speed_points(45, 7)
        for (q1, p1), (q2, p2) in zip(pts, pts[1:]):
            mid = (q1 + q2) / 2
            self.assertAlmostEqual(hpm.curve_power(mid, 45, 7), (p1 + p2) / 2)   # linear in the load
            self.assertAlmostEqual(hpm.curve_power(q2, 45, 7), p2)
        cop = lambda q: q / hpm.curve_power(q, 45, 7)  # noqa: E731
        self.assertGreater(cop(20.0), cop(40.0))       # the data book's best COP is near half load

    def test_min_capacity_is_the_lowest_speed(self):
        h = hpm.HeatPump()
        h.oat, h.lwt = 7.0, 45.0
        self.assertAlmostEqual(h.min_capacity(), 9.9, places=3)  # coefficients printed to 6 significant figures
        self.assertAlmostEqual(h.full_capacity(), 40.0, places=3)  # coefficients printed to 6 significant figures

    def test_capacity_capped_in_mild_air(self):
        for oat in (5, 10, 20, 30):
            self.assertAlmostEqual(hpm.speed_points(45, oat)[-1][0], hpm.speed_points(45, 5)[-1][0])

    def test_envelope(self):
        self.assertEqual(hpm.max_supply(5), 75.0)
        self.assertEqual(hpm.max_supply(-18), 70.0)
        h = hpm.HeatPump()
        h.oat, h.sp_cmd = -15.0, 70.0
        self.assertAlmostEqual(h.target(), 65.0)        # the BMS's setpoint range stops at 65 C


class MapTest(unittest.TestCase):
    """The fallback model 'table': the earlier illustrative map."""
    def test_rating_points(self):
        self.assertAlmostEqual(hpm.interp2(hpm.MAP_CAP, 7, 35), 60.0)          # A7/W35, the rated point
        self.assertAlmostEqual(hpm.interp2(hpm.MAP_COP, 7, 35), 4.4)
        self.assertAlmostEqual(hpm.interp2(hpm.MAP_COP, 7, 40), 3.95)         # between W35 and W45
        self.assertAlmostEqual(hpm.interp2(hpm.MAP_COP, -30, 35), 2.2)       # clamped at the edge

    def test_cop_falls_with_lift(self):
        cop = lambda oat, lwt: hpm.interp2(hpm.MAP_COP, oat, lwt)  # noqa: E731
        self.assertGreater(cop(7, 35), cop(7, 45))
        self.assertGreater(cop(7, 45), cop(7, 60))
        self.assertGreater(cop(12, 45), cop(2, 45))

    def test_part_load(self):
        self.assertAlmostEqual(hpm.part_load_factor(1.0), 1.0)
        self.assertGreater(hpm.part_load_factor(0.5), hpm.part_load_factor(0.25))

    def test_envelope(self):
        self.assertEqual(hpm.max_supply(5, 'table'), 65.0)
        self.assertAlmostEqual(hpm.max_supply(-15, 'table'), 55.0)
        h = hpm.HeatPump('table')
        h.oat, h.sp_cmd = -15.0, 62.0
        self.assertAlmostEqual(h.target(), 55.0)

    def test_table_model_still_runs(self):
        p = fieldsim.Plant('table')
        p.weather = Weather(0.0)
        p.hp.sp_cmd = 45.0
        run(p, 3600)
        self.assertTrue(p.hp.on)
        self.assertAlmostEqual(p.hp.lwt, 45.0, delta=1.5)
        self.assertGreater(p.hp.cop, 1.5)


class UnitTest(unittest.TestCase):
    def test_follows_setpoint_under_load(self):
        p = plant(45.0, 0.0)
        run(p, 3600)
        self.assertTrue(p.hp.on)
        self.assertAlmostEqual(p.hp.lwt, 45.0, delta=1.5)
        self.assertLess(p.hp.ewt, p.hp.lwt)

    def test_cycles_at_low_load(self):
        # 24 C outside: the load is below the compressor's minimum, so it starts and stops, within its limits
        p = plant(35.0, 24.0)
        on_changes, was, longest_off = 0, p.hp.on, 0
        off_for = 0
        for _ in range(3 * 3600):
            p.step(1.0)
            if p.hp.on != was:
                on_changes += 1
                was = p.hp.on
            off_for = 0 if p.hp.on else off_for + 1
            longest_off = max(longest_off, off_for)
            self.assertLessEqual(p.hp.starts_last_hour(), hpm.HeatPump.MAX_STARTS_PER_H)
        self.assertGreater(on_changes, 4)
        self.assertGreaterEqual(longest_off, hpm.HeatPump.MIN_OFF_S)
        self.assertAlmostEqual(p.hp.loop_t, 35.0, delta=4.0)

    def test_defrost_in_cold_humid_air(self):
        p = plant(45.0, 2.0, rh=90.0)
        seen = False
        for _ in range(2 * 3600):
            p.step(1.0)
            if p.hp.mode == hpm.DEFROST:
                seen = True
                p.step(1.0)
                self.assertTrue(p.value('hp-1/defrost'))
                self.assertLess(p.hp.heat_kw, 0.0)                   # reverse cycle takes heat from the loop
                break
        self.assertTrue(seen)

    def test_no_defrost_in_warm_air(self):
        p = plant(40.0, 12.0, rh=90.0)
        run(p, 2 * 3600)
        self.assertEqual(p.hp.frost, 0.0)

    def test_trip_restarts_then_locks_out(self):
        p = plant(45.0, 5.0)
        run(p, 600)
        p.hp.inject = hpm.ALARM_FLOW
        p.step(1.0)
        self.assertEqual(p.hp.mode, hpm.TRIPPED)
        self.assertTrue(p.value('hp-1/fault'))
        self.assertEqual(p.value('hp-1/alarm-code'), hpm.ALARM_FLOW)
        run(p, 610)
        self.assertNotIn(p.hp.mode, (hpm.TRIPPED, hpm.LOCKOUT))     # restarted by itself after 10 minutes
        self.assertEqual(p.hp.alarm, 0)
        for _ in range(2):
            p.hp.inject = hpm.ALARM_HP
            run(p, 5)
        self.assertEqual(p.hp.mode, hpm.LOCKOUT)                     # third trip within the hour
        run(p, 1200)
        self.assertEqual(p.hp.mode, hpm.LOCKOUT)                     # stays locked out
        c = p.commands()['hp-1/run-command'][1]
        c(0)
        p.step(1.0)
        c(1)
        run(p, 400)
        self.assertNotIn(p.hp.mode, (hpm.TRIPPED, hpm.LOCKOUT))
        self.assertFalse(p.value('hp-1/fault'))

    def test_off(self):
        p = plant(45.0, 5.0)
        run(p, 300)
        p.hp.run_cmd = False
        p.step(1.0)
        self.assertEqual(p.hp.speed, 0.0)
        self.assertEqual(p.hp.mode, hpm.OFF)
        self.assertLess(p.hp.kw, 0.1)

    def test_counters(self):
        p = plant(45.0, 0.0)
        e, h, starts = p.hp.kwh, p.hp.run_h, p.hp.starts
        run(p, 1800)
        self.assertGreater(p.hp.kwh, e)
        self.assertGreater(p.hp.run_h, h)
        self.assertGreaterEqual(p.hp.starts, starts)
        self.assertEqual(p.value('hp-1/starts-last-hour'), p.hp.starts_last_hour())


class OverrideCostTest(unittest.TestCase):
    """The reset would give 42.5 C at 10 C outside (35 C at 20 C); an override holds 60 C. Measured over an hour."""

    def test_override_costs_energy_mild(self):
        reset, held = hour_average(42.5, 10.0), hour_average(60.0, 10.0)
        self.assertGreater(held[0], reset[0] * 1.3)                   # more electricity
        self.assertLess(held[2], reset[2])                            # lower seasonal-style COP
        self.assertGreater(held[1], reset[1])                         # hotter pipes lose more heat

    def test_override_costs_energy_warm(self):
        # cycling at minimum speed: still more electricity for the same building
        reset, held = hour_average(35.0, 20.0), hour_average(60.0, 20.0)
        self.assertGreater(held[0], reset[0] * 1.3)
        self.assertLess(held[2], reset[2])


class RequestsTest(unittest.TestCase):
    """AHU-1's reheat coil asks for hotter water (Guideline 36 requests) only when the water is too cool for the load."""

    def test_no_requests_when_water_is_hot_enough(self):
        p = plant(35.0, 20.0)
        run(p, 1800)
        self.assertEqual(p.value('reheat-1/hw-reset-requests'), 0)
        self.assertLess(p.value('reheat-1/valve'), 95.0)

    def test_requests_when_water_too_cool(self):
        p = plant(30.0, 0.0)               # 30 C water on a design day that needs about 50 C
        run(p, 1800)
        self.assertGreaterEqual(p.value('reheat-1/hw-reset-requests'), 2)
        self.assertEqual(p.value('reheat-1/valve'), 100.0)

    def test_plant_request_hysteresis(self):
        # Guideline 36 5.6.8.4: 1 plant request once the valve is over 95 %, held until it is under 10 %
        p = plant(30.0, 0.0)
        run(p, 600)
        self.assertEqual(p.value('reheat-1/hw-plant-requests'), 1)
        p.weather = Weather(20.0)
        p.hp.sp_cmd = 60.0                  # hot water on a mild day: the valve closes part way
        run(p, 1800)
        v = p.value('reheat-1/valve')
        self.assertEqual(p.value('reheat-1/hw-plant-requests'), 1 if v >= 10.0 else 0)

    def test_plant_off_makes_a_request(self):
        # with the heat pump off on a cold day the 800 l buffer cools, the valve opens fully and asks for the plant
        p = plant(45.0, 0.0)
        p.hp.run_cmd = False
        run(p, 3600)
        self.assertEqual(p.value('reheat-1/valve'), 100.0)
        self.assertEqual(p.value('reheat-1/hw-plant-requests'), 1)


class HotWaterPumpTest(unittest.TestCase):
    def test_flow_switch_closes_after_the_pump_starts(self):
        p = plant(45.0, 5.0)
        p.hwp_cmd = False
        run(p, 10)
        self.assertFalse(p.value('hw-pump-1/running'))
        self.assertFalse(p.value('hw-pump-1/flow-switch'))
        p.commands()['hw-pump-1/run-command'][1](1)
        run(p, 1)
        self.assertTrue(p.value('hw-pump-1/running'))
        self.assertFalse(p.value('hw-pump-1/flow-switch'), 'not yet: the flow takes a few seconds')
        run(p, 3)
        self.assertTrue(p.value('hw-pump-1/flow-switch'))

    def test_pump_on_by_default_so_an_older_gateway_still_heats(self):
        p = plant(45.0, 0.0)
        run(p, 600)
        self.assertTrue(p.value('hw-pump-1/flow-switch'))
        self.assertGreater(p.value('hp-1/heat-output'), 5.0)
        self.assertEqual(p.value('hp-1/alarm-code'), hpm.ALARM_NONE)

    def test_heat_pump_trips_on_its_flow_switch_without_flow(self):
        p = plant(45.0, 0.0)
        run(p, 600)
        p.hwp_cmd = False                                   # the pump stops under a running heat pump
        run(p, 9)
        self.assertEqual(p.value('hp-1/alarm-code'), hpm.ALARM_NONE, 'time for the gateway to stop it first')
        run(p, 1)
        self.assertEqual(p.value('hp-1/alarm-code'), hpm.ALARM_FLOW)
        self.assertTrue(p.value('hp-1/fault'))
        self.assertLess(p.value('hp-1/heat-output'), 0.5)

    def test_pump_fault_stops_flow(self):
        p = plant(45.0, 5.0)
        run(p, 10)
        p.hwp_fault = True
        run(p, 1)
        self.assertFalse(p.value('hw-pump-1/running'))
        self.assertFalse(p.value('hw-pump-1/flow-switch'))


class ModbusTest(unittest.TestCase):
    def test_commands_map(self):
        p = fieldsim.Plant()
        c = p.commands()
        c['hp-1/supply-temp-setpoint'][1](80.0)
        self.assertEqual(p.hp.sp_cmd, 65.0)                          # clamped to the unit's range
        c['hp-1/run-command'][1](0)
        self.assertFalse(p.hp.run_cmd)
        self.assertEqual(c['pump-1/speed-command'][0](), p.speed_cmd)

    def test_uint32_encoding(self):
        pt = {'type': 'real', 'encoding': 'uint32-abcd', 'scale': 0.01}
        self.assertEqual(fieldsim.encode(pt, 21650.25), [0x0021, 0x0921])   # 2165025 = 0x00210921
        self.assertEqual(fieldsim.encode({'type': 'real', 'encoding': 'int16', 'scale': 0.1}, -7.5), [0xFFB5])


if __name__ == '__main__':
    unittest.main()
