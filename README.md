# dedup-object-store

A small **content-addressed, deduplicating object store** written in C++17, with a Python **S3-compatible HTTP gateway**.
Learning project that mirrors how backup / storage products work: split data into content-defined chunks, store each
chunk once under its SHA-256, keep a manifest per object, verify and garbage-collect.

| Part | Tech |
|---|---|
| Core library + CLI `dedupstore` | C++17, POSIX file system API (`open/write/fsync/rename/flock`), `std::thread` |
| Chunking | FastCDC-style content-defined chunking (gear hash, normalised cut points) |
| Hashing | own SHA-256 implementation (checked against the FIPS 180-4 test vectors) |
| Tests | Google Test (27 tests) and pytest (10 tests, including an unmodified `boto3` S3 client) |
| S3 gateway | Python, FastAPI, Uvicorn (calls the C++ binary) |
| Automation | Bash scripts (`scripts/`), GitHub Actions CI |

## How it works

```
file ──► content-defined chunker ──► chunk (avg 8 KiB, 2–64 KiB) ──► SHA-256 ──► chunks/ab/<hex>   (written once)
                                                         └──────────► objects/<sha256(key)>  manifest: key, size, whole-object SHA-256, chunk list
```

* **Dedup survives shifts.** Cut points depend on the bytes around them, not on offsets, so inserting 64 bytes at the
  start of a 10 MiB file changes ~1 chunk instead of all of them (a fixed-size chunker would share nothing).
* **Atomic writes.** Chunks and manifests are written to `tmp/` and `rename(2)`d into place; the manifest is written
  last, so an object is visible only when all its chunks exist. `--fsync` adds `fsync` before the rename.
* **Concurrency.** Writers are lock-free for chunks (identical chunk written twice = same bytes, atomic rename).
  `put/get/rm/verify` take a shared `flock`; `gc` takes an exclusive one, so it never deletes chunks of an upload in flight.
  `verify -j N` and `put-dir -j N` use `N` threads.
* **Integrity.** `get` re-hashes every chunk while streaming and refuses corrupted data; `verify` re-hashes the whole
  store and reports corrupt and missing chunks (exit code 2).
* **Garbage collection.** `rm` only removes the manifest; `gc` is mark-and-sweep over all manifests.

## Build and run

```bash
# Ubuntu / Debian
sudo apt-get install -y cmake ninja-build g++ libgtest-dev
# macOS: brew install cmake ninja googletest

bash scripts/build.sh                  # library, CLI, unit tests
(cd build && ctest --output-on-failure)
bash scripts/run_all.sh                # build + C++ tests + pytest + CLI demo + S3 smoke test
```

CLI:

```bash
build/dedupstore --root /tmp/store put backups/db.dump ./db.dump
build/dedupstore --root /tmp/store put-dir ./photos -j 4
build/dedupstore --root /tmp/store get backups/db.dump -  > restored.dump
build/dedupstore --root /tmp/store stats      # logical vs physical bytes, dedup ratio
build/dedupstore --root /tmp/store verify -j 4
build/dedupstore --root /tmp/store rm backups/db.dump && build/dedupstore --root /tmp/store gc
```

S3 gateway (path-style; boto3, `aws s3 --endpoint-url`, curl):

```bash
cd python && pip install -r requirements.txt
DEDUP_ROOT=/tmp/store DEDUPSTORE_BIN=../build/dedupstore uvicorn s3_gateway.app:app --port 8080
curl -X PUT --data-binary @file.bin localhost:8080/mybucket/some/key
curl "localhost:8080/mybucket?list-type=2&prefix=some/"
```

Supported: CreateBucket/HeadBucket (buckets are key prefixes), PutObject, GetObject (single `Range`), HeadObject,
DeleteObject, ListObjectsV2 (prefix, max-keys, continuation-token).

## Results (this machine, `scripts/demo.sh`)

| Scenario | Logical data | New bytes stored |
|---|---|---|
| 5 files, 41 MiB, first upload | 41.0 MiB | 41.0 MiB (4613 chunks) |
| Same 5 files again under another prefix | +41.0 MiB | 0 bytes (dedup ratio 2.0) |
| 10 MiB file with 64 bytes inserted at the start | +10 MiB | 10 345 bytes, 1 new chunk out of 1131 |
| Delete all copies of one 10 MiB file, then `gc` | | 1106 chunks / 10.0 MiB freed, `verify` still OK |

## Limitations (honest list)

* The gateway does **not** authenticate or verify SigV4 signatures; no multipart upload, versioning, delimiters, ACLs.
* The gateway buffers request/response bodies (temp file / memory) and starts the C++ binary per request: fine for a
  demo, not for throughput. A real service would link the library directly (ctypes / pybind11) and stream.
* Chunks are separate files; there is no packing into container files, no chunk compression, no reference counting
  (gc is stop-the-world mark & sweep), no replication, no crash-recovery journal beyond atomic renames.
* Linux/macOS only (POSIX `flock`, `fsync`). The ETag is a truncated SHA-256, not MD5.
* The chunk parameters of a store must not change once data is written.
* Tested on Ubuntu 24.04 (g++ 13, locally) and in GitHub Actions (ubuntu-latest, all 27 C++ + 10 Python tests and both scripts green); not run on macOS.
