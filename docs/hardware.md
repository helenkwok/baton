# Hardware and serial setup

Bench setup used to build and test the ports on real hardware.

| Device | Role |
| --- | --- |
| Raspberry Pi 4 Model B | QNX 8.0 target (QNX Everywhere Quick Start Target Image) |
| Raspberry Pi 3B | Field-device simulator on Raspberry Pi OS Lite (64-bit): Modbus RTU/TCP server, BACnet/IP devices |
| Linux x86_64 host | Build host: QNX SDP 8.0 (`qcc`, gcc 12.2.0) in an Ubuntu 22.04 container |

## QNX Raspberry Pi 4: `/dev/ser1`

- One UART, `/dev/ser1`, on GPIO 14 (TX, header pin 8) / GPIO 15 (RX, pin 10); GND on pin 6.
- Driver: `devc-serminiuart -e -b115200 -c500000000 -e -F -u1 0xfe215000,125`. This is the BCM2711 **mini UART**: it has no parity hardware. Use **8N1** (or 8N2) for Modbus RTU.
- The image runs a `login` prompt on `/dev/ser1`. It is the System Launch and Monitor (SLM) component `console` in `/proc/boot/slm.cfg` (`/system/libexec/qnx/tty-login.sh`, a `login` loop). Killing `login` does not help; it is restarted.
- Free the port before RTU tests (lasts until reboot):

  ```sh
  sudo /proc/boot/slmctl -n /dev/slm-init "stop console"
  sudo pidin ar | grep -E "login|tty-login"     # expect no output
  ```

  `slm` runs with `-n /dev/slm-init`, so `slmctl` needs `-n /dev/slm-init`, and each command must be one quoted argument. Undo with `"start console"`.
- `modbus-serial-probe /dev/ser1`: RS-485 mode (`TIOCSRS485`) not supported; RTS control fails (EIO). Use an RS-485 transceiver with automatic direction control.
- QNX SDP 8.0 Known Issue 2967436: software flow control (XON/XOFF) causes serial errors on AArch64. Keep it off.

## Raspberry Pi 3B: `/dev/ttyAMA0`

- `config.txt`: `enable_uart=1`, `dtoverlay=disable-bt` (full PL011 UART on GPIO 14/15 as `/dev/ttyAMA0`, Bluetooth off).
- `cmdline.txt`: remove `console=serial0,115200`; disable `serial-getty@ttyAMA0`.

## Wiring (3.3 V to 3.3 V, no adapter)

Power both boards off first and connect GND first. Do not connect any power pins.

```
Pi 3B pin 6  (GND)        -- Pi 4 pin 6  (GND)
Pi 3B pin 8  (TX, GPIO14) -> Pi 4 pin 10 (RX, GPIO15)
Pi 3B pin 10 (RX, GPIO15) <- Pi 4 pin 8  (TX, GPIO14)
```

5 V boards (for example an Arduino Uno or Mega) need a voltage divider on their TX line before it reaches a Pi GPIO.
