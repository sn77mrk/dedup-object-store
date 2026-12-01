import os
import xml.etree.ElementTree as ET

import boto3
import pytest
from botocore.config import Config
from botocore.exceptions import ClientError

NS = {"s3": "http://s3.amazonaws.com/doc/2006-03-01/"}


def test_put_get_head_delete_roundtrip(client):
    data = os.urandom(300_000)
    r = client.put("/bkt/dir/obj.bin", content=data)
    assert r.status_code == 200 and r.headers["etag"]
    g = client.get("/bkt/dir/obj.bin")
    assert g.status_code == 200 and g.content == data and g.headers["etag"] == r.headers["etag"]
    h = client.head("/bkt/dir/obj.bin")
    assert h.status_code == 200 and h.headers["content-length"] == str(len(data))
    assert client.delete("/bkt/dir/obj.bin").status_code == 204
    assert client.get("/bkt/dir/obj.bin").status_code == 404
    assert client.delete("/bkt/dir/obj.bin").status_code == 204  # idempotent, like S3


def test_missing_key_returns_s3_style_xml_error(client):
    r = client.get("/bkt/nope")
    assert r.status_code == 404
    assert ET.fromstring(r.text).findtext("Code") == "NoSuchKey"
    assert client.head("/bkt/nope").status_code == 404


def test_empty_object(client):
    assert client.put("/bkt/empty", content=b"").status_code == 200
    assert client.get("/bkt/empty").content == b""


def test_range_requests(client):
    data = bytes(range(256)) * 10
    client.put("/bkt/r", content=data)
    r = client.get("/bkt/r", headers={"Range": "bytes=10-19"})
    assert r.status_code == 206 and r.content == data[10:20]
    assert r.headers["content-range"] == f"bytes 10-19/{len(data)}"
    assert client.get("/bkt/r", headers={"Range": "bytes=-5"}).content == data[-5:]
    assert client.get("/bkt/r", headers={"Range": "bytes=2555-"}).content == data[2555:]
    assert client.get("/bkt/r", headers={"Range": "bytes=99999-"}).status_code == 416


def test_buckets_are_isolated_key_namespaces(client):
    client.put("/a/k", content=b"in a")
    client.put("/b/k", content=b"in b")
    assert client.get("/a/k").content == b"in a"
    assert client.get("/b/k").content == b"in b"
    keys = [e.text for e in ET.fromstring(client.get("/a").text).findall(".//s3:Key", NS)]
    assert keys == ["k"]


def test_list_prefix_and_pagination(client):
    for i in range(5):
        client.put(f"/bkt/logs/{i}.txt", content=str(i).encode())
    client.put("/bkt/other.txt", content=b"x")
    r = ET.fromstring(client.get("/bkt", params={"list-type": 2, "prefix": "logs/", "max-keys": 2}).text)
    assert [e.text for e in r.findall(".//s3:Key", NS)] == ["logs/0.txt", "logs/1.txt"]
    assert r.findtext("s3:IsTruncated", namespaces=NS) == "true"
    tok = r.findtext("s3:NextContinuationToken", namespaces=NS)
    r2 = ET.fromstring(client.get("/bkt", params={"list-type": 2, "prefix": "logs/", "max-keys": 10, "continuation-token": tok}).text)
    assert [e.text for e in r2.findall(".//s3:Key", NS)] == ["logs/2.txt", "logs/3.txt", "logs/4.txt"]
    assert r2.findtext("s3:IsTruncated", namespaces=NS) == "false"


def test_keys_with_spaces_and_unicode(client):
    key = "dir/my file ünï.txt"
    assert client.put(f"/bkt/{key}", content=b"hello").status_code == 200
    assert client.get(f"/bkt/{key}").content == b"hello"
    assert [e.text for e in ET.fromstring(client.get("/bkt").text).findall(".//s3:Key", NS)] == [key]


def test_deduplication_is_visible_in_stats(client):
    blob = os.urandom(1_000_000)
    for i in range(4):
        client.put(f"/bkt/copy{i}", content=blob)
    s = client.get("/_stats").json()
    assert s["objects"] == 4
    assert s["dedup_ratio"] > 3.9


def test_corrupted_chunk_is_not_served(client, store):
    from pathlib import Path
    client.put("/bkt/x", content=os.urandom(50_000))
    chunk = next(Path(store.root, "chunks").rglob("*/*"))
    chunk.write_bytes(b"garbage")
    r = client.get("/bkt/x")
    assert r.status_code == 500 and "verification" in r.text


def test_boto3_client_works_unmodified(live_server):
    """Real S3 client (SigV4 signing and all) against the gateway; the gateway does not check signatures."""
    s3 = boto3.client("s3", endpoint_url=live_server, region_name="us-east-1",
                      aws_access_key_id="x", aws_secret_access_key="y",
                      config=Config(s3={"addressing_style": "path"}, retries={"max_attempts": 1}))
    s3.create_bucket(Bucket="demo")
    body = os.urandom(400_000)
    put = s3.put_object(Bucket="demo", Key="a/b.bin", Body=body)
    got = s3.get_object(Bucket="demo", Key="a/b.bin")
    assert got["Body"].read() == body and got["ETag"] == put["ETag"]
    assert s3.head_object(Bucket="demo", Key="a/b.bin")["ContentLength"] == len(body)
    assert s3.get_object(Bucket="demo", Key="a/b.bin", Range="bytes=0-9")["Body"].read() == body[:10]
    listing = s3.list_objects_v2(Bucket="demo", Prefix="a/")
    assert [o["Key"] for o in listing["Contents"]] == ["a/b.bin"]
    s3.delete_object(Bucket="demo", Key="a/b.bin")
    with pytest.raises(ClientError) as e:
        s3.get_object(Bucket="demo", Key="a/b.bin")
    assert e.value.response["Error"]["Code"] == "NoSuchKey"
