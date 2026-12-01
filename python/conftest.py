import os
import shutil
import socket
import threading
import time
from pathlib import Path

import pytest
import uvicorn

from s3_gateway.app import create_app
from s3_gateway.store_cli import DedupStore

ROOT = Path(__file__).resolve().parent.parent


def find_binary() -> str:
    cands = [os.environ.get("DEDUPSTORE_BIN"), str(ROOT / "build" / "dedupstore"), shutil.which("dedupstore")]
    for c in cands:
        if c and Path(c).exists():
            return c
    pytest.exit("dedupstore binary not found: run `cmake --build build` first or set DEDUPSTORE_BIN", returncode=3)


@pytest.fixture()
def store(tmp_path):
    return DedupStore(str(tmp_path / "data"), find_binary())


@pytest.fixture()
def client(store):
    from fastapi.testclient import TestClient
    return TestClient(create_app(store))


@pytest.fixture()
def live_server(store):
    """Real HTTP server on a free port, so boto3 talks to it like it would talk to S3."""
    s = socket.socket(); s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]; s.close()
    server = uvicorn.Server(uvicorn.Config(create_app(store), host="127.0.0.1", port=port, log_level="warning"))
    t = threading.Thread(target=server.run, daemon=True)
    t.start()
    for _ in range(100):
        if server.started:
            break
        time.sleep(0.05)
    yield f"http://127.0.0.1:{port}"
    server.should_exit = True
    t.join(timeout=5)
