#!/bin/sh
# Puts the browser page on Cloudflare: the files of WEB_DIR (tools/build_web.sh) into the R2 bucket
# vmia-web, then the Worker site.mjs that serves them, on DOMAIN (a custom domain of a zone of the
# account) when one is given, else on workers.dev.
#
#   sh runtime/embed/web/cloudflare/deploy.sh WEB_DIR [DOMAIN]
#
# Needs Node (npx fetches wrangler 4) and the account's credentials as wrangler reads them
# (CLOUDFLARE_API_TOKEN and CLOUDFLARE_ACCOUNT_ID, or `wrangler login`).
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'usage: sh deploy.sh WEB_DIR [DOMAIN]' >&2
    exit 2
fi
web=$(CDPATH= cd -- "$1" && pwd)
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
bucket=vmia-web
wrangler() { npx -y wrangler@4 "$@"; }

[ -f "$web/index.html" ] && [ -f "$web/vmia.wasm" ] || {
    printf 'deploy: %s is not a page directory (tools/build_web.sh)\n' "$web" >&2
    exit 1
}

cd "$here"
wrangler r2 bucket info "$bucket" >/dev/null 2>&1 || wrangler r2 bucket create "$bucket"
# Every file but the build's own (.build) and hidden ones; the page's names are fixed, so a file of an
# older build that is no longer there is left in the bucket, unreachable from index.html.
(cd "$web" && find . -type f ! -path './.*' | sed 's|^\./||') | while IFS= read -r key; do
    wrangler r2 object put "$bucket/$key" --file "$web/$key" --remote >/dev/null
    printf 'deploy: %s\n' "$key"
done
if [ "$#" -eq 2 ]; then
    wrangler deploy --domain "$2"
else
    wrangler deploy
fi
