# Telemetry Server

This directory contains an early Java server component and the proposed telemetry message format for the skateboard controller.

## Current implementation status

`TelemetryServer.java` currently starts an HTTP server on port `8080` and serves a placeholder response at `/`. It does not yet read the STM32 serial port, parse telemetry frames, or provide the `/api/latest` and `/api/stream` endpoints described in [`TELEMETRY_FORMAT.md`](TELEMETRY_FORMAT.md).

Treat [`TELEMETRY_FORMAT.md`](TELEMETRY_FORMAT.md) and [`telemetry_format.json`](telemetry_format.json) as interface specifications until the firmware and server implementations are connected.

## Requirements

- Java 21 or later
- Apache Maven

## Run

From this directory:

```sh
mvn compile exec:java
```

The placeholder server listens at [http://localhost:8080](http://localhost:8080). To package the application:

```sh
mvn package
java -jar target/telemetry-server-0.1.0.jar
```
