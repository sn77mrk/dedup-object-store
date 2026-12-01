"""Thin wrapper around the `dedupstore` command line tool (exit codes: 0 ok, 2 corrupt, 3 not found)."""
import json
import os
import subprocess
import tempfile
from dataclasses import dataclass
from typing import Iterator, List
from urllib.parse import unquote


class StoreCliError(RuntimeError):
    pass


class KeyNotFound(StoreCliError):
    pass


class DataCorrupt(StoreCliError):
    pass


@dataclass
class ObjectMeta:
    key: str
    size: int
    sha256: str
    mtime: int

    @property
    def etag(self) -> str:
        return self.sha256[:32]  # not MD5: clients treat ETag as opaque for single-part objects


class DedupStore:
    def __init__(self, root: str, binary: str = "dedupstore", fsync: bool = False):
        self.root = root
        self.binary = binary
        self.fsync = fsync

    def _cmd(self, *args: str) -> List[str]:
        base = [self.binary, "--root", self.root]
        if self.fsync:
            base.append("--fsync")
        return base + list(args)

    def _run(self, *args: str, stdin=None) -> subprocess.CompletedProcess:
        p = subprocess.run(self._cmd(*args), stdin=stdin, capture_output=True)
        if p.returncode == 3:
            raise KeyNotFound(p.stderr.decode(errors="replace").strip())
        if p.returncode == 2:
            raise DataCorrupt(p.stderr.decode(errors="replace").strip())
        if p.returncode != 0:
            raise StoreCliError(f"dedupstore {args[0]} failed ({p.returncode}): {p.stderr.decode(errors='replace').strip()}")
        return p

    def put_file(self, key: str, path: str) -> dict:
        return json.loads(self._run("put", key, path).stdout)

    def get_bytes(self, key: str) -> bytes:
        return self._run("get", key, "-").stdout

    def remove(self, key: str) -> bool:
        try:
            self._run("rm", key)
            return True
        except StoreCliError as e:
            if "no such key" in str(e):
                return False
            raise

    def stat(self, key: str) -> ObjectMeta:
        return self._parse(self._run("stat", key).stdout.decode().splitlines()[0])

    def list(self, prefix: str = "") -> List[ObjectMeta]:
        out = self._run("ls", prefix).stdout.decode()
        return [self._parse(line) for line in out.splitlines() if line]

    def stats(self) -> dict:
        return json.loads(self._run("stats").stdout)

    def gc(self) -> dict:
        return json.loads(self._run("gc").stdout)

    @staticmethod
    def _parse(line: str) -> ObjectMeta:
        key, size, sha, mtime, _chunks = line.split("\t")
        return ObjectMeta(unquote(key), int(size), sha, int(mtime))
