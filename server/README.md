# Flask Control Server

## Run

```powershell
cd server
python -m venv .venv
.venv\Scripts\activate
pip install -r requirements.txt
python app.py
```

Open `http://127.0.0.1:5000`.

## Notes

- Runtime directories such as `recordings/`, `device_downloads/`, `dataset/`, and `denoised/` are kept out of Git.
- `data/state.json` is runtime state and is also ignored.
- The server recreates required runtime directories on startup.

## First-pass protocol

- Browser uploads `.wav` or `.raw` to Flask `assets/`
- ESP32 heartbeats to `/api/device/heartbeat`
- ESP32 polls `/api/device/<device_id>/next-task`
- Flask queues `download_asset` tasks
- ESP32 downloads asset from Flask and writes to W25Q64
- Flask proxies `/api/files` and download/delete requests to the device local HTTP server

## Current constraints

- Local HTTP only, no TLS yet
- Device-side delete marks metadata as deleted and leaves data reclaimable for future compaction
- Single active write task per device

## Embedded Flash FS Template

Reusable template header:

- `embedded_flash_fs.h`

Current semantics:

- Append-only data region
- Metadata region stores file states: `WRITING`, `ACTIVE`, `DELETED`
- Delete does not erase data immediately; space becomes reclaimable
- Future projects can reuse the same metadata/state model with different flash drivers
