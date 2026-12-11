#!/bin/sh
# Upload the verified release bundle to R2, then compare each public download byte for byte.
set -eu

if [ "$#" -ne 2 ]; then
    echo 'usage: sh publish.sh VERSION DIST_DIR' >&2
    exit 2
fi
version=$1
case "$version" in
    *[!A-Za-z0-9._-]*) echo 'Invalid release tag' >&2; exit 2 ;;
    v[0-9]*) ;;
    *) echo 'Release tag must start with v and a digit' >&2; exit 2 ;;
esac

: "${R2_ACCOUNT_ID:?Set the WISP_R2_ACCOUNT_ID Actions variable}"
: "${AWS_ACCESS_KEY_ID:?Set the WISP_R2_ACCESS_KEY_ID Actions secret}"
: "${AWS_SECRET_ACCESS_KEY:?Set the WISP_R2_SECRET_ACCESS_KEY Actions secret}"
export AWS_ENDPOINT_URL_S3="${AWS_ENDPOINT_URL_S3:-https://$R2_ACCOUNT_ID.r2.cloudflarestorage.com}"
export AWS_DEFAULT_REGION=auto
export AWS_REQUEST_CHECKSUM_CALCULATION=when_required
export AWS_RETRY_MODE=standard AWS_MAX_ATTEMPTS=4
url="${VMIA_DOWNLOADS_URL:-https://wisp.me/downloads}/$version"

cd "$2"
sha256sum --check --strict SHA256SUMS.txt
download=$(mktemp)
trap 'rm -f "$download"' EXIT
trap 'exit 1' HUP INT TERM

publish() {
    file=$1
    content_type=$2
    if ! result=$(aws s3api put-object --bucket vmia-downloads --key "$version/$file" \
        --body "$file" --content-type "$content_type" --cache-control 'public, max-age=86400, immutable' \
        --if-none-match '*' 2>&1); then
        case "$result" in
            *'(PreconditionFailed)'*|*'(412)'*) ;; # A retry must match the already published bytes.
            *) printf '%s\n' "$result" >&2; return 1 ;;
        esac
    fi
    curl --fail --silent --show-error --retry 3 --max-time 120 --output "$download" "$url/$file"
    if ! cmp -s "$file" "$download"; then
        printf 'Published bytes differ for %s/%s\n' "$url" "$file" >&2
        return 1
    fi
    printf 'Verified %s/%s\n' "$url" "$file"
}

for archive in vmia-*.tar.gz vmia-*.zip; do
    [ -f "$archive" ] || continue
    case "$archive" in
        *.tar.gz) publish "$archive" application/gzip ;;
        *.zip) publish "$archive" application/zip ;;
    esac
done
publish SHA256SUMS.txt 'text/plain; charset=utf-8'

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    printf '## wisp.me downloads\n\n' >>"$GITHUB_STEP_SUMMARY"
    for file in vmia-*.tar.gz vmia-*.zip SHA256SUMS.txt; do
        [ -f "$file" ] || continue
        printf -- '- [%s](%s/%s)\n' "$file" "$url" "$file" >>"$GITHUB_STEP_SUMMARY"
    done
fi
