# Pressure-Controlled Electric Skateboard

An academic prototype for a hands-free electric-skateboard controller. The project combines STM32 firmware, an inertial sensor, pressure-based throttle input, a custom controller PCB, and an early telemetry-server component.

> **Prototype notice:** This project is not a certified transportation device. The hardware and firmware are experimental and have not been independently safety-validated. Do not ride the board based on this repository; powered hardware requires qualified review and controlled testing.

## System overview

- **Controller firmware:** C firmware for an STM32F103C8T6. It reads a force-sensitive resistor (FSR) through the ADC and an ICM-42670-P accelerometer/gyroscope over SPI, then generates a PWM control signal for an ESC.
- **Throttle processing:** Startup calibration, filtering, deadband, throttle shaping, pitch trim, and an asymmetric output ramp. An acceleration-based ramp hold is available as an optional build setting.
- **Controller hardware:** KiCad schematic and PCB files are in `skateboard_main_controller_kicad/`.
- **Telemetry:** A Java server project and a proposed serial/HTTP data format are in `telemetry_server/`. The server is currently a placeholder; it does not yet ingest firmware telemetry.
- **Simulation:** `diagram.json` and `wokwi.toml` configure the Wokwi project.

## Repository map

```text
include/                            Firmware interfaces and STM32 configuration
src/                                Controller, sensor, throttle, and peripheral code
startup/                            STM32 startup code and linker script
third_party/                        HAL, CMSIS, and printf Git submodules
skateboard_main_controller_kicad/   Controller schematic and PCB
telemetry_server/                   Java server and telemetry format documentation
Interrupt_Architecture_Report.docx  Interrupt architecture report
diagram.json, wokwi.toml            Wokwi simulation configuration
```

## Build the firmware

The firmware build uses GNU Make, Git, and the Arm GNU Toolchain (`arm-none-eabi-gcc`). The Makefile uses Unix shell commands; use Linux or WSL for the documented build and serial-port targets.

```sh
git clone --recurse-submodules https://github.com/iniguezla04-ui/Pressure-Controlled-Electric-Skateboard.git
cd Pressure-Controlled-Electric-Skateboard
make
```

If you already cloned without submodules, initialize them with:

```sh
git submodule update --init --recursive
```

The build produces `build/bin/controller.elf` and `build/bin/controller.hex`. The Makefile also provides optional `flash`, `monitor`, `simulate`, and `debug` targets; consult the target definitions and their tool requirements before use. For example, on a Linux/WSL serial device:

```sh
make flash SERIAL_PORT=/dev/ttyUSB0
make monitor SERIAL_PORT=/dev/ttyUSB0
```

## Telemetry server status

The telemetry component requires Java 21 and Maven. From the repository root:

```sh
cd telemetry_server
mvn compile exec:java
```

The current server starts on `http://localhost:8080` and serves a placeholder response. The serial format and HTTP endpoints described in [`telemetry_server/TELEMETRY_FORMAT.md`](telemetry_server/TELEMETRY_FORMAT.md) are a design specification, not an implemented end-to-end data path yet. See [`telemetry_server/README.md`](telemetry_server/README.md) for details.

## Hardware files

Open the `.kicad_pro` file in `skateboard_main_controller_kicad/` with KiCad to inspect the controller design. The directory also contains KiCad history and backup archives; these are retained as project records.
