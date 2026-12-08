# HomeKit / ESP32 Heat Pump Controller

HomeKit bridge for Mitsubishi mini-splits. ESP32 + [HomeSpan](https://github.com/HomeSpan/HomeSpan) talking to the
indoor unit over CN105 with [SwiCago/HeatPump](https://github.com/SwiCago/HeatPump) (`Serial2`).

Build: `pio run` (env `esp32doit-devkit-v1`, platform pinned to espressif32 6.12.0, HomeSpan ~1.9.1).

## HomeKit model

| Service | Notes |
|---|---|
| Thermostat | Off / Heat / Cool / Auto; setpoint 16-31 °C; Auto heating/cooling thresholds map to the unit's single setpoint (midpoint) |
| Fan | Active + RotationSpeed 0-5 (0 = QUIET, 1 = AUTO, 2-5 = speed 1-4) |
| Slat | swing / tilt |
| Switch "Dehumidify" | DRY mode (optional, see below) |

| Unit state | Thermostat | Fan Active | Dehumidify |
|---|---|---|---|
| Heat / Cool / Auto | Heat / Cool / Auto | 1 | 0 |
| **Fan-only (FAN)** | Off | 1 | 0 |
| Dry | Off | 0 | 1 |
| Off | Off | 0 | 0 |

Writes: thermostat Off = unit off (cancels fan-only/dry); Fan Active=1 with thermostat Off = fan-only; Fan Active=0 = unit off.

## Per-device setup (serial monitor, 115200 baud)

| Command | Effect |
|---|---|
| `N <name>` | accessory name (restarts) |
| `n <serial>` | serial number, default `HP-<MAC>` (restarts) |
| `D <0\|1>` | hide/show the Dehumidify switch (restarts) |
| `c` | show config |
| `S <8 digits>` | HomeSpan built-in: set a unique pairing code (default is HomeSpan's `466-37-726`) |
| `W` / `?` | HomeSpan built-ins: WiFi setup / full command list |

Note: `build_type`/partition changes need one USB flash; after that, stored WiFi/pairing data is kept.

## OTA updates

Firmware 0.11+ has HomeSpan OTA enabled (password protected, with safe-load rollback).

1. Flash once over USB to get OTA in the board.
2. In the serial monitor run `O` and set an OTA password (stored in NVS, per board).
3. Upload wirelessly (board and computer on the same network):

```bash
HP_OTA_PASSWORD=<password> pio run -e ota -t upload --upload-port <hostname-or-ip>
```

The default hostname is `HomeSpan-<12 hex>.local` (printed at boot). Changing the partition table still needs a USB flash.
