#!/usr/bin/env python3
"""The real S3 store of cloudfs.sh's case s3, named by the environment:

  VMIA_TEST_S3_URL            the bucket, as `objects` of STORE/remote: https://BUCKET.HOST or https://HOST/BUCKET
  VMIA_TEST_S3_ACCESS_KEY, VMIA_TEST_S3_SECRET_KEY, VMIA_TEST_S3_SESSION_TOKEN (temporary keys only)
  VMIA_TEST_S3_REGION         what requests are signed for: `auto` for Cloudflare R2; us-east-1 when unset

Usage: cloudfs_s3.py check PREFIX       the store does what cloudfs asks of one, on objects below PREFIX
       cloudfs_s3.py clean PREFIX       removes every object below PREFIX
       cloudfs_s3.py remote PREFIX      STORE/remote (stdin) with this store in place of its own
       cloudfs_s3.py credentials        STORE/credentials (stdin) with its keys

It never prints a key. HTTPS_PROXY is honoured, and passed on to vmia in STORE/remote.
"""

import datetime
import hashlib
import hmac
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request

URL = os.environ["VMIA_TEST_S3_URL"].rstrip("/")
ACCESS = os.environ.get("VMIA_TEST_S3_ACCESS_KEY", "")
SECRET = os.environ.get("VMIA_TEST_S3_SECRET_KEY", "")
SESSION = os.environ.get("VMIA_TEST_S3_SESSION_TOKEN", "")
REGION = os.environ.get("VMIA_TEST_S3_REGION", "us-east-1")


def request(method, key="", query=None, body=b"", span=None):
    """The status and the body of the answer."""
    url = urllib.parse.urlsplit(URL)
    path = urllib.parse.quote((url.path + "/" + key) if key else (url.path or "/"))
    asked = "&".join(
        "%s=%s" % (urllib.parse.quote(name, safe=""), urllib.parse.quote(value, safe=""))
        for name, value in sorted((query or {}).items())
    )
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    digest = hashlib.sha256(body).hexdigest()
    headers = {"host": url.netloc, "x-amz-content-sha256": digest, "x-amz-date": stamp}
    if SESSION:
        headers["x-amz-security-token"] = SESSION
    names = ";".join(sorted(headers))
    lines = [method, path, asked] + ["%s:%s" % (name, headers[name]) for name in sorted(headers)] + ["", names, digest]
    scope = "%s/%s/s3/aws4_request" % (stamp[:8], REGION)
    text = "\n".join(["AWS4-HMAC-SHA256", stamp, scope, hashlib.sha256("\n".join(lines).encode()).hexdigest()])
    signing = ("AWS4" + SECRET).encode()
    for part in (stamp[:8], REGION, "s3", "aws4_request", text):
        signing = hmac.new(signing, part.encode(), hashlib.sha256).digest()
    headers["Authorization"] = "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s" % (
        ACCESS, scope, names, signing.hex())
    if method == "PUT":
        headers["Content-Type"] = "application/octet-stream"
    if span:
        headers["Range"] = "bytes=%d-%d" % span
    target = "%s://%s%s%s" % (url.scheme, url.netloc, path, "?" + asked if asked else "")
    asking = urllib.request.Request(target, data=body if method == "PUT" else None, headers=headers, method=method)
    try:
        with urllib.request.urlopen(asking, timeout=60) as answer:
            return answer.status, answer.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()


def names(prefix):
    marker = ""
    while True:
        status, text = request("GET", query={"prefix": prefix, "marker": marker, "max-keys": "100"})
        if status != 200:
            sys.exit("cloudfs_s3.py: listing answered %d: %s" % (status, text[:300].decode(errors="replace")))
        found = [urllib.parse.unquote(name) for name in re.findall(r"<Key>([^<]*)</Key>", text.decode())]
        yield from found
        if not found or b"<IsTruncated>true" not in text:
            return
        marker = found[-1]


def expect(what, have, want):
    if have != want:
        sys.exit("cloudfs_s3.py: %s: %.300r, not %.300r" % (what, have, want))


def check(prefix):
    key, body = prefix + "/check/0000000100000001", bytes(range(256)) * 64
    status, text = request("PUT", key, body=body)
    expect("PUT, which said " + text[:300].decode(errors="replace"), status, 200)
    expect("a range", request("GET", key, span=(1000, 1999)), (206, body[1000:2000]))
    expect("the listing", list(names(prefix + "/check/")), [key])
    expect("DELETE", request("DELETE", key)[0], 204)
    expect("GET of what is not there", request("GET", key, span=(0, 9))[0], 404)
    expect("DELETE of what is not there", request("DELETE", key)[0], 204)


def clean(prefix):
    for name in list(names(prefix + "/")):
        request("DELETE", name)


def rewrite(settings):
    """Stdin with the lines of `settings` in place of its own; one without a value is left out."""
    for line in sys.stdin:
        if line.split(None, 1)[:1] and line.split(None, 1)[0] not in settings:
            sys.stdout.write(line)
    for name, value in settings.items():
        if value:
            print(name, value)


if sys.argv[1] == "check":
    check(sys.argv[2])
elif sys.argv[1] == "clean":
    clean(sys.argv[2])
elif sys.argv[1] == "remote":
    proxy = os.environ.get("HTTPS_PROXY", os.environ.get("https_proxy", "")) if URL.startswith("https:") else ""
    rewrite({"objects": URL, "prefix": sys.argv[2], "region": REGION, "proxy": proxy,
             "roots": os.environ.get("SSL_CERT_FILE", "")})
elif sys.argv[1] == "credentials":
    rewrite({"access-key": ACCESS, "secret-key": SECRET, "session-token": SESSION})
else:
    sys.exit(__doc__)
