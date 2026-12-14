#!/bin/sh
# Puts the Wisp relay (worker.mjs; refactor/40-wisp.md, section 7) on Cloudflare Workers, on DOMAIN
# (a custom domain of a zone of the account, e.g. proxy.example.com), letting in the browsers of the
# pages at ORIGIN... (default: wrangler.jsonc's ALLOWED_ORIGINS, https://example.com). The page then
# points at it with ?wisp=wss://DOMAIN/, or by default when it was built with
# `build_web.sh --wisp wss://DOMAIN/ --wisp-ticket /ticket`.
#
#   sh runtime/embed/wisp/cloudflare/deploy.sh DOMAIN [ORIGIN...]
#
# The relay admits a client with a ticket of the page's site or with a token, and nobody when it has
# neither secret (section 7.2):
#   - WISP_TICKET_SECRET, shared with the page's Worker: `sh set_ticket_secret.sh` (this directory)
#     puts a new one in both;
#   - WISP_TOKEN, optional, for clients that are no browser (vmia on Node, tools):
#     `cd runtime/embed/wisp/cloudflare && npx -y wrangler@4 secret put WISP_TOKEN`.
# This script says which of them the Worker has after the deploy.
#
# Needs Node (npx fetches wrangler 4) and the account's credentials as wrangler reads them
# (CLOUDFLARE_API_TOKEN and CLOUDFLARE_ACCOUNT_ID, or `wrangler login`).
set -eu

if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh deploy.sh DOMAIN [ORIGIN...]' >&2
    exit 2
fi
domain=$1
shift
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$here"
if [ "$#" -gt 0 ]; then
    origins=$(printf '%s,' "$@")
    npx -y wrangler@4 deploy --domain "$domain" --var "ALLOWED_ORIGINS:${origins%,}"
else
    npx -y wrangler@4 deploy --domain "$domain"
fi
secrets=$(npx -y wrangler@4 secret list 2>/dev/null || :)
for name in WISP_TICKET_SECRET WISP_TOKEN; do
    case $secrets in
        *"\"$name\""*) printf 'deploy: %s is set\n' "$name" ;;
        *) printf 'deploy: %s is not set\n' "$name" ;;
    esac
done
case $secrets in
    *WISP_TICKET_SECRET*|*WISP_TOKEN*) ;;
    *) printf '%s\n' 'deploy: the relay admits nobody until one is: sh set_ticket_secret.sh' >&2 ;;
esac
printf 'deploy: the relay is wss://%s/\n' "$domain"
