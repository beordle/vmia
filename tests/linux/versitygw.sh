#!/bin/sh
# Makes the object store that cloudfs.sh's case s3 runs against when no other is named: Versity S3 Gateway, an S3
# server over a directory (Apache-2.0, https://github.com/versity/versitygw). For tests alone; vmia has nothing of it.
# Go fetches the source of the version below, whose digest is checked here, and those of its go.sum.
#
# Usage: versitygw.sh DIR      then VMIA_TEST_VERSITYGW=DIR/versitygw
set -eu
version=v1.12.0 sum=h1:2pmIThSrhUCnqfb4J+EkW/T3PC543VFWbXGC7cRkyDI=
mkdir -p "$1"
out=$(cd "$1" && pwd)
cd "$out"
go mod download -json "github.com/versity/versitygw@$version" | grep -qF "\"Sum\": \"$sum\"" || {
    echo "versitygw.sh: $version is not what it was" >&2
    exit 1
}
GOBIN=$out CGO_ENABLED=0 go install "github.com/versity/versitygw/cmd/versitygw@$version"
