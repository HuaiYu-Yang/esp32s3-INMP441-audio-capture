from __future__ import annotations

import json
import threading
from datetime import datetime
from pathlib import Path
from typing import Any


class StateStore:
    def __init__(self, base_dir: Path) -> None:
        self.base_dir = base_dir
        self.data_dir = base_dir / "data"
        self.assets_dir = base_dir / "assets"
        self.device_downloads_dir = base_dir / "device_downloads"
        self.recordings_dir = base_dir / "recordings"
        self.state_file = self.data_dir / "state.json"
        self.lock = threading.RLock()

        self.data_dir.mkdir(parents=True, exist_ok=True)
        self.assets_dir.mkdir(parents=True, exist_ok=True)
        self.device_downloads_dir.mkdir(parents=True, exist_ok=True)
        self.recordings_dir.mkdir(parents=True, exist_ok=True)

        self.state = self._load_state()

    def ensure_runtime_dirs(self) -> None:
        self.data_dir.mkdir(parents=True, exist_ok=True)
        self.assets_dir.mkdir(parents=True, exist_ok=True)
        self.device_downloads_dir.mkdir(parents=True, exist_ok=True)
        self.recordings_dir.mkdir(parents=True, exist_ok=True)

    def reset_runtime_state(self) -> None:
        self.ensure_runtime_dirs()
        self.state = self.default_state()
        self.save()

    def utc_now(self) -> str:
        return datetime.utcnow().isoformat(timespec="seconds") + "Z"

    def default_state(self) -> dict[str, Any]:
        return {
            "next_task_id": 1,
            "next_operation_id": 1,
            "next_notification_id": 1,
            "devices": {},
            "tasks": [],
            "operations": [],
            "notifications": [],
        }

    def _load_state(self) -> dict[str, Any]:
        if not self.state_file.exists():
            return self.default_state()
        try:
            raw = json.loads(self.state_file.read_text(encoding="utf-8"))
        except Exception:
            return self.default_state()
        return self._normalize_state(raw)

    def _normalize_state(self, raw: dict[str, Any]) -> dict[str, Any]:
        state = self.default_state()
        if not isinstance(raw, dict):
            return state

        for key in ["next_task_id", "next_operation_id", "next_notification_id"]:
            value = raw.get(key)
            if isinstance(value, int) and value > 0:
                state[key] = value

        devices = raw.get("devices")
        if isinstance(devices, dict):
            state["devices"] = devices

        tasks = raw.get("tasks")
        if isinstance(tasks, list):
            state["tasks"] = tasks

        operations = raw.get("operations")
        if isinstance(operations, list):
            state["operations"] = operations

        notifications = raw.get("notifications")
        if isinstance(notifications, list):
            state["notifications"] = notifications

        for task in state["tasks"]:
            if not isinstance(task, dict):
                continue
            task_type = str(task.get("type", "") or "")
            task_status = str(task.get("status", "") or "")
            if task_type == "record_upload" and task_status in {"pending", "dispatched"}:
                task["status"] = "cancelled"
                task["result"] = "stale record task cleared on server startup"
                task["updated_at"] = self.utc_now()

        if state["tasks"]:
            state["next_task_id"] = max(state["next_task_id"], max(int(task.get("id", 0) or 0) for task in state["tasks"]) + 1)
        if state["operations"]:
            state["next_operation_id"] = max(
                state["next_operation_id"], max(int(op.get("id", 0) or 0) for op in state["operations"]) + 1
            )
        if state["notifications"]:
            state["next_notification_id"] = max(
                state["next_notification_id"], max(int(item.get("id", 0) or 0) for item in state["notifications"]) + 1
            )

        return state

    def save(self) -> None:
        temp = self.state_file.with_suffix(".tmp")
        temp.write_text(json.dumps(self.state, ensure_ascii=False, indent=2), encoding="utf-8")
        temp.replace(self.state_file)

    def ensure_device(self, device_id: str) -> dict[str, Any]:
        device = self.state["devices"].setdefault(
            device_id,
            {
                "device_id": device_id,
                "state": "UNKNOWN",
                "progress": 0,
                "progress_total": 0,
                "current_file": "",
                "current_task_id": "",
                "last_error": "",
                "local_ip": "",
                "http_port": 80,
                "last_seen": None,
                "boot_count": 0,
                "free_bytes": 0,
                "reclaimable_bytes": 0,
                "reusable_bytes": 0,
                "used_bytes": 0,
                "file_count": 0,
                "fs_revision": 0,
                "jedec_id": "",
            },
        )
        return device

    def pending_tasks_for(self, device_id: str) -> list[dict[str, Any]]:
        return [task for task in self.state["tasks"] if task["device_id"] == device_id and task["status"] == "pending"]

    def active_operation_for(self, device_id: str) -> dict[str, Any] | None:
        for op in reversed(self.state["operations"]):
            if op["device_id"] == device_id and op["status"] in {"queued", "running"}:
                return op
        return None

    def add_notification(self, level: str, title: str, message: str, device_id: str = "") -> dict[str, Any]:
        notification = {
            "id": self.state["next_notification_id"],
            "level": level,
            "title": title,
            "message": message,
            "device_id": device_id,
            "created_at": self.utc_now(),
            "read": False,
        }
        self.state["next_notification_id"] += 1
        self.state["notifications"].append(notification)
        self.state["notifications"] = self.state["notifications"][-100:]
        self.save()
        return notification

    def mark_all_notifications_read(self) -> int:
        changed = 0
        for item in self.state["notifications"]:
            if not item.get("read", False):
                item["read"] = True
                changed += 1
        if changed:
            self.save()
        return changed

    def clear_notifications(self) -> int:
        count = len(self.state["notifications"])
        if count:
            self.state["notifications"] = []
            self.save()
        return count

    def clear_finished_history(self) -> dict[str, int]:
        task_before = len(self.state["tasks"])
        op_before = len(self.state["operations"])
        self.state["tasks"] = [item for item in self.state["tasks"] if str(item.get("status", "")) not in {"done", "error", "cancelled"}]
        self.state["operations"] = [item for item in self.state["operations"] if str(item.get("status", "")) in {"queued", "running"}]
        cleared_tasks = task_before - len(self.state["tasks"])
        cleared_operations = op_before - len(self.state["operations"])
        if cleared_tasks or cleared_operations:
            self.save()
        return {"tasks": cleared_tasks, "operations": cleared_operations}

    def create_operation(self, *, device_id: str, op_type: str, title: str, meta: dict[str, Any] | None = None) -> dict[str, Any]:
        if self.active_operation_for(device_id):
            raise ValueError(f"{device_id} 当前已有后台操作")
        op = {
            "id": self.state["next_operation_id"],
            "device_id": device_id,
            "type": op_type,
            "title": title,
            "status": "queued",
            "progress": 0,
            "message": "排队中",
            "error": "",
            "created_at": self.utc_now(),
            "updated_at": self.utc_now(),
            "meta": meta or {},
        }
        self.state["next_operation_id"] += 1
        self.state["operations"].append(op)
        self.save()
        return op

    def update_operation(self, operation_id: int, **fields: Any) -> dict[str, Any]:
        op = next(item for item in self.state["operations"] if item["id"] == operation_id)
        op.update(fields)
        op["updated_at"] = self.utc_now()
        self.save()
        return op

    def queue_download_task(self, device_id: str, asset_name: str) -> dict[str, Any]:
        if self.active_operation_for(device_id):
            raise ValueError(f"{device_id} 当前处于后台操作中")
        task = {
            "id": self.state["next_task_id"],
            "device_id": device_id,
            "type": "download_asset",
            "asset_name": asset_name,
            "status": "pending",
            "created_at": self.utc_now(),
            "updated_at": self.utc_now(),
            "result": "",
            "device_file_name": "",
            "bytes_written": 0,
        }
        self.state["next_task_id"] += 1
        self.state["tasks"].append(task)
        self.save()
        return task

    def queue_record_upload_task(self, device_id: str, duration_ms: int = 10000) -> dict[str, Any]:
        if self.active_operation_for(device_id):
            raise ValueError(f"{device_id} 当前处于后台操作中")
        for task in reversed(self.state["tasks"]):
            if task.get("device_id") != device_id:
                continue
            if task.get("type") != "record_upload":
                continue
            if task.get("status") in {"pending", "dispatched"}:
                raise ValueError(f"{device_id} 当前已有待执行录音任务")
        task = {
            "id": self.state["next_task_id"],
            "device_id": device_id,
            "type": "record_upload",
            "asset_name": "",
            "duration_ms": int(duration_ms),
            "status": "pending",
            "created_at": self.utc_now(),
            "updated_at": self.utc_now(),
            "result": "",
            "device_file_name": "",
            "server_file_name": "",
            "bytes_written": 0,
        }
        self.state["next_task_id"] += 1
        self.state["tasks"].append(task)
        self.save()
        return task

    def overview(self) -> dict[str, Any]:
        with self.lock:
            devices: list[dict[str, Any]] = []
            for device_id, device in self.state["devices"].items():
                item = dict(device)
                item["queued_task_count"] = len(self.pending_tasks_for(device_id))
                item["active_operation"] = self.active_operation_for(device_id)
                devices.append(item)
            devices.sort(key=lambda item: (item.get("last_seen") or "", item["device_id"]), reverse=True)

            assets: list[dict[str, Any]] = []
            for path in sorted(self.assets_dir.iterdir(), key=lambda p: p.stat().st_mtime, reverse=True):
                if path.is_file():
                    assets.append(
                        {
                            "name": path.name,
                            "size_bytes": path.stat().st_size,
                            "updated_at": datetime.fromtimestamp(path.stat().st_mtime).isoformat(timespec="seconds"),
                            "updated_at_text": datetime.fromtimestamp(path.stat().st_mtime).strftime("%Y-%m-%d %H:%M:%S"),
                            "url": f"/api/assets/{path.name}",
                        }
                    )
            recordings: list[dict[str, Any]] = []
            for path in sorted(self.recordings_dir.iterdir(), key=lambda p: p.stat().st_mtime, reverse=True):
                if path.is_file():
                    recordings.append(
                        {
                            "name": path.name,
                            "size_bytes": path.stat().st_size,
                            "updated_at": datetime.fromtimestamp(path.stat().st_mtime).isoformat(timespec="seconds"),
                            "updated_at_text": datetime.fromtimestamp(path.stat().st_mtime).strftime("%Y-%m-%d %H:%M:%S"),
                            "url": f"/api/recordings/{path.name}",
                        }
                    )
            operations = sorted(self.state["operations"], key=lambda item: item["id"], reverse=True)[:50]
            notifications = sorted(self.state["notifications"], key=lambda item: item["id"], reverse=True)[:50]
            tasks = sorted(self.state["tasks"], key=lambda item: item["id"], reverse=True)[:50]
            return {
                "devices": devices,
                "assets": assets,
                "recordings": recordings,
                "operations": operations,
                "notifications": notifications,
                "tasks": tasks,
            }
