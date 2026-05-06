from __future__ import annotations

import json
from urllib import error as urlerror
from urllib import parse as urlparse
from urllib import request as urlrequest

from .storage import StateStore


def device_base_url(device: dict) -> str:
    local_ip = str(device.get("local_ip", "")).strip()
    port = int(device.get("http_port", 80) or 80)
    if not local_ip:
        raise ValueError("device local_ip missing")
    return f"http://{local_ip}:{port}"


def proxy_device_request(store: StateStore, device_id: str, path: str, method: str = "GET", body: bytes | None = None) -> tuple[int, bytes, dict[str, str]]:
    with store.lock:
        device = store.state["devices"].get(device_id)
        if not device:
            return 404, b'{"error":"device not found"}', {"Content-Type": "application/json"}
        try:
            base_url = device_base_url(device)
        except ValueError as exc:
            return 400, json.dumps({"error": str(exc)}).encode("utf-8"), {"Content-Type": "application/json"}

    target_url = f"{base_url}{path}"
    req = urlrequest.Request(target_url, method=method, data=body)
    try:
        with urlrequest.urlopen(req, timeout=15) as resp:
            payload = resp.read()
            headers = {
                "Content-Type": resp.headers.get("Content-Type", "application/octet-stream"),
                "Content-Disposition": resp.headers.get("Content-Disposition", ""),
                "Content-Length": resp.headers.get("Content-Length", ""),
            }
            return resp.status, payload, headers
    except urlerror.HTTPError as exc:
        payload = exc.read()
        return exc.code, payload, {"Content-Type": exc.headers.get("Content-Type", "application/json")}
    except Exception as exc:
        return 502, json.dumps({"error": str(exc), "target_url": target_url}).encode("utf-8"), {"Content-Type": "application/json"}


def refresh_device_cached_status(store: StateStore, device_id: str) -> None:
    status, payload, _ = proxy_device_request(store, device_id, "/api/status")
    if status != 200:
        return
    try:
        data = json.loads(payload.decode("utf-8"))
    except Exception:
        return
    with store.lock:
        device = store.ensure_device(device_id)
        for key in ["state", "current_file", "current_task_id", "last_error", "local_ip", "jedec_id"]:
            if key in data:
                device[key] = data[key]
        for key in ["http_port", "boot_count", "progress", "progress_total", "free_bytes", "reclaimable_bytes", "reusable_bytes", "used_bytes", "file_count", "fs_revision"]:
            if key in data:
                try:
                    device[key] = int(data[key])
                except Exception:
                    pass
        device["last_seen"] = store.utc_now()
        store.save()


def quote_name(name: str) -> str:
    return urlparse.quote(name)
