"""S3-compatible subset on top of the dedup store.

Implemented (path-style addressing):
  PUT    /{bucket}                      CreateBucket (no-op, buckets are key prefixes)
  HEAD   /{bucket}                      HeadBucket
  PUT    /{bucket}/{key}                PutObject
  GET    /{bucket}/{key}                GetObject (with single Range: bytes=a-b)
  HEAD   /{bucket}/{key}                HeadObject
  DELETE /{bucket}/{key}                DeleteObject (idempotent, 204)
  GET    /{bucket}?list-type=2&prefix=  ListObjectsV2 (prefix, max-keys, continuation-token; no delimiter)

NOT implemented: authentication / SigV4 verification, multipart upload, versioning, delimiters, ACLs.
Bodies are buffered in memory/temp files; this is a learning project, not a production gateway.
"""
import os
import tempfile
from datetime import datetime, timezone
from xml.sax.saxutils import escape

from fastapi import FastAPI, Request, Response

from .store_cli import DataCorrupt, DedupStore, KeyNotFound, StoreCliError


def s3_error(status: int, code: str, message: str, resource: str = "") -> Response:
    body = (
        '<?xml version="1.0" encoding="UTF-8"?>'
        f"<Error><Code>{code}</Code><Message>{escape(message)}</Message><Resource>{escape(resource)}</Resource></Error>"
    )
    return Response(content=body, status_code=status, media_type="application/xml")


def iso(ts: int) -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.000Z")


def http_date(ts: int) -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime("%a, %d %b %Y %H:%M:%S GMT")


def create_app(store: DedupStore | None = None) -> FastAPI:
    store = store or DedupStore(os.environ.get("DEDUP_ROOT", "./data"), os.environ.get("DEDUPSTORE_BIN", "dedupstore"))
    app = FastAPI(title="dedup S3 gateway", docs_url=None, redoc_url=None)

    def full_key(bucket: str, key: str) -> str:
        return f"{bucket}/{key}"

    @app.get("/healthz")
    def healthz():
        return {"status": "ok"}

    @app.get("/_stats")
    def stats():
        return store.stats()

    @app.put("/{bucket}")
    def create_bucket(bucket: str):
        return Response(status_code=200, headers={"Location": f"/{bucket}"})

    @app.head("/{bucket}")
    def head_bucket(bucket: str):
        return Response(status_code=200)

    @app.get("/{bucket}")
    def list_objects(bucket: str, request: Request):
        q = request.query_params
        prefix = q.get("prefix", "")
        try:
            max_keys = max(1, min(1000, int(q.get("max-keys", "1000"))))
        except ValueError:
            return s3_error(400, "InvalidArgument", "max-keys must be an integer")
        token = q.get("continuation-token", "")
        metas = store.list(full_key(bucket, prefix))
        strip = len(bucket) + 1
        metas = [m for m in metas if m.key[strip:] > token] if token else metas
        page, rest = metas[:max_keys], metas[max_keys:]
        items = "".join(
            f"<Contents><Key>{escape(m.key[strip:])}</Key><LastModified>{iso(m.mtime)}</LastModified>"
            f'<ETag>&quot;{m.etag}&quot;</ETag><Size>{m.size}</Size><StorageClass>STANDARD</StorageClass></Contents>'
            for m in page
        )
        nxt = f"<NextContinuationToken>{escape(page[-1].key[strip:])}</NextContinuationToken>" if rest else ""
        xml = (
            '<?xml version="1.0" encoding="UTF-8"?>'
            f'<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/"><Name>{escape(bucket)}</Name>'
            f"<Prefix>{escape(prefix)}</Prefix><KeyCount>{len(page)}</KeyCount><MaxKeys>{max_keys}</MaxKeys>"
            f"<IsTruncated>{'true' if rest else 'false'}</IsTruncated>{nxt}{items}</ListBucketResult>"
        )
        return Response(content=xml, media_type="application/xml")

    @app.put("/{bucket}/{key:path}")
    async def put_object(bucket: str, key: str, request: Request):
        if not key:
            return s3_error(400, "InvalidRequest", "empty key")
        # spool the body to a temp file, then hand the file to the C++ binary (chunk + hash + store)
        with tempfile.NamedTemporaryFile(delete=False) as tmp:
            async for part in request.stream():
                tmp.write(part)
            name = tmp.name
        try:
            res = store.put_file(full_key(bucket, key), name)
        except StoreCliError as e:
            return s3_error(500, "InternalError", str(e))
        finally:
            os.unlink(name)
        return Response(status_code=200, headers={"ETag": f'"{res["sha256"][:32]}"'})

    def meta_headers(m) -> dict:
        return {"ETag": f'"{m.etag}"', "Last-Modified": http_date(m.mtime), "Accept-Ranges": "bytes", "Content-Type": "application/octet-stream"}

    @app.head("/{bucket}/{key:path}")
    def head_object(bucket: str, key: str):
        try:
            m = store.stat(full_key(bucket, key))
        except KeyNotFound:
            return Response(status_code=404)
        return Response(status_code=200, headers={**meta_headers(m), "Content-Length": str(m.size)})

    @app.get("/{bucket}/{key:path}")
    def get_object(bucket: str, key: str, request: Request):
        fk = full_key(bucket, key)
        try:
            m = store.stat(fk)
            data = store.get_bytes(fk)
        except KeyNotFound:
            return s3_error(404, "NoSuchKey", "The specified key does not exist.", f"/{bucket}/{key}")
        except DataCorrupt as e:
            return s3_error(500, "InternalError", f"stored data failed verification: {e}")
        headers = meta_headers(m)
        rng = request.headers.get("range")
        if rng and rng.startswith("bytes=") and "," not in rng:
            start_s, _, end_s = rng[6:].partition("-")
            try:
                if start_s == "":                         # suffix range: last N bytes
                    start, end = max(0, m.size - int(end_s)), m.size - 1
                else:
                    start, end = int(start_s), (int(end_s) if end_s else m.size - 1)
            except ValueError:
                return s3_error(400, "InvalidArgument", "bad Range header")
            if start >= m.size or start > end:
                return s3_error(416, "InvalidRange", "The requested range is not satisfiable")
            end = min(end, m.size - 1)
            headers["Content-Range"] = f"bytes {start}-{end}/{m.size}"
            return Response(content=data[start : end + 1], status_code=206, headers=headers)
        return Response(content=data, headers=headers)

    @app.delete("/{bucket}/{key:path}")
    def delete_object(bucket: str, key: str):
        store.remove(full_key(bucket, key))  # S3 semantics: deleting a missing key still returns 204
        return Response(status_code=204)

    return app


app = create_app() if os.environ.get("DEDUP_ROOT") else None
