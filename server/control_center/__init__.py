from __future__ import annotations

from pathlib import Path

from flask import Flask

from .operations import OperationService
from .routes import bp
from .storage import StateStore


def create_app() -> Flask:
    base_dir = Path(__file__).resolve().parent.parent
    app = Flask(
        __name__,
        template_folder=str(base_dir / "templates"),
        static_folder=str(base_dir / "static"),
    )
    store = StateStore(base_dir)
    store.ensure_runtime_dirs()
    store.reset_runtime_state()
    ops = OperationService(store)
    app.extensions["store"] = store
    app.extensions["ops"] = ops
    app.register_blueprint(bp)
    return app
