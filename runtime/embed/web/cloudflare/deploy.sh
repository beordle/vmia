#!/bin/sh
# Puts the browser page on Cloudflare: the files of WEB_DIR (tools/build_web.sh) into the R2 bucket
# vmia-web, the bucket vmia-snapshots of the shared sessions with its 7-day lifecycle rule, then the
# Worker site.mjs that serves them, on DOMAIN (a custom domain of a zone of the
# account) when one is given, else on workers.dev; with SHARE_DOMAIN the shared sessions are served
# from that host alone (a second custom domain of the same Worker: PAGE_ORIGIN and SHARE_ORIGIN).
#
#   sh runtime/embed/web/cloudflare/deploy.sh WEB_DIR [DOMAIN [SHARE_DOMAIN]]
#
# What the account needs besides (refactor/39-terminals.md, section 6.3): the secret
# WISP_TICKET_SECRET (runtime/embed/wisp/cloudflare/set_ticket_secret.sh), which this script says is
# missing; the Durable Object ShareBudget and the rate limits come with the deploy (wrangler.jsonc).
#
# The bucket ends up holding exactly WEB_DIR's files (sync_r2.py: unchanged ones are not sent again,
# ones the build no longer makes are deleted, but for the content-addressed root packs shared
# sessions may still name, kept 8 days; hidden paths such as .build are never sent). The Worker is
# deployed with SITE_VERSION, the digest of the files sync_r2.py printed: the key of what the data
# centres cache (site.mjs), so that nothing of an earlier deploy is served from the cache.
#
# Needs Node (npx fetches wrangler 4), python3, and the account's credentials in
# CLOUDFLARE_API_TOKEN and CLOUDFLARE_ACCOUNT_ID.
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 3 ]; then
    printf '%s\n' 'usage: sh deploy.sh WEB_DIR [DOMAIN [SHARE_DOMAIN]]' >&2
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
mkdir -p "$web/.build"
log=$web/.build/sync_r2.log
python3 "$here/sync_r2.py" "$web" "$bucket" >"$log" || { cat "$log" >&2; exit 1; }
cat "$log"
version=$(sed -n 's/^site \([0-9a-f]\{64\}\)$/\1/p' "$log")
[ -n "$version" ] || { printf '%s\n' 'deploy: sync_r2.py gave no site digest' >&2; exit 1; }
# The shared sessions' bucket (snapshots.mjs): what nobody read within 7 days goes. A rule that is
# already there is left as it is.
snapshots=vmia-snapshots
wrangler r2 bucket info "$snapshots" >/dev/null 2>&1 || wrangler r2 bucket create "$snapshots"
wrangler r2 bucket lifecycle list "$snapshots" 2>/dev/null | grep -q expire-shared-sessions ||
    wrangler r2 bucket lifecycle add "$snapshots" expire-shared-sessions s/ --expire-days 7 --force
if [ "$#" -eq 3 ]; then
    wrangler deploy --domain "$2" --domain "$3" --var "SITE_VERSION:$version" \
        --var "PAGE_ORIGIN:https://$2" --var "SHARE_ORIGIN:https://$3"
elif [ "$#" -eq 2 ]; then
    wrangler deploy --domain "$2" --var "SITE_VERSION:$version"
else
    wrangler deploy --var "SITE_VERSION:$version"
fi
case $(wrangler secret list 2>/dev/null || :) in
    *'"WISP_TICKET_SECRET"'*) ;;
    *) printf '%s\n' 'deploy: WISP_TICKET_SECRET is not set: /ticket is 503 and the default relay admits nobody' \
           '  (sh runtime/embed/wisp/cloudflare/set_ticket_secret.sh)' >&2 ;;
esac
