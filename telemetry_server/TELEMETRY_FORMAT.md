# Telemetry Data Format

> **Implementation status:** This document specifies the intended interface. The current firmware does not emit the structured `$T` samples below, and `TelemetryServer.java` does not yet read serial data or expose the documented API endpoints.

Proposed data path:

```
STM32 --(serial, NMEA-style lines)--> TelemetryServer (Java) --(HTTP, JSON)--> browser
```

## Serial format (STM32 -> server)

USART1, 115200 baud, 8N1. One line per sample:

```
$T,<t_ms>,<adc>,<duty_permille>,<ax>,<ay>,<az>,<gx>,<gy>,<gz>,<imu_err>*<CS>\r\n
```

| Field | Type | Description |
|---|---|---|
| `t_ms` | uint32 | `HAL_GetTick()`, ms since boot |
| `adc` | uint16 | Raw ADC reading, 0-4095 |
| `duty_permille` | uint32 | PWM duty cycle, 0-1000 |
| `ax`,`ay`,`az` | int16 | Raw accelerometer counts |
| `gx`,`gy`,`gz` | int16 | Raw gyroscope counts |
| `imu_err` | uint32 | Cumulative IMU read errors |
| `CS` | 2 hex digits | XOR of all bytes between `$` and `*` (exclusive) |

- Lines that don't start with `$` are ignored (boot messages, debug prints).
- Lines with a bad checksum are dropped.
- Other message types get their own tag (e.g. `$E` errors, `$B` boot info).

## HTTP format (server -> browser)

The server converts raw values to physical units. Each field name includes its unit.

### `GET /api/latest`

Returns the most recent sample:

```json
{
  "t_ms": 123456,
  "adc": 2048,
  "pwm_duty": 0.125,
  "accel_g": { "x": 0.01, "y": -0.02, "z": 1.00 },
  "gyro_dps": { "x": 0.5, "y": -0.1, "z": 0.0 },
  "imu_errors": 0
}
```

| Field | Unit | Conversion from serial |
|---|---|---|
| `t_ms` | ms | as-is |
| `adc` | counts | as-is |
| `pwm_duty` | fraction 0-1 | `duty_permille / 1000` |
| `accel_g` | g | raw / accel sensitivity (LSB/g, depends on configured full-scale range) |
| `gyro_dps` | deg/s | raw / gyro sensitivity (LSB/(deg/s), depends on configured full-scale range) |
| `imu_errors` | count | as-is |

ICM-42670-P at default full-scale (see `include/imu.h`): accel ±16 g = 2048 LSB/g, gyro ±2000 dps = 16.4 LSB/(deg/s).

The field mapping and scale factors are defined in `telemetry_format.json`; the server builds its JSON from that file.

### `GET /api/stream`

Server-Sent Events (`Content-Type: text/event-stream`). Each sample is one event with the same JSON as `/api/latest`:

```
data: {"t_ms":123456,"adc":2048,...}

```

Browser usage: `new EventSource("/api/stream")`.
