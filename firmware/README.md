# Firmware PlatformIO Project

This directory contains the ESP32-S3 firmware for the audio capture node.

## Environments

- `esp32-s3-devkitc1-n16r8`: main target, 16 MB flash + PSRAM
- `esp32-s3-devkitc1-n16-nopsram`: diagnostic target without PSRAM

The repository no longer depends on the local `.vendor/` directory. PlatformIO will fetch required packages normally.

## Build

```powershell
cd firmware
pio run
```

## Upload

```powershell
pio run -t upload
```

The custom upload step uses `upload_firmware.py` to:

- auto-detect a serial upload port
- erase flash
- write bootloader, partitions, `boot_app0.bin`, and firmware image

## Serial Monitor

```powershell
pio device monitor -b 115200
```

## Source Layout

- `src/main.cpp`: ESP32-S3 firmware entry
- `include/embedded_flash_fs.h`: embedded flash metadata helpers
- `boards/`: local board definitions tracked with the repository
- `upload_firmware.py`: upload helper script

The Flask control server remains in the repo root under `server/`.
