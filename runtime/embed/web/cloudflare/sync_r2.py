#!/usr/bin/env python3
"""Makes an R2 bucket hold exactly the files of a directory (deploy.sh; refactor/39-terminals.md 6.3).

    python3 sync_r2.py DIR BUCKET

Every file under DIR whose path has no component starting with a dot is an object of BUCKET under
its relative path. A file whose object already has its MD5 as ETag is not sent again; an object
no file stands for any more is deleted, so the bucket never serves what the last build did not
make, with two exceptions:

  - a content-addressed root file system pack (rootfs-SHA256.pack) is kept KEEP_DAYS after the
    first sync that found it no longer built: a shared session (snapshots.mjs, 7 days) records the
    pack's URL as its root source, and `vmia restore` takes only that pack (cli/restore_root.c).
    When each was first found so is kept in the bucket's .sync/retired.json;
  - objects whose key starts with a dot (.sync/) are this script's own: never served (site.mjs),
    never deleted here.

Prints the digest of the whole site (SHA-256 over each key and its MD5) as its last line, "site
DIGEST", which deploy.sh gives the Worker as SITE_VERSION: what is cached under one version is
never served under another (site.mjs). Uses Cloudflare's REST API with CLOUDFLARE_API_TOKEN and
CLOUDFLARE_ACCOUNT_ID, and the standard library only (urllib follows HTTPS_PROXY).
"""
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

API = "https://api.cloudflare.com/client/v4"
# A shared session lives 7 days (snapshots.mjs LIMITS.ttlMs); one more for the clocks and the cache.
KEEP_DAYS = 8
KEPT = re.compile(r"^rootfs-[0-9a-f]{64}\.pack$")
RETIRED = ".sync/retired.json"


def plan(remote, local_md5, retired, now):
    """What a sync does: (send, delete, retired). `remote` maps keys to their ETags, `local_md5`
    keys to their files' MD5s, `retired` kept packs to when they were first found no longer built
    (seconds), `now` is seconds. Pure, so that tests/web/sync_r2_unit.py checks it."""
    send = sorted(key for key, md5 in local_md5.items() if remote.get(key) != md5)
    delete, kept = [], {}
    for key in sorted(set(remote) - set(local_md5)):
        if key.startswith("."):
            continue
        if KEPT.match(key):
            since = retired.get(key, now)
            if now - since < KEEP_DAYS * 86400:
                kept[key] = since
                continue
        delete.append(key)
    return send, delete, kept


def site_digest(local_md5):
    digest = hashlib.sha256()
    for key in sorted(local_md5):
        digest.update(f"{key}\0{local_md5[key]}\n".encode())
    return digest.hexdigest()


def request(method, url, token, body=None, raw=False):
    req = urllib.request.Request(url, data=body, method=method, headers={"Authorization": f"Bearer {token}"})
    try:
        with urllib.request.urlopen(req, timeout=300) as response:
            if raw:
                return response.read()
            reply = json.load(response)
    except urllib.error.HTTPError as error:
        raise SystemExit(f"sync_r2: {method} {url}: HTTP {error.code}: {error.read()[:300]!r}")
    if not reply.get("success"):
        raise SystemExit(f"sync_r2: {method} {url}: {reply.get('errors')}")
    return reply


def remote_objects(base, token):
    objects, cursor = {}, None
    while True:
        query = {"per_page": "1000"}
        if cursor:
            query["cursor"] = cursor
        reply = request("GET", f"{base}?{urllib.parse.urlencode(query)}", token)
        for item in reply["result"]:
            objects[item["key"]] = item["etag"].strip('"')
        info = reply.get("result_info") or {}
        cursor = info.get("cursor")
        if not info.get("is_truncated") or not cursor:
            return objects


def local_files(root):
    files = {}
    for directory, subdirectories, names in os.walk(root):
        subdirectories[:] = sorted(d for d in subdirectories if not d.startswith("."))
        for name in sorted(names):
            if name.startswith("."):
                continue
            path = os.path.join(directory, name)
            files[os.path.relpath(path, root).replace(os.sep, "/")] = path
    return files


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: python3 sync_r2.py DIR BUCKET")
    root, bucket = sys.argv[1], sys.argv[2]
    token = os.environ.get("CLOUDFLARE_API_TOKEN")
    account = os.environ.get("CLOUDFLARE_ACCOUNT_ID")
    if not token or not account:
        raise SystemExit("sync_r2: needs CLOUDFLARE_API_TOKEN and CLOUDFLARE_ACCOUNT_ID")
    base = f"{API}/accounts/{account}/r2/buckets/{bucket}/objects"
    remote = remote_objects(base, token)
    files = local_files(root)
    md5 = {}
    for key, path in files.items():
        with open(path, "rb") as f:
            md5[key] = hashlib.md5(f.read()).hexdigest()
    retired = {}
    if RETIRED in remote:
        try:
            retired = json.loads(request("GET", f"{base}/{urllib.parse.quote(RETIRED)}", token, raw=True))
        except ValueError:
            retired = {}
    send, delete, kept = plan(remote, md5, retired, time.time())
    for key in send:
        with open(files[key], "rb") as f:
            data = f.read()
        request("PUT", f"{base}/{urllib.parse.quote(key)}", token, data)
        print(f"sync_r2: sent {key} ({len(data)} bytes)", flush=True)
    for key in delete:
        request("DELETE", f"{base}/{urllib.parse.quote(key)}", token)
        print(f"sync_r2: deleted {key}", flush=True)
    for key, since in sorted(kept.items()):
        days = KEEP_DAYS - (time.time() - since) / 86400
        print(f"sync_r2: kept {key}, no longer built, for {days:.1f} more days", flush=True)
    if kept != retired:
        request("PUT", f"{base}/{urllib.parse.quote(RETIRED)}", token, json.dumps(kept, indent=1).encode())
    print(f"sync_r2: {bucket}: {len(send)} sent, {len(files) - len(send)} unchanged, {len(delete)} deleted, "
          f"{len(kept)} kept for shared sessions", flush=True)
    print(f"site {site_digest(md5)}", flush=True)


if __name__ == "__main__":
    main()
