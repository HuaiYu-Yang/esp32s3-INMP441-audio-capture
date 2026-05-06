from __future__ import annotations

from pathlib import Path

from flask import Blueprint, Response, current_app, jsonify, render_template, request, send_from_directory
from werkzeug.utils import secure_filename

from .device_api import proxy_device_request, refresh_device_cached_status, quote_name


bp = Blueprint("control_center", __name__)


def deps():
    app = current_app
    return app.extensions["store"], app.extensions["ops"]


@bp.get("/")
def index() -> str:
    return render_template("index.html")


@bp.get("/inference")
def inference() -> str:
    return render_template("inference.html")


@bp.get("/api/overview")
def api_overview() -> Response:
    store, _ = deps()
    with store.lock:
        return jsonify(store.overview())


@bp.post("/api/notifications/read-all")
def api_notifications_read_all() -> Response:
    store, _ = deps()
    with store.lock:
        changed = store.mark_all_notifications_read()
    return jsonify({"ok": True, "updated": changed})


@bp.delete("/api/notifications")
def api_notifications_clear() -> Response:
    store, _ = deps()
    with store.lock:
        cleared = store.clear_notifications()
    return jsonify({"ok": True, "cleared": cleared})


@bp.delete("/api/history")
def api_history_clear() -> Response:
    store, _ = deps()
    with store.lock:
        cleared = store.clear_finished_history()
    return jsonify({"ok": True, "cleared": cleared})


@bp.post("/api/assets")
def api_upload_asset() -> Response:
    store, _ = deps()
    upload = request.files.get("file")
    if upload is None or not upload.filename:
        return jsonify({"error": "missing file"}), 400
    filename = secure_filename(upload.filename)
    if not filename:
        return jsonify({"error": "invalid filename"}), 400
    upload.save(store.assets_dir / filename)
    return jsonify({"ok": True, "asset": filename})


@bp.get("/api/assets/<path:asset_name>")
def api_asset_download(asset_name: str) -> Response:
    store, _ = deps()
    return send_from_directory(store.assets_dir, asset_name, as_attachment=False)


@bp.get("/api/recordings/<path:file_name>")
def api_recording_download(file_name: str) -> Response:
    store, _ = deps()
    return send_from_directory(store.recordings_dir, file_name, as_attachment=True)


@bp.post("/api/devices/queue-download")
def api_queue_download() -> Response:
    store, _ = deps()
    data = request.get_json(silent=True) or {}
    device_id = str(data.get("device_id", "")).strip()
    asset_name = str(data.get("asset_name", "")).strip()
    if not device_id or not asset_name:
        return jsonify({"error": "device_id and asset_name are required"}), 400
    if not (store.assets_dir / asset_name).exists():
        return jsonify({"error": "asset not found"}), 404
    with store.lock:
        store.ensure_device(device_id)
        try:
            task = store.queue_download_task(device_id, asset_name)
        except ValueError as exc:
            return jsonify({"error": str(exc)}), 409
    return jsonify({"ok": True, "task": task})


@bp.post("/api/devices/queue-record-upload")
def api_queue_record_upload() -> Response:
    store, _ = deps()
    data = request.get_json(silent=True) or {}
    device_id = str(data.get("device_id", "")).strip()
    duration_ms = int(data.get("duration_ms", 10000) or 10000)
    if not device_id:
        return jsonify({"error": "device_id is required"}), 400
    duration_ms = max(1000, min(duration_ms, 60000))
    with store.lock:
        store.ensure_device(device_id)
        try:
            task = store.queue_record_upload_task(device_id, duration_ms)
        except ValueError as exc:
            return jsonify({"error": str(exc)}), 409
    return jsonify({"ok": True, "task": task})


@bp.post("/api/device/heartbeat")
def api_device_heartbeat() -> Response:
    store, _ = deps()
    data = request.get_json(silent=True) or request.form.to_dict()
    device_id = str(data.get("device_id", "")).strip()
    if not device_id:
        return jsonify({"error": "device_id required"}), 400
    with store.lock:
        device = store.ensure_device(device_id)
        for key in ["state", "current_file", "current_task_id", "last_error", "local_ip", "jedec_id"]:
            if key in data:
                device[key] = data.get(key, "")
        for key in ["http_port", "boot_count", "progress", "progress_total", "free_bytes", "reclaimable_bytes", "reusable_bytes", "used_bytes", "file_count", "fs_revision"]:
            if key in data and str(data.get(key, "")).strip():
                try:
                    device[key] = int(data[key])
                except Exception:
                    pass
        device["last_seen"] = store.utc_now()
        store.save()
        queued = len(store.pending_tasks_for(device_id))
    return jsonify({"ok": True, "queued_task_count": queued})


@bp.get("/api/device/<device_id>/next-task")
def api_device_next_task(device_id: str) -> Response:
    store, _ = deps()
    with store.lock:
        store.ensure_device(device_id)
        if store.active_operation_for(device_id):
            return Response("status=blocked\n", mimetype="text/plain; charset=utf-8")
        for task in store.state["tasks"]:
            if task["device_id"] != device_id or task["status"] != "pending":
                continue
            task["status"] = "dispatched"
            task["updated_at"] = store.utc_now()
            store.save()
            lines = [
                "status=ok",
                f"task_id={task['id']}",
                f"task_type={task['type']}",
                f"asset_name={task.get('asset_name', '')}",
            ]
            if task["type"] == "download_asset":
                asset_url = request.url_root.rstrip("/") + f"/api/assets/{quote_name(task['asset_name'])}"
                lines.append(f"asset_url={asset_url}")
            if task["type"] == "record_upload":
                lines.append(f"duration_ms={int(task.get('duration_ms', 10000) or 10000)}")
            payload = "\n".join(lines)
            return Response(payload + "\n", mimetype="text/plain; charset=utf-8")
    return Response("status=empty\n", mimetype="text/plain; charset=utf-8")


