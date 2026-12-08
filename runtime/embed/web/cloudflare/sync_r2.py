#!/usr/bin/env python3
"""Makes an R2 bucket hold exactly the files of a directory (deploy.sh; refactor/39-terminals.md 6.3).

    python3 sync_r2.py DIR BUCKET

Every file under DIR whose path has no component starting with a dot is an object of BUCKET under
its relative path. A file whose object already has its MD5 as ETag is not sent again; an object
no file stands for any more is deleted, so the bucket never serves what the last build did not
make. Uses Cloudflare's REST API with CLOUDFLARE_API_TOKEN and CLOUDFLARE_ACCOUNT_ID, and the
standard library only (urllib follows HTTPS_PROXY).
"""
import hashlib
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request

API = "https://api.cloudflare.com/client/v4"


def request(method, url, token, body=None):
    req = urllib.request.Request(url, data=body, method=method, headers={"Authorization": f"Bearer {token}"})
    try:
        with urllib.request.urlopen(req, timeout=300) as response:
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
    sent = kept = 0
    for key, path in files.items():
        with open(path, "rb") as f:
            data = f.read()
        if remote.get(key) == hashlib.md5(data).hexdigest():
            kept += 1
            continue
        request("PUT", f"{base}/{urllib.parse.quote(key)}", token, data)
        print(f"sync_r2: sent {key} ({len(data)} bytes)", flush=True)
        sent += 1
    stale = sorted(set(remote) - set(files))
    for key in stale:
        request("DELETE", f"{base}/{urllib.parse.quote(key)}", token)
    print(f"sync_r2: {bucket}: {sent} sent, {kept} unchanged, {len(stale)} deleted", flush=True)


if __name__ == "__main__":
    main()
