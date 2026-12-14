#!/bin/sh
# Gives the relay's Worker (vmia-wisp, this directory) and the page's Worker (vmia-web,
# runtime/embed/web/cloudflare/) one new WISP_TICKET_SECRET, the key of the tickets the page's site
# mints and the relay checks (refactor/40-wisp.md, section 7.2). Run it once before the first
# deploy of either with tickets, and again to change the key: tickets live two minutes, so the
# sessions that are open go on and the pages fetch new ones.
#
#   sh runtime/embed/wisp/cloudflare/set_ticket_secret.sh
#
# The secret is 32 random bytes in base64 (python3's secrets), piped to `wrangler secret put`: it
# is never on a command line or in a file. Needs Node (npx fetches wrangler 4), python3 and the
# account's credentials as wrangler reads them. Between the two puts the Workers hold different
# keys, for the seconds it takes: a page that fetches a ticket then gets no network until it
# fetches the next.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
web=$(CDPATH= cd -- "$here/../../web/cloudflare" && pwd)
secret=$(python3 -c 'import base64, secrets; print(base64.b64encode(secrets.token_bytes(32)).decode())')
for dir in "$here" "$web"; do
    (cd "$dir" && printf '%s' "$secret" | npx -y wrangler@4 secret put WISP_TICKET_SECRET)
done
printf '%s\n' 'set_ticket_secret: WISP_TICKET_SECRET set on vmia-wisp and vmia-web'
