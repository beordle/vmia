#!/bin/sh
# Puts the Wisp relay (worker.mjs; refactor/40-wisp.md, section 7) on Cloudflare Workers, on DOMAIN
# (a custom domain of a zone of the account, e.g. proxy.example.com), letting in the browsers of the
# pages at ORIGIN... (default: wrangler.jsonc's ALLOWED_ORIGINS, https://example.com). The page then
# points at it with ?wisp=wss://DOMAIN/.
#
#   sh runtime/embed/wisp/cloudflare/deploy.sh DOMAIN [ORIGIN...]
#
# A token for clients that are no browser (vmia on Node, curl-like tools) is a secret of the
# Worker, set once: `cd runtime/embed/wisp/cloudflare && npx -y wrangler@4 secret put WISP_TOKEN`;
# without it only the allowed origins' pages get in.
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
printf 'deploy: the relay is wss://%s/\n' "$domain"
