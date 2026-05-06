# ESP32-S3 W25Q64 Audio Capture System

This repository contains a distributed audio capture project built around an `ESP32-S3` node, an `INMP441` I2S microphone, and a `W25Q64` external SPI flash.

The project is split into two parts:

- `firmware/`: PlatformIO firmware for the ESP32-S3 capture node
- `server/`: Flask-based control center and upload receiver

## Repository Layout

```text
w25q64_arduino/
├─ firmware/        ESP32-S3 firmware project
├─ server/          Flask control server
├─ tools/           Helper scripts for waveform comparison
└─ README.md
```

## What Is Tracked

The repository is intended for source upload and collaboration, so it keeps:

- firmware source code
- server source code
- board definitions
- templates and helper scripts
- project documentation

The repository does **not** keep local build caches, vendored PlatformIO packages, runtime recordings, or generated experiment outputs.

## What Is Not Tracked

The following local-only content is ignored by `.gitignore`:

- `.vendor/`
- `.pio/`
- `firmware/.pio_packages/`
- Python caches and virtual environments
- server runtime data such as recordings, downloads, and state files
- local waveform test outputs and zip archives

## Firmware Quick Start

See [firmware/README.md](firmware/README.md).

## Server Quick Start

See [server/README.md](server/README.md).
