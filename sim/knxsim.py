"""KNX devices of the plant-room office for the field simulator, on KNXnet/IP routing (xknx, multicast 224.0.23.12).

Each device behaves like its KNX counterpart, by group address from the point file:
  - light actuator: a GroupValueWrite to the light's write address switches it and sends the new state to its status
    address (as actuators do with "status object" enabled);
  - blind actuator: moves 10 %/s toward the position written to its write address, sending the position each second
    while it moves;
  - room temperature sensor (DPT 9.001): sends every 60 s, and at once when the value changed by 0.2 K;
  - presence detector (DPT 1.018): sends on every change.
Every status address answers GroupValueRead with a GroupValueResponse. The model is in fieldsim's Plant (office_*).
"""
import asyncio
import logging

log = logging.getLogger('fieldsim')


async def run(plant, points, local_ip, individual_address='1.1.10'):
    from xknx import XKNX
    from xknx.dpt import DPTBinary, DPTScaling, DPTTemperature
    from xknx.io import ConnectionConfig, ConnectionType
    from xknx.telegram import GroupAddress, Telegram, TelegramDirection
    from xknx.telegram.apci import GroupValueRead, GroupValueResponse, GroupValueWrite

    kp = [p for p in points if p['protocol'] == 'knx']
    if not kp:
        return None
    by_role = {p['point']: p for p in kp}

    def status_ga(name):
        return GroupAddress(by_role[name]['locator'].split(',')[0])

    def write_ga(name):
        return GroupAddress(by_role[name]['locator'].split(',')[1])

    def payload(name):
        if name == 'light':
            return DPTBinary(1 if plant.office_light else 0)
        if name == 'presence':
            return DPTBinary(1 if plant.office_presence else 0)
        if name == 'blind-position':
            return DPTScaling.to_knx(round(plant.office_blind))
        return DPTTemperature.to_knx(round(plant.office_temp, 2))

    status = {status_ga(n): n for n in by_role}
    writes = {write_ga(n): n for n in by_role if by_role[n]['writable']}
    xknx = None

    def send(name, response=False):
        apci = GroupValueResponse if response else GroupValueWrite
        xknx.telegrams.put_nowait(Telegram(destination_address=status_ga(name), payload=apci(payload(name))))

    def received(t):
        if t.direction != TelegramDirection.INCOMING:
            return
        if isinstance(t.payload, GroupValueRead) and t.destination_address in status:
            send(status[t.destination_address], response=True)
        elif isinstance(t.payload, GroupValueWrite) and t.destination_address in writes:
            name = writes[t.destination_address]
            if name == 'light':
                plant.office_light = bool(t.payload.value.value)
                log.info('knx: light %s (from %s)', 'on' if plant.office_light else 'off', t.source_address)
                send('light')
            elif name == 'blind-position':
                plant.office_blind_target = DPTScaling.from_knx(t.payload.value)
                log.info('knx: blind to %d %% (from %s)', plant.office_blind_target, t.source_address)

    xknx = XKNX(connection_config=ConnectionConfig(connection_type=ConnectionType.ROUTING, local_ip=local_ip,
                                                    individual_address=individual_address),
                telegram_received_cb=received)
    await xknx.start()
    log.info('knx: routing on 224.0.23.12:3671 via %s as %s: %s', local_ip, individual_address,
             ', '.join(f'{n} {by_role[n]["locator"]}' for n in by_role))

    async def loop():
        last_temp, last_presence, last_blind, t_sent = None, None, None, 0.0
        while True:
            await asyncio.sleep(1.0)
            now = asyncio.get_running_loop().time()
            if 'room-temp' in by_role and (last_temp is None or abs(plant.office_temp - last_temp) >= 0.2
                                           or now - t_sent >= 60):
                send('room-temp')
                last_temp, t_sent = plant.office_temp, now
            if 'presence' in by_role and plant.office_presence != last_presence:
                send('presence')
                last_presence = plant.office_presence
            if 'blind-position' in by_role and round(plant.office_blind) != last_blind:
                send('blind-position')
                last_blind = round(plant.office_blind)

    return xknx, asyncio.get_running_loop().create_task(loop())