@bp.post("/api/device/task-complete")
def api_device_task_complete() -> Response:
    store, _ = deps()
    data = request.get_json(silent=True) or request.form.to_dict()
    device_id = str(data.get("device_id", "")).strip()
    task_id_text = str(data.get("task_id", "")).strip()
    if not device_id or not task_id_text:
        return jsonify({"error": "device_id and task_id required"}), 400
    try:
        task_id = int(task_id_text)
    except ValueError:
        return jsonify({"error": "invalid task_id"}), 400
    with store.lock:
        task = next((item for item in store.state["tasks"] if item["id"] == task_id and item["device_id"] == device_id), None)
        if task is None:
            return jsonify({"error": "task not found"}), 404
        task["status"] = str(data.get("status", "done"))
        task["result"] = str(data.get("result", ""))
        task["device_file_name"] = str(data.get("device_file_name", ""))
        task["server_file_name"] = str(data.get("server_file_name", ""))
        task["bytes_written"] = int(str(data.get("bytes_written", "0")) or 0)
        task["updated_at"] = store.utc_now()
        store.save()
    return jsonify({"ok": True})


@bp.post("/api/device/upload-audio")
def api_device_upload_audio() -> Response:
    store, _ = deps()
    device_id = str(request.headers.get("X-Device-Id", "")).strip()
    file_name = secure_filename(str(request.headers.get("X-File-Name", "")).strip())
    if not device_id:
        return jsonify({"error": "missing X-Device-Id"}), 400
    if not file_name:
        return jsonify({"error": "missing X-File-Name"}), 400
    if not file_name.lower().endswith(".wav"):
        return jsonify({"error": "only wav upload supported"}), 400
    payload = request.get_data(cache=False)
    if not payload:
        return jsonify({"error": "empty body"}), 400
    server_file_name = f"{device_id}_{file_name}"
    target = store.recordings_dir / server_file_name
    target.write_bytes(payload)
    with store.lock:
        store.add_notification("success", "设备录音上传完成", f"{device_id} 已上传 {server_file_name}", device_id=device_id)
    return jsonify({"ok": True, "server_file_name": server_file_name, "size_bytes": len(payload)})


@bp.get("/api/devices/<device_id>/files")
def api_device_files(device_id: str) -> Response:
    store, _ = deps()
    status, payload, headers = proxy_device_request(store, device_id, "/api/files")
    return Response(payload, status=status, content_type=headers.get("Content-Type", "application/json"))


@bp.get("/api/devices/<device_id>/download")
def api_device_download(device_id: str) -> Response:
    store, _ = deps()
    name = request.args.get("name", "").strip()
    if not name:
        return jsonify({"error": "missing name"}), 400
    status, payload, headers = proxy_device_request(store, device_id, f"/api/files/download?name={quote_name(name)}")
    if status != 200:
        return Response(payload, status=status, content_type=headers.get("Content-Type", "application/json"))
    cached_name = f"{device_id}_{secure_filename(name)}"
    (store.device_downloads_dir / cached_name).write_bytes(payload)
    response = Response(payload, status=200, content_type=headers.get("Content-Type", "application/octet-stream"))
    response.headers["Content-Disposition"] = headers.get("Content-Disposition") or f'attachment; filename="{name}"'
    response.headers["Content-Length"] = str(len(payload))
    return response


@bp.delete("/api/devices/<device_id>/files")
def api_device_delete(device_id: str) -> Response:
    store, _ = deps()
    name = request.args.get("name", "").strip()
    if not name:
        return jsonify({"error": "missing name"}), 400
    status, payload, headers = proxy_device_request(store, device_id, f"/api/files?name={quote_name(name)}", method="DELETE")
    if status == 200:
        refresh_device_cached_status(store, device_id)
    return Response(payload, status=status, content_type=headers.get("Content-Type", "application/json"))


@bp.post("/api/devices/<device_id>/operations/empty-trash")
def api_operation_empty_trash(device_id: str) -> Response:
    store, ops = deps()
    with store.lock:
        store.ensure_device(device_id)
    try:
        op = ops.start(device_id=device_id, op_type="empty_trash", title="空间回收", runner=ops.run_empty_trash)
    except ValueError as exc:
        return jsonify({"error": str(exc)}), 409
    return jsonify({"ok": True, "operation": op})


@bp.post("/api/devices/<device_id>/operations/format")
def api_operation_format(device_id: str) -> Response:
    store, ops = deps()
    with store.lock:
        store.ensure_device(device_id)
    try:
        op = ops.start(device_id=device_id, op_type="format", title="格式化", runner=ops.run_format)
    except ValueError as exc:
        return jsonify({"error": str(exc)}), 409
    return jsonify({"ok": True, "operation": op})


@bp.post("/api/devices/<device_id>/operations/pull-all")
def api_operation_pull_all(device_id: str) -> Response:
    store, ops = deps()
    with store.lock:
        store.ensure_device(device_id)
    try:
        op = ops.start(device_id=device_id, op_type="pull_all", title="全量拉取到本地", runner=ops.run_pull_all)
    except ValueError as exc:
        return jsonify({"error": str(exc)}), 409
    return jsonify({"ok": True, "operation": op})
