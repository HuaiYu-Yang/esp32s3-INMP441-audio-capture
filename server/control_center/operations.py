from __future__ import annotations

import json
import threading
from pathlib import Path

from .device_api import proxy_device_request, refresh_device_cached_status, quote_name
from .storage import StateStore


class OperationService:
    def __init__(self, store: StateStore) -> None:
        self.store = store

    def start(self, *, device_id: str, op_type: str, title: str, runner, meta: dict | None = None) -> dict:
        with self.store.lock:
            self.store.ensure_device(device_id)
            op = self.store.create_operation(device_id=device_id, op_type=op_type, title=title, meta=meta)
        thread = threading.Thread(target=self._run_wrapper, args=(op["id"], runner), daemon=True)
        thread.start()
        return op

    def _run_wrapper(self, operation_id: int, runner) -> None:
        with self.store.lock:
            op = next(item for item in self.store.state["operations"] if item["id"] == operation_id)
            self.store.update_operation(operation_id, status="running", progress=1, message="开始执行")
        try:
            runner(operation_id)
        except Exception as exc:
            with self.store.lock:
                op = next(item for item in self.store.state["operations"] if item["id"] == operation_id)
                self.store.update_operation(operation_id, status="error", progress=100, message="执行失败", error=str(exc))
                self.store.add_notification("error", f"{op['device_id']} {op['title']}失败", str(exc), op["device_id"])

    def _update(self, operation_id: int, progress: int, message: str) -> dict:
        with self.store.lock:
            return self.store.update_operation(operation_id, progress=progress, message=message)

    def _finish(self, operation_id: int, success: bool, message: str, detail: str) -> None:
        with self.store.lock:
            op = next(item for item in self.store.state["operations"] if item["id"] == operation_id)
            status = "done" if success else "error"
            self.store.update_operation(operation_id, status=status, progress=100, message=message, error="" if success else detail)
            level = "success" if success else "error"
            self.store.add_notification(level, f"{op['device_id']} {op['title']}{'完成' if success else '失败'}", detail, op["device_id"])

    def run_empty_trash(self, operation_id: int) -> None:
        with self.store.lock:
            op = next(item for item in self.store.state["operations"] if item["id"] == operation_id)
            device_id = op["device_id"]
            device = self.store.state["devices"][device_id]
            before = f"回收前: 占用 {device.get('used_bytes', 0)}B, 可回收 {device.get('reclaimable_bytes', 0)}B, 可复用 {device.get('reusable_bytes', 0)}B"

        self._update(operation_id, 10, "正在发送空间回收指令")
        status, payload, _ = proxy_device_request(self.store, device_id, "/api/fs/empty-trash", method="POST", body=b"{}")
        if status != 200:
            self._finish(operation_id, False, "空间回收失败", f"设备返回 {status}: {payload.decode('utf-8', errors='ignore')}")
            return
        self._update(operation_id, 70, "正在刷新设备状态")
        refresh_device_cached_status(self.store, device_id)
        with self.store.lock:
            device = self.store.state["devices"][device_id]
            after = f"回收后: 占用 {device.get('used_bytes', 0)}B, 可回收 {device.get('reclaimable_bytes', 0)}B, 可复用 {device.get('reusable_bytes', 0)}B"
            reclaimed = device.get("reusable_bytes", 0)
        self._finish(operation_id, True, "空间回收完成", f"{before}\n回收结果: 新可复用空间 {reclaimed}B\n{after}")

    def run_format(self, operation_id: int) -> None:
        with self.store.lock:
            op = next(item for item in self.store.state["operations"] if item["id"] == operation_id)
            device_id = op["device_id"]
            device = self.store.state["devices"][device_id]
            before = f"格式化前: 占用 {device.get('used_bytes', 0)}B, 文件数 {device.get('file_count', 0)}"

        self._update(operation_id, 10, "正在发送格式化指令")
        status, payload, _ = proxy_device_request(self.store, device_id, "/api/fs/format", method="POST", body=b"{}")
        if status != 200:
            self._finish(operation_id, False, "格式化失败", f"设备返回 {status}: {payload.decode('utf-8', errors='ignore')}")
            return
        self._update(operation_id, 75, "正在刷新设备状态")
        refresh_device_cached_status(self.store, device_id)
        with self.store.lock:
            device = self.store.state["devices"][device_id]
            after = f"格式化后: 占用 {device.get('used_bytes', 0)}B, 文件数 {device.get('file_count', 0)}"
        self._finish(operation_id, True, "格式化完成", f"{before}\n{after}")

    def run_pull_all(self, operation_id: int) -> None:
        with self.store.lock:
            op = next(item for item in self.store.state["operations"] if item["id"] == operation_id)
            device_id = op["device_id"]
            target_dir = self.store.device_downloads_dir / device_id
            target_dir.mkdir(parents=True, exist_ok=True)

        self._update(operation_id, 5, "读取设备文件列表")
        status, payload, _ = proxy_device_request(self.store, device_id, "/api/files")
        if status != 200:
            self._finish(operation_id, False, "全量拉取失败", f"文件列表获取失败: HTTP {status}")
            return
        try:
            files = json.loads(payload.decode("utf-8")).get("files", [])
        except Exception as exc:
            self._finish(operation_id, False, "全量拉取失败", f"文件列表解析失败: {exc}")
            return

        if not files:
            self._finish(operation_id, True, "全量拉取完成", "设备当前无文件")
            return

        downloaded = 0
        total = len(files)
        total_bytes = 0
        for index, item in enumerate(files, start=1):
            name = item["name"]
            self._update(operation_id, min(95, int(index * 100 / total) - 1), f"拉取 {name} ({index}/{total})")
            status, content, _ = proxy_device_request(self.store, device_id, f"/api/files/download?name={quote_name(name)}")
            if status != 200:
                self._finish(operation_id, False, "全量拉取失败", f"{name} 下载失败: HTTP {status}")
                return
            (self.store.device_downloads_dir / device_id / name).write_bytes(content)
            downloaded += 1
            total_bytes += len(content)

        self._finish(operation_id, True, "全量拉取完成", f"设备 {device_id} 共拉取 {downloaded} 个文件, {total_bytes} bytes")
